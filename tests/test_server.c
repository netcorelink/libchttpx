#include "libchttpx.h"
#include "cHTTPX_http2.h"

#include <assert.h>
#include <pthread.h>
#include <poll.h>
#include <nghttp2/nghttp2.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int handler_calls;
static int options_handler_calls;
static char observed_body[64];
static char observed_language[16];
static char observed_request_id[65];
static char observed_client_ip[46];
static pthread_mutex_t observed_client_ip_mutex = PTHREAD_MUTEX_INITIALIZER;
static char internal_observed_body[64];
static uint16_t public_port;
static uint16_t internal_port;
static int last_remote_call_result;
static char file_response_path[256];

/** Records body, language, and request id; returns 200 "done". */
static void request_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    __atomic_fetch_add(&handler_calls, 1, __ATOMIC_SEQ_CST);
    snprintf(observed_body, sizeof(observed_body), "%.*s", (int)req->body_size, req->body ? (const char*)req->body : "");
    snprintf(observed_language, sizeof(observed_language), "%s", req->language);
    snprintf(observed_request_id, sizeof(observed_request_id), "%s", req->request_id);
    *res = cHTTPX_ResMessage(cHTTPX_StatusOK, "done");
}

/** Returns a disk-backed file response for HTTP/1.1 and HTTP/2 integration coverage. */
static void file_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResFile(cHTTPX_StatusOK, cHTTPX_CTYPE_OCTET, file_response_path);
}

/** Emits a short SSE stream over the real HTTP/2 transport. */
static void sse_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    chttpx_sse_t* sse = cHTTPX_SSEOpen(req, res);
    assert(sse);
    assert(cHTTPX_SSEConnected(sse));
    assert(cHTTPX_SSERetry(sse, 1500) == cHTTPX_OK);
    assert(cHTTPX_SSESend(sse, "progress", "1", "first\nline") == cHTTPX_OK);
    assert(cHTTPX_SSEHeartbeat(sse) == cHTTPX_OK);
    assert(cHTTPX_SSESend(sse, "progress", "2", "done") == cHTTPX_OK);
    assert(cHTTPX_SSEClose(sse) == cHTTPX_OK);
}

/** Captures client_ip and returns 204. */
static void ip_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    pthread_mutex_lock(&observed_client_ip_mutex);
    snprintf(observed_client_ip, sizeof(observed_client_ip), "%s", req->client_ip);
    pthread_mutex_unlock(&observed_client_ip_mutex);
    *res = cHTTPX_ResNoContent();
}

/** Verifies the client IP captured by the worker without racing it. */
static void assert_observed_client_ip(const char* expected)
{
    pthread_mutex_lock(&observed_client_ip_mutex);
    assert(strcmp(observed_client_ip, expected) == 0);
    pthread_mutex_unlock(&observed_client_ip_mutex);
}

/** OPTIONS handler for CORS preflight bypass tests. */
static void options_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    __atomic_fetch_add(&options_handler_calls, 1, __ATOMIC_SEQ_CST);
    *res = cHTTPX_ResNoContent();
}

/** Intentionally leaves res unset to trigger a 500. */
static void empty_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    (void)res;
}

/** Internal target for cHTTPX_Call; echoes accepted JSON with observed body. */
static void internal_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    snprintf(internal_observed_body, sizeof(internal_observed_body), "%.*s",
             (int)req->body_size, req->body ? (const char*)req->body : "");
    *res = cHTTPX_ResJson(cHTTPX_StatusOK, "{\"server\":\"internal\",\"accepted\":true}");
}

/** Local cHTTPX_Call proxy to the "internal" server. */
static void proxy_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    if (cHTTPX_Call(req, "internal", cHTTPX_MethodPost, "/process", res) != cHTTPX_OK)
        *res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "internal server call failed");
}

/** Proxies to AppRemote "remote-payments". */
static void remote_proxy_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    last_remote_call_result = cHTTPX_Call(req, "remote-payments", cHTTPX_MethodPost, "/process", res);
    if (last_remote_call_result != cHTTPX_OK)
        *res = cHTTPX_ResError(cHTTPX_StatusBadGateway, "remote server call failed");
}

/** Remote server handler that always returns 500. */
static void remote_error_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "remote error");
}

/** Proxies to remote /error and maps failures to 502. */
static void remote_error_proxy_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    last_remote_call_result = cHTTPX_Call(req, "remote-payments", cHTTPX_MethodPost, "/error", res);
    if (last_remote_call_result != cHTTPX_OK)
        *res = cHTTPX_ResError(cHTTPX_StatusBadGateway, "remote server call failed");
}

/** Maps cHTTPX_ERR_UNAVAILABLE from Call to 503. */
static void unavailable_proxy_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    last_remote_call_result = cHTTPX_Call(req, "unavailable", cHTTPX_MethodPost, "/process", res);
    if (last_remote_call_result == cHTTPX_ERR_UNAVAILABLE)
    {
        *res = cHTTPX_ResError(cHTTPX_StatusServiceUnavailable, "remote server unavailable");
        return;
    }

    *res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "unexpected call result");
}

/** cHTTPX_CallEx with a custom JSON body override. */
static void custom_proxy_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    static const char custom_body[] = "{\"custom\":true}";
    chttpx_call_options_t options = {
        .body = custom_body,
        .body_size = sizeof(custom_body) - 1,
        .content_type = cHTTPX_CTYPE_JSON,
    };

    if (cHTTPX_CallEx(req, "internal", cHTTPX_MethodPost, "/process", &options, res) != cHTTPX_OK)
        *res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "custom internal call failed");
}

/** Builds an HTTP/2 request, dispatches via _chttpx_http2_call, formats raw response. */
static void exchange_family(uint16_t port, int family, const char* request, char* response, size_t response_size)
{
    assert(request && response && response_size > 0);

    const char* line_end = strstr(request, "\r\n");
    const char* header_end = strstr(request, "\r\n\r\n");
    assert(line_end && header_end);

    char first_line[CHTTPX_MAX_PATH + 64];
    size_t first_line_size = (size_t)(line_end - request);
    assert(first_line_size < sizeof(first_line));
    memcpy(first_line, request, first_line_size);
    first_line[first_line_size] = '\0';

    char method[16];
    char path[CHTTPX_MAX_PATH];
    char protocol[16];
    assert(sscanf(first_line, "%15s %4095s %15s", method, path, protocol) == 3);
    assert(strcmp(protocol, "HTTP/2") == 0);

    chttpx_request_t source = {0};
    const char* cursor = line_end + 2;
    while (cursor < header_end)
    {
        const char* next = strstr(cursor, "\r\n");
        assert(next && next <= header_end);
        if (next == cursor)
            break;

        const char* colon = memchr(cursor, ':', (size_t)(next - cursor));
        assert(colon);
        size_t name_size = (size_t)(colon - cursor);
        const char* value = colon + 1;
        while (value < next && (*value == ' ' || *value == '\t'))
            value++;
        size_t value_size = (size_t)(next - value);
        assert(source.headers_count < MAX_HEADERS);
        assert(name_size < MAX_HEADER_NAME && value_size < MAX_HEADER_VALUE);

        chttpx_header_t* header = &source.headers[source.headers_count++];
        memcpy(header->name, cursor, name_size);
        header->name[name_size] = '\0';
        memcpy(header->value, value, value_size);
        header->value[value_size] = '\0';

        if (strcasecmp(header->name, "Content-Type") == 0)
            snprintf(source.content_type, sizeof(source.content_type), "%s", header->value);
        cursor = next + 2;
    }

    const unsigned char* body = (const unsigned char*)header_end + 4;
    size_t body_size = strlen((const char*)body);
    char base_url[160];
    if (family == AF_INET6)
        snprintf(base_url, sizeof(base_url), "http://[::1]:%u", port);
    else
        snprintf(base_url, sizeof(base_url), "http://127.0.0.1:%u", port);

    chttpx_response_t result = {0};
    assert(_chttpx_http2_call(&source, base_url, NULL, method, path, body, body_size,
                              source.content_type[0] ? source.content_type : NULL, &result) == cHTTPX_OK);

    size_t used = 0;
    int written = snprintf(response, response_size, "HTTP/2 %d %s\r\n", result.status, cHTTPX_StatusReason((uint16_t)result.status));
    assert(written > 0 && (size_t)written < response_size);
    used = (size_t)written;

    if (result.content_type && *result.content_type)
    {
        written = snprintf(response + used, response_size - used, "content-type: %s\r\n", result.content_type);
        assert(written >= 0 && (size_t)written < response_size - used);
        used += (size_t)written;
    }

    for (size_t i = 0; i < result.headers_count; i++)
    {
        written = snprintf(response + used, response_size - used, "%s: %s\r\n", result.headers[i].name, result.headers[i].value);
        assert(written >= 0 && (size_t)written < response_size - used);
        used += (size_t)written;
    }

    assert(used + 2 + result.body_size < response_size);
    memcpy(response + used, "\r\n", 2);
    used += 2;
    if (result.body_size)
        memcpy(response + used, result.body, result.body_size);
    used += result.body_size;
    response[used] = '\0';
    cHTTPX_ResponseCleanup(&result);
}

/** IPv4 loopback wrapper around exchange_family. */
static void exchange(uint16_t port, const char* request, char* response, size_t response_size)
{
    exchange_family(port, AF_INET, request, response, response_size);
}

/** IPv6 loopback wrapper around exchange_family. */
static void exchange_ipv6(uint16_t port, const char* request, char* response, size_t response_size)
{
    exchange_family(port, AF_INET6, request, response, response_size);
}

/** Sends a real HTTP/1.1 request to verify automatic cleartext fallback. */
static void exchange_http11(uint16_t port, const char* request, char* response, size_t response_size)
{
    chttpx_socket_t socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(socket_fd >= 0);

    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(socket_fd, (struct sockaddr*)&address, sizeof(address)) == 0);
    assert(cHTTPX_SendAll(socket_fd, request, strlen(request)) == cHTTPX_OK);
    shutdown(socket_fd, SHUT_WR);

    size_t total = 0;
    while (total + 1 < response_size)
    {
        int received = recv(socket_fd, response + total, response_size - total - 1, 0);
        if (received <= 0)
            break;
        total += (size_t)received;
    }

    response[total] = '\0';
    chttpx_close(socket_fd);
}

/** Opens a TCP connection left idle to exercise concurrency limits. */
static chttpx_socket_t open_idle_connection(uint16_t port)
{
    chttpx_socket_t socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(socket_fd >= 0);
    struct sockaddr_in address = {0};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    assert(connect(socket_fd, (struct sockaddr*)&address, sizeof(address)) == 0);
    return socket_fd;
}

/** Polls until server->listening is true. */
static void wait_until_listening(chttpx_serv_t* server)
{
    for (int i = 0; i < 5000 && !__atomic_load_n(&server->listening, __ATOMIC_ACQUIRE); i++)
    {
        usleep(1000);
    }

    assert(__atomic_load_n(&server->listening, __ATOMIC_ACQUIRE));
}

/* Enter HTTP/2 mode on more connections than the default worker count. */
static void start_idle_h2(chttpx_socket_t fd)
{
    static const char preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n"
                                  "\x00\x00\x00\x04\x00\x00\x00\x00\x00";
    assert(cHTTPX_SendAll(fd, preface, sizeof(preface) - 1) == cHTTPX_OK);
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    assert(poll(&ready, 1, 2000) == 1);
    unsigned char header[9];
    assert(recv(fd, header, sizeof(header), MSG_WAITALL) == sizeof(header));
    assert(header[3] == 4); /* SETTINGS */
}

static void flush_frames(int fd, nghttp2_session* session)
{
    const uint8_t* bytes;
    ssize_t size;
    while ((size = nghttp2_session_mem_send(session, &bytes)) > 0)
        assert(cHTTPX_SendAll(fd, bytes, (size_t)size) == cHTTPX_OK);
    assert(size == 0);
}

/* Leave one request open and cancel a second on the same connection. */
static void interrupt_upload(uint16_t port)
{
    int fd = open_idle_connection(port);
    nghttp2_session_callbacks* callbacks = NULL;
    nghttp2_session* session = NULL;
    assert(nghttp2_session_callbacks_new(&callbacks) == 0);
    assert(nghttp2_session_client_new(&session, callbacks, NULL) == 0);
    nghttp2_session_callbacks_del(callbacks);
    assert(nghttp2_submit_settings(session, NGHTTP2_FLAG_NONE, NULL, 0) == 0);

#define FIELD(name, value) {(uint8_t*)name, (uint8_t*)value, sizeof(name) - 1, sizeof(value) - 1, NGHTTP2_NV_FLAG_NONE}
    nghttp2_nv headers[] = {FIELD(":method", "POST"), FIELD(":path", "/upload"),
                            FIELD(":scheme", "http"), FIELD(":authority", "localhost")};
#undef FIELD
    for (int i = 0; i < 2; ++i)
    {
        int32_t id = nghttp2_submit_headers(session, NGHTTP2_FLAG_NONE, -1, NULL, headers, CHTTPX_ARRAY_LEN(headers), NULL);
        assert(id > 0);
        flush_frames(fd, session);
        if (i)
        {
            assert(nghttp2_submit_rst_stream(session, NGHTTP2_FLAG_NONE, id, NGHTTP2_CANCEL) == 0);
            flush_frames(fd, session);
        }
    }
    nghttp2_session_del(session);
    shutdown(fd, SHUT_WR);
    unsigned char buffer[256];
    struct pollfd ready = {.fd = fd, .events = POLLIN};
    do
    {
        assert(poll(&ready, 1, 2000) == 1);
    } while (recv(fd, buffer, sizeof(buffer), 0) > 0);
    chttpx_close(fd);
}

typedef struct
{
    chttpx_serv_t* server;
    int index;
} remote_task_t;

static void echo_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    *res = cHTTPX_ResJson(200, "%s", cHTTPX_Query(req, "id"));
}

static void* concurrent_calls(void* context)
{
    remote_task_t* task = context;
    chttpx_request_t source = {0};
    source._server = task->server;
    for (int i = 0; i < 20; ++i)
    {
        char expected[32], path[64];
        snprintf(expected, sizeof(expected), "%d", task->index * 100 + i);
        snprintf(path, sizeof(path), "/echo?id=%s", expected);
        chttpx_response_t res;
        assert(cHTTPX_Call(&source, "remote-payments", "GET", path, &res) == cHTTPX_OK);
        assert(res.status == 200 && res.body_size == strlen(expected));
        assert(memcmp(res.body, expected, res.body_size) == 0);
        cHTTPX_ResponseCleanup(&res);
    }
    return NULL;
}

static void template_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    assert(req->params_count == 1);
    assert(strcmp(req->params[0].value, "fixed") == 0);
    assert(req->query_count == 4);
    assert(strcmp(cHTTPX_Query(req, "key"), "one two") == 0);
    assert(strcmp(cHTTPX_Query(req, "a=b"), "x&y") == 0);
    assert(strcmp(cHTTPX_Query(req, "empty"), "") == 0);
    res->status = 200;
    res->content_type = cHTTPX_CTYPE_TEXT;
    res->body = (const unsigned char*)cHTTPX_Query(req, "key");
    res->body_size = strlen((const char*)res->body);
    res->body_ownership = cHTTPX_BODY_BORROWED;
    assert(cHTTPX_HeaderAdd(res, "Set-Cookie", "a=1") == 0);
    assert(cHTTPX_HeaderAdd(res, "Set-Cookie", "b=2") == 0);
}

static void upload_handler(chttpx_request_t* req, chttpx_response_t* res)
{
    const chttpx_file_t* file = cHTTPX_RequestFile(req);
    assert(file && file->size == 131072 && req->body_size == file->size);
    assert(req->body[0] == 42 && req->body[file->size - 1] == 42 && !req->body[file->size]);
    assert(strlen(cHTTPX_HeaderGet(req, "X-Large")) == 2048);
    *res = cHTTPX_ResFile(200, cHTTPX_CTYPE_OCTET, file->path);
}

static void large_transfer(uint16_t port)
{
    static unsigned char payload[131072];
    memset(payload, 42, sizeof(payload));
    char url[128];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", port);
    chttpx_request_t source = {0};
    chttpx_response_t response = {0};
    char field[2049];
    memset(field, 'a', sizeof(field) - 1);
    field[sizeof(field) - 1] = '\0';
    assert(cHTTPX_HeaderSet(&source, "X-Large", field) == 0);
    assert(_chttpx_http2_call(&source, url, NULL, "POST", "/upload", payload, sizeof(payload),
                              cHTTPX_CTYPE_OCTET, &response) == cHTTPX_OK);
    assert(response.status == 200 && response.body_size == sizeof(payload));
    assert(!memcmp(response.body, payload, sizeof(payload)));
    cHTTPX_ResponseCleanup(&response);
}

/** Multi-server App integration: CORS, Call, remote proxies, and limits. */
int main(void)
{
    static const char file_payload[] = "streamed-file-body";
    char temp_path[] = "/tmp/libchttpx-server-file-XXXXXX";
    int temp_fd = mkstemp(temp_path);
    assert(temp_fd >= 0);
    assert(write(temp_fd, file_payload, sizeof(file_payload) - 1) == (ssize_t)(sizeof(file_payload) - 1));
    close(temp_fd);
    snprintf(file_response_path, sizeof(file_response_path), "%s", temp_path);

    chttpx_app_t remote_app;
    assert(cHTTPX_AppInit(&remote_app) == cHTTPX_OK);

    chttpx_config_t remote_config = cHTTPX_DefaultConfig();
    assert(remote_config.network_mode == cHTTPX_NETWORK_DUAL);
    remote_config.port = 0;
    remote_config.metrics_enabled = true;

    chttpx_serv_t* remote_server = cHTTPX_AppServer(&remote_app, "payments", &remote_config);
    assert(remote_server);

    chttpx_router_t remote_router = cHTTPX_RoutePathPrefix(remote_server, "");
    assert(cHTTPX_Post(&remote_router, "/process", internal_handler));
    assert(cHTTPX_Post(&remote_router, "/error", remote_error_handler));
    assert(cHTTPX_Get(&remote_router, "/echo", echo_handler));

    assert(cHTTPX_AppStart(&remote_app) == cHTTPX_OK);
    wait_until_listening(remote_server);

    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);

    char language_en[] = "en";
    char language_ru[] = "ru";
    char fallback[] = "en";
    const char* languages[] = {language_en, language_ru};

    chttpx_config_t public_config = cHTTPX_DefaultConfig();
    public_config.port = 0;
    public_config.max_body_size = 32;
    public_config.languages = languages;
    public_config.languages_count = CHTTPX_ARRAY_LEN(languages);
    public_config.default_language = fallback;

    chttpx_serv_t* public_api = cHTTPX_AppServer(&app, "public", &public_config);
    assert(public_api);
    public_port = public_api->port;

    chttpx_config_t internal_config = cHTTPX_DefaultConfig();
    internal_config.port = 0;

    chttpx_serv_t* internal_api = cHTTPX_AppServer(&app, "internal", &internal_config);
    assert(internal_api);
    internal_port = internal_api->port;

    strcpy(language_ru, "xx");
    strcpy(fallback, "xx");

    chttpx_router_t public_router = cHTTPX_RoutePathPrefix(public_api, "");
    assert(cHTTPX_Post(&public_router, "/body", request_handler));
    assert(cHTTPX_Get(&public_router, "/ip", ip_handler));
    assert(cHTTPX_Get(&public_router, "/events", sse_handler));
    assert(cHTTPX_Get(&public_router, "/file", file_handler));
    assert(cHTTPX_Options(&public_router, "/body", options_handler));
    assert(cHTTPX_Get(&public_router, "/empty", empty_handler));
    assert(cHTTPX_Post(&public_router, "/proxy", proxy_handler));
    assert(cHTTPX_Post(&public_router, "/proxy-remote", remote_proxy_handler));
    assert(cHTTPX_Post(&public_router, "/proxy-remote-error", remote_error_proxy_handler));
    assert(cHTTPX_Post(&public_router, "/proxy-unavailable", unavailable_proxy_handler));
    assert(cHTTPX_Post(&public_router, "/proxy-custom", custom_proxy_handler));

    assert(cHTTPX_Get(&public_router, "/ordered/{id}", template_handler));
    assert(cHTTPX_Get(&public_router, "/ordered/fixed", empty_handler));
    assert(cHTTPX_Get(&public_router, "/literal/fixed", ip_handler));
    assert(cHTTPX_Get(&public_router, "/literal/{id}", template_handler));
    assert(cHTTPX_Get(&public_router, "/literal/fixed", template_handler));
    assert(cHTTPX_Post(&public_router, "/upload", upload_handler));

    chttpx_router_t internal_router = cHTTPX_RoutePathPrefix(internal_api, "");
    assert(cHTTPX_Post(&internal_router, "/process", internal_handler));

    char remote_url[128];
    snprintf(remote_url, sizeof(remote_url), "http://127.0.0.1:%u", remote_server->port);
    assert(cHTTPX_AppRemote(&app, "remote-payments", remote_url) == cHTTPX_OK);
    assert(cHTTPX_AppRemote(&app, "unavailable", "http://127.0.0.1:1") == cHTTPX_OK);

    const char* cors_origins[] = {
        "https://z.example.com",
        "https://example.com",
        "https://a.example.com",
    };
    cHTTPX_Cors(public_api, cors_origins, CHTTPX_ARRAY_LEN(cors_origins), NULL, NULL);

    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);
    wait_until_listening(public_api);
    wait_until_listening(internal_api);

    char response[4096];

    exchange_http11(public_port, "GET /ip HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/1.1 204 No Content") != NULL);
    assert(strstr(response, "Connection: close") != NULL);
    assert_observed_client_ip("127.0.0.1");

    chttpx_socket_t idle_connections[40];
    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(idle_connections); i++)
        idle_connections[i] = open_idle_connection(public_port);

    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(idle_connections); i++)
        start_idle_h2(idle_connections[i]);

    struct timespec concurrency_start;
    struct timespec concurrency_end;
    clock_gettime(CLOCK_MONOTONIC, &concurrency_start);
    exchange(public_port, "GET /ip HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    clock_gettime(CLOCK_MONOTONIC, &concurrency_end);
    double concurrency_seconds = (double)(concurrency_end.tv_sec - concurrency_start.tv_sec) + (double)(concurrency_end.tv_nsec - concurrency_start.tv_nsec) / 1000000000.0;
    assert(strstr(response, "HTTP/2 204 No Content") != NULL);
    assert(concurrency_seconds < 1.0);

    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(idle_connections); i++)
        chttpx_close(idle_connections[i]);

    exchange_http11(public_port, "GET /file HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/1.1 200 OK") != NULL);
    assert(strstr(response, "Content-Length: 18") != NULL);
    assert(strstr(response, file_payload) != NULL);

    exchange(public_port, "GET /file HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strstr(response, file_payload) != NULL);

    exchange_ipv6(public_port, "GET /ip HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 204 No Content") != NULL);
    assert_observed_client_ip("::1");

    exchange(public_port, "GET /ip HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 204 No Content") != NULL);
    assert_observed_client_ip("127.0.0.1");

    exchange(public_port, "GET /events HTTP/2\r\nHost: localhost\r\nOrigin: https://example.com\r\nX-Request-ID: sse-integration\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strstr(response, "content-type: text/event-stream") != NULL);
    assert(strstr(response, "cache-control: no-cache") != NULL);
    assert(strstr(response, "x-accel-buffering: no") != NULL);
    assert(strstr(response, "access-control-allow-origin: https://example.com") != NULL);
    assert(strstr(response, "content-length:") == NULL);
    assert(strstr(response, "retry: 1500\n\n") != NULL);
    assert(strstr(response, "event: progress\nid: 1\ndata: first\ndata: line\n\n") != NULL);
    assert(strstr(response, ":\n\n") != NULL);
    assert(strstr(response, "event: progress\nid: 2\ndata: done\n\n") != NULL);

    exchange(public_port,
             "OPTIONS /body HTTP/2\r\nHost: localhost\r\nOrigin: https://example.com\r\nAccess-Control-Request-Method: POST\r\n\r\n",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 204 No Content") != NULL);
    assert(strstr(response, "access-control-allow-origin: https://example.com") != NULL);
    assert(__atomic_load_n(&options_handler_calls, __ATOMIC_SEQ_CST) == 0);

    exchange(public_port, "OPTIONS /body HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 204 No Content") != NULL);
    assert(__atomic_load_n(&options_handler_calls, __ATOMIC_SEQ_CST) == 1);

    exchange(public_port, "GET /empty HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 500 Internal Server Error") != NULL);
    assert(strstr(response, "connection:") == NULL);

    exchange(public_port,
             "POST /body HTTP/2\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 5\r\nAccept-Language: en;q=0.2, ru-RU;q=0.9\r\nX-Request-ID: integration-123\r\n\r\nhello",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strcmp(observed_body, "hello") == 0);
    assert(strcmp(observed_language, "ru") == 0);
    assert(strcmp(observed_request_id, "integration-123") == 0);

    exchange(public_port,
             "POST /proxy HTTP/2\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 18\r\n\r\n{\"plan\":\"premium\"}",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strstr(response, "\"server\":\"internal\"") != NULL);
    assert(strcmp(internal_observed_body, "{\"plan\":\"premium\"}") == 0);

    exchange(public_port,
             "POST /proxy-remote HTTP/2\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 18\r\n\r\n{\"plan\":\"premium\"}",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strstr(response, "\"server\":\"internal\"") != NULL);
    assert(last_remote_call_result == cHTTPX_OK);

    exchange(public_port, "POST /proxy-remote-error HTTP/2\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", response,
             sizeof(response));
    assert(strstr(response, "HTTP/2 500 Internal Server Error") != NULL);
    assert(last_remote_call_result == cHTTPX_OK);

    exchange(public_port, "POST /proxy-unavailable HTTP/2\r\nHost: localhost\r\nContent-Length: 0\r\n\r\n", response,
             sizeof(response));
    assert(strstr(response, "HTTP/2 503 Service Unavailable") != NULL);
    assert(last_remote_call_result == cHTTPX_ERR_UNAVAILABLE);

    exchange(public_port,
             "POST /proxy-custom HTTP/2\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 18\r\n\r\n{\"plan\":\"premium\"}",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strcmp(internal_observed_body, "{\"custom\":true}") == 0);

    exchange(internal_port,
             "POST /process HTTP/2\r\nHost: localhost\r\nContent-Type: text/plain\r\nContent-Length: 4\r\n\r\nping",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK") != NULL);
    assert(strcmp(internal_observed_body, "ping") == 0);

    exchange(public_port,
             "POST /body HTTP/2\r\nHost: localhost\r\nContent-Type: application/json\r\nContent-Length: 40\r\n\r\n0123456789012345678901234567890123456789",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 413 Payload Too Large") != NULL);

    chttpx_metrics_t remote_metrics;
    assert(cHTTPX_ServerMetrics(remote_server, &remote_metrics) == cHTTPX_OK);
    assert(remote_metrics.requests_total == 2);
    assert(remote_metrics.connections_accepted_total == 1);

    exchange(public_port, "GET /ordered/fixed?key=one+two&key=no&a%3Db=x%26y&ignored&empty= HTTP/2\r\nHost: localhost\r\n\r\n",
             response, sizeof(response));
    assert(strstr(response, "HTTP/2 200 OK"));
    assert(strstr(response, "set-cookie: a=1\r\n") && strstr(response, "set-cookie: b=2\r\n"));
    assert(strstr(response, "etag: \"") && strstr(response, "\r\n\r\none two"));
    exchange(public_port, "GET /literal/fixed HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 204 No Content"));
    exchange(public_port, "GET /ordered/fixed?key=%zz HTTP/2\r\nHost: localhost\r\n\r\n", response, sizeof(response));
    assert(strstr(response, "HTTP/2 400 Bad Request"));
    large_transfer(public_port);
    interrupt_upload(public_port);

    remote_task_t tasks[4];
    pthread_t workers[4];
    for (int i = 0; i < 4; ++i)
    {
        tasks[i] = (remote_task_t){public_api, i};
        assert(pthread_create(&workers[i], NULL, concurrent_calls, &tasks[i]) == 0);
    }
    for (int i = 0; i < 4; ++i)
        assert(pthread_join(workers[i], NULL) == 0);

    cHTTPX_AppShutdown(&app);
    cHTTPX_AppShutdown(&remote_app);
    unlink(file_response_path);

    puts("multi-server App integration tests passed");
    return 0;
}
