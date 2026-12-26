#include "libchttpx.h"
#include "cHTTPX_body.h"
#include "cHTTPX_headers.h"

#include "cHTTPX_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int cleanup_calls;

/** @param value Pointer to an int; value is summed into cleanup_calls before free. */
static void count_cleanup(void* value)
{
    cleanup_calls += *(int*)value;
    free(value);
}

/** Custom validator used by test_bind_and_json; accepts only "valid_user". */
static bool username_validator(const void* value, char* error, size_t error_size)
{
    if (strcmp(value, "valid_user") == 0)
        return true;
    snprintf(error, error_size, "invalid username");
    return false;
}

/** No-op middleware that always continues the chain. */
static chttpx_middleware_result_t middleware(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    (void)res;
    return next;
}

/** Returns HTTP 204 No Content. */
static void handler(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResNoContent();
}

/** Verifies alloc, defer, context, and cleanup callback ordering. */
static void test_request_lifecycle(void)
{
    cleanup_calls = 0;
    chttpx_request_t req = {0};
    char* text = cHTTPX_Strdup(&req, "owned");
    assert(text && strcmp(text, "owned") == 0);

    int* resource = malloc(sizeof(*resource));
    *resource = 2;
    assert(cHTTPX_Defer(&req, resource, count_cleanup) == 0);

    int* context = malloc(sizeof(*context));
    *context = 3;
    assert(cHTTPX_ContextSet(&req, "auth", context, count_cleanup) == 0);
    assert(cHTTPX_ContextGet(&req, "auth") == context);

    cHTTPX_RequestCleanup(&req);
    assert(cleanup_calls == 5);
}

/** Repeated allocations must be zeroed, including after reusing string storage. */
static void test_request_memory_pool(void)
{
    chttpx_request_t req = {0};
    const size_t sizes[] = {1, 32, 33, 128, 129};
    char source[129];

    assert(!cHTTPX_Alloc(&req, 0));
    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(sizes); ++i)
    {
        size_t size = sizes[i];
        memset(source, 'x', size - 1);
        source[size - 1] = '\0';

        /* Fill the cache and exercise the uncached overflow path too. */
        for (size_t j = 0; j < 48; ++j)
        {
            char* text = cHTTPX_Strdup(&req, source);
            assert(text && !strcmp(text, source));
        }
        cHTTPX_RequestCleanup(&req);

        unsigned char* bytes = cHTTPX_Alloc(&req, size);
        assert(bytes);
        for (size_t j = 0; j < size; ++j)
            assert(bytes[j] == 0);

        char* text = cHTTPX_Strdup(&req, source);
        assert(text && cHTTPX_Detach(&req, text) == text);
        assert(cHTTPX_Detach(&req, bytes) == bytes);
        assert(!cHTTPX_Detach(&req, bytes));
        cHTTPX_RequestCleanup(&req);

        assert(!strcmp(text, source));
        free(text);
        free(bytes);
    }
}

static void record_cleanup(void* resource)
{
    *(int*)resource = ++cleanup_calls;
}

/** Skip detached callbacks at block boundaries and preserve LIFO order. */
static void test_cleanup_order(void)
{
    chttpx_request_t req = {0};
    int order[320] = {0};
    cleanup_calls = 0;

    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(order); ++i)
        assert(cHTTPX_Defer(&req, &order[i], record_cleanup) == 0);

    assert(cHTTPX_Detach(&req, &order[31]) == &order[31]);
    assert(cHTTPX_Detach(&req, &order[32]) == &order[32]);
    assert(cHTTPX_Detach(&req, &order[319]) == &order[319]);
    assert(cHTTPX_Defer(&req, &order[319], record_cleanup) == 0);
    cHTTPX_RequestCleanup(&req);
    cHTTPX_RequestCleanup(&req);

    int expected = 0;
    for (size_t i = CHTTPX_ARRAY_LEN(order); i-- > 0;)
    {
        if (i == 31 || i == 32)
            assert(order[i] == 0);
        else
        {
            ++expected;
            assert(order[i] == expected);
        }
    }

    assert(cleanup_calls == expected);
}

static void* allocate_on_worker(void* request)
{
    chttpx_request_t* req = request;
    for (int i = 0; i < 8; ++i)
        assert(cHTTPX_Alloc(req, 32));
    cHTTPX_RequestCleanup(req);

    return cHTTPX_Strdup(req, "still in use");
}

/** Thread exit frees only cached memory, never a request still in use. */
static void test_request_thread_exit(void)
{
    chttpx_request_t req = {0};
    pthread_t thread;
    void* text = NULL;

    assert(pthread_create(&thread, NULL, allocate_on_worker, &req) == 0);
    assert(pthread_join(thread, &text) == 0);
    assert(text && !strcmp(text, "still in use"));
    cHTTPX_RequestCleanup(&req);
}

/** Stresses context and defer registries beyond initial hash capacity. */
static void test_request_internal_indexes(void)
{
    chttpx_request_t req = {0};

    for (size_t i = 0; i < 80; ++i)
    {
        char name[32];
        snprintf(name, sizeof(name), "ctx-%zu", i);

        int* value = malloc(sizeof(*value));
        assert(value);
        *value = (int)i;

        assert(cHTTPX_ContextSet(&req, name, value, free) == 0);
    }

    for (size_t i = 0; i < 80; ++i)
    {
        char name[32];
        snprintf(name, sizeof(name), "ctx-%zu", i);

        int* value = cHTTPX_ContextGet(&req, name);
        assert(value && *value == (int)i);
    }

    int* detached = cHTTPX_ContextDetach(&req, "ctx-40");
    assert(detached && *detached == 40);
    assert(cHTTPX_ContextGet(&req, "ctx-40") == NULL);
    free(detached);

    for (size_t i = 0; i < 96; ++i)
    {
        int* value = malloc(sizeof(*value));
        assert(value);
        *value = (int)i;
        assert(cHTTPX_Defer(&req, value, free) == 0);
    }

    cHTTPX_RequestCleanup(&req);
}

/** Covers route params, query parsing, and typed query accessors. */
static void test_typed_values(void)
{
    chttpx_request_t req = {0};
    strcpy(req.params[0].name, "id");
    strcpy(req.params[0].value, "18446744073709551615");
    req.params_count = 1;
    uint64_t id;
    assert(cHTTPX_ParamU64(&req, "id", &id));
    assert(id == UINT64_MAX);
    strcpy(req.params[0].value, "-1");
    assert(!cHTTPX_ParamU64(&req, "id", &id));

    char query[] = "name=Artem%20Vlasov&enabled=true&offset=42&path=%2Fapi%2Fv2";
    _parse_req_query(&req, query);
    assert(strcmp(cHTTPX_Query(&req, "name"), "Artem Vlasov") == 0);
    assert(strcmp(cHTTPX_Query(&req, "path"), "/api/v2") == 0);
    bool enabled;
    assert(cHTTPX_QueryBool(&req, "enabled", &enabled) && enabled);
    assert(cHTTPX_QueryU64(&req, "offset", &id) && id == 42);
    for (size_t i = 0; i < req.query_count; i++)
    {
        free(req.query[i].name);
        free(req.query[i].value);
    }
    free(req.query);
}

/** Covers BindJSON, JsonObject, and JSON escaping in responses. */
static void test_bind_and_json(void)
{
    chttpx_request_t req = {0};
    const char source[] = "{\"username\":\"  VALID_USER  \"}";
    req.body_size = strlen(source);
    req.body = malloc(req.body_size);
    assert(req.body);
    memcpy(req.body, source, req.body_size);
    strcpy(req.language, "en");
    char* username = NULL;
    chttpx_validation_t fields[] = {cHTTPX_StringField("username", &username, true, 3, 32, cHTTPX_TRIM | cHTTPX_LOWERCASE, username_validator)};
    chttpx_response_t response = {0};
    assert(cHTTPX_BindJSON(&req, fields, CHTTPX_ARRAY_LEN(fields)) == cHTTPX_BIND_OK);
    assert(strcmp(username, "valid_user") == 0);

    chttpx_json_t* object = cHTTPX_JsonObject(&req);
    assert(object);
    assert(cHTTPX_JsonString(object, "message", "quote: \"") == 0);
    assert(cHTTPX_JsonNumber(object, "id", 42) == 0);
    response = cHTTPX_ResJsonObject(cHTTPX_StatusOK, object);
    assert(response.body_ownership == cHTTPX_BODY_OWNED);
    assert(strstr((const char*)response.body, "\\\"") != NULL);
    cHTTPX_ResponseCleanup(&response);
    free(req.body);
    req.body = NULL;
    cHTTPX_RequestCleanup(&req);
}

/** Parses a small in-memory multipart form and temp file lifecycle. */
static void test_multipart(void)
{
    chttpx_request_t req = {0};
    const char body[] = "--AaB03x\r\nContent-Disposition: form-data; name=\"title\"\r\n\r\nhello\r\n"
                        "--AaB03x\r\nContent-Disposition: form-data; name=\"file\"; filename=\"a.txt\"\r\n"
                        "Content-Type: text/plain\r\n\r\ndata\r\n--AaB03x--\r\n";
    strcpy(req.content_type, "multipart/form-data; boundary=AaB03x");
    req.body = (unsigned char*)body;
    req.body_size = strlen(body);
    req.content_length = req.body_size;
    _parse_media(&req, NULL, 0);
    assert(req._parse_status == 0);
    assert(strcmp(cHTTPX_FormValue(&req, "title"), "hello") == 0);
    const chttpx_file_t* file = cHTTPX_FormFile(&req, "file");
    assert(file && file->size == 4 && strcmp(file->original_name, "a.txt") == 0);
    char path[512];
    snprintf(path, sizeof(path), "%s", file->path);
    FILE* uploaded = fopen(path, "rb");
    assert(uploaded);
    fclose(uploaded);
    cHTTPX_RequestCleanup(&req);
    assert(fopen(path, "rb") == NULL);
}

/** Ensures header parsing stops at the header/body boundary. */
static void test_header_boundary(void)
{
    chttpx_request_t req = {0};
    char request[] = "POST /body HTTP/2\r\n"
                     "Host: localhost\r\n"
                     "Content-Length: 13\r\n\r\n"
                     "Fake: header\r\n";

    _parse_req_headers(&req, request, strlen(request));
    assert(req._parse_status == 0);
    assert(req.headers_count == 2);
    assert(strcmp(cHTTPX_HeaderGet(&req, "Host"), "localhost") == 0);
    assert(cHTTPX_HeaderGet(&req, "Fake") == NULL);
}

/** Rejects duplicate Content-Length and unsupported Transfer-Encoding on body parse. */
static void test_request_framing(void)
{
    chttpx_serv_t server = {0};
    server.max_body_size = 1024;
    server.max_upload_size = 1024;

    chttpx_request_t req = {0};
    req._server = &server;
    strcpy(req.content_type, "text/plain");
    strcpy(req.headers[0].name, "Content-Length");
    strcpy(req.headers[0].value, "5");
    strcpy(req.headers[1].name, "Content-Length");
    strcpy(req.headers[1].value, "6");
    req.headers_count = 2;
    char request[] = "POST / HTTP/2\r\nContent-Length: 5\r\nContent-Length: 6\r\n\r\nhello";
    _parse_req_body(&req, 0, request, strlen(request));
    assert(req._parse_status == cHTTPX_StatusBadRequest);

    memset(&req, 0, sizeof(req));
    req._server = &server;
    strcpy(req.content_type, "text/plain");
    strcpy(req.headers[0].name, "Transfer-Encoding");
    strcpy(req.headers[0].value, "gzip");
    req.headers_count = 1;
    _parse_req_body(&req, 0, request, strlen(request));
    assert(req._parse_status == cHTTPX_StatusBadRequest);

}

/** Chunked raw octet-stream upload via disk-backed stream. */
static void test_streamed_raw_chunked_upload(void)
{
    chttpx_serv_t server = {0};
    server.max_body_size = 1024;
    server.max_upload_size = 1024 * 1024;

    chttpx_request_t req = {0};
    req._server = &server;
    strcpy(req.content_type, "application/octet-stream");
    strcpy(req.headers[0].name, "Content-Type");
    strcpy(req.headers[0].value, req.content_type);
    strcpy(req.headers[1].name, "Transfer-Encoding");
    strcpy(req.headers[1].value, "chunked");
    req.headers_count = 2;

    char request[] = "POST /upload HTTP/2\r\n"
                     "Content-Type: application/octet-stream\r\n"
                     "Transfer-Encoding: chunked\r\n\r\n"
                     "8\r\nRAW-DATA\r\n0\r\n\r\n";

    _parse_req_body(&req, 0, request, strlen(request));
    assert(req._parse_status == 0);
    assert(req.body == NULL);
    assert(req._multipart_stream != NULL);
    assert(req.content_length == 8);

    _parse_media(&req, request, strlen(request));
    assert(req._parse_status == 0);
    const chttpx_file_t* file = cHTTPX_RequestFile(&req);
    assert(file && file->size == 8);

    char path[512];
    snprintf(path, sizeof(path), "%s", file->path);
    FILE* uploaded = fopen(path, "rb");
    assert(uploaded);
    char bytes[9] = {0};
    assert(fread(bytes, 1, 8, uploaded) == 8);
    fclose(uploaded);
    assert(strcmp(bytes, "RAW-DATA") == 0);

    cHTTPX_RequestCleanup(&req);
    assert(fopen(path, "rb") == NULL);
}

/** Multipart upload with Content-Length and chunked framing. */
static void test_streamed_multipart(void)
{
    chttpx_serv_t server = {0};
    server.max_body_size = 1024 * 1024;
    server.max_upload_size = 8 * 1024 * 1024;

    chttpx_request_t req = {0};
    req._server = &server;
    const char body[] = "--StreamBoundary\r\n"
                        "Content-Disposition: form-data; name=\"title\"\r\n\r\nhello\r\n"
                        "--StreamBoundary\r\n"
                        "Content-Disposition: form-data; name=\"file\"; filename=\"photo.jpg\"\r\n"
                        "Content-Type: image/jpeg\r\n\r\nJPEGDATA\r\n"
                        "--StreamBoundary--\r\n";
    char request[2048];
    int body_size = (int)strlen(body);
    int request_size = snprintf(request, sizeof(request),
                                "POST /upload HTTP/2\r\nContent-Type: multipart/form-data; boundary=StreamBoundary\r\n"
                                "Content-Length: %d\r\n\r\n%s",
                                body_size, body);
    assert(request_size > 0 && (size_t)request_size < sizeof(request));

    strcpy(req.content_type, "multipart/form-data; boundary=StreamBoundary");
    strcpy(req.headers[0].name, "Content-Type");
    strcpy(req.headers[0].value, req.content_type);
    strcpy(req.headers[1].name, "Content-Length");
    snprintf(req.headers[1].value, sizeof(req.headers[1].value), "%d", body_size);
    req.headers_count = 2;

    _parse_req_body(&req, 0, request, (size_t)request_size);
    assert(req._parse_status == 0);
    assert(req.body == NULL);
    assert(req._multipart_stream != NULL);

    _parse_media(&req, request, (size_t)request_size);
    assert(req._parse_status == 0);
    assert(strcmp(cHTTPX_FormValue(&req, "title"), "hello") == 0);
    const chttpx_file_t* file = cHTTPX_FormFile(&req, "file");
    assert(file && file->size == 8);
    assert(strcmp(file->original_name, "photo.jpg") == 0);

    cHTTPX_RequestCleanup(&req);

    memset(&req, 0, sizeof(req));
    req._server = &server;
    char chunked_body[4096];
    int chunked_body_size = snprintf(chunked_body, sizeof(chunked_body), "%zx\r\n%s\r\n0\r\n\r\n", strlen(body), body);
    assert(chunked_body_size > 0 && (size_t)chunked_body_size < sizeof(chunked_body));

    request_size = snprintf(request, sizeof(request),
                            "POST /upload HTTP/2\r\nContent-Type: multipart/form-data; boundary=StreamBoundary\r\n"
                            "Transfer-Encoding: chunked\r\n\r\n%s",
                            chunked_body);
    assert(request_size > 0 && (size_t)request_size < sizeof(request));

    strcpy(req.content_type, "multipart/form-data; boundary=StreamBoundary");
    strcpy(req.headers[0].name, "Content-Type");
    strcpy(req.headers[0].value, req.content_type);
    strcpy(req.headers[1].name, "Transfer-Encoding");
    strcpy(req.headers[1].value, "chunked");
    req.headers_count = 2;

    _parse_req_body(&req, 0, request, (size_t)request_size);
    assert(req._parse_status == 0);
    assert(req.body == NULL);
    assert(req._multipart_stream != NULL);
    assert(req.content_length == strlen(body));

    _parse_media(&req, request, (size_t)request_size);
    assert(req._parse_status == 0);
    assert(strcmp(cHTTPX_FormValue(&req, "title"), "hello") == 0);
    file = cHTTPX_FormFile(&req, "file");
    assert(file && file->size == 8);

    cHTTPX_RequestCleanup(&req);
}

/** Frees routes registered on a stack-allocated test server. */
static void free_test_routes(chttpx_serv_t* server)
{
    for (size_t i = 0; i < server->routes_count; i++)
    {
        chttpx_route_t* registered = server->routes[i];
        if (!registered)
            continue;
        free((void*)registered->method);
        free((void*)registered->path);
        if (registered->has_upload_policy)
        {
            for (size_t j = 0; j < registered->upload_policy.allowed_types_count; j++)
                free((void*)registered->upload_policy.allowed_types[j]);
            free((void*)registered->upload_policy.allowed_types);
        }
        free(registered);
    }
    free(server->routes);
    server->routes = NULL;
    server->routes_count = 0;
    server->routes_capacity = 0;
}

/** Router groups, middleware stacks, and upload policy snapshotting. */
static void test_routing_api(void)
{
    chttpx_serv_t server = {0};
    server.initialized = true;
    chttpx_router_t api = cHTTPX_RoutePathPrefix(&server, "/api/v2");
    chttpx_router_t private_routes = cHTTPX_RouteGroup(&api, "");
    assert(cHTTPX_RouterUse(&private_routes, middleware) == cHTTPX_OK);

    chttpx_route_t* route = cHTTPX_Get(&private_routes, "/users/me", handler);
    assert(route && strcmp(route->path, "/api/v2/users/me") == 0);
    assert(route->middleware_count == 1);

    /* Force several registry reallocations after retaining the first handle. */
    for (size_t i = 0; i < 64; i++)
    {
        char path[64];
        snprintf(path, sizeof(path), "/generated/%zu", i);
        assert(cHTTPX_Get(&private_routes, path, handler) != NULL);
    }

    assert(strcmp(route->path, "/api/v2/users/me") == 0);
    assert(cHTTPX_RouteUseAfter(route, middleware) == cHTTPX_OK);
    assert(route->after_middleware_count == 1);

    char mutable_type[] = "image/*";
    const char* allowed_types[] = {mutable_type};
    chttpx_upload_policy_t policy = {.max_size = 4096, .allowed_types = allowed_types, .allowed_types_count = 1};
    assert(cHTTPX_RouteUploadPolicy(route, &policy) == cHTTPX_OK);
    mutable_type[0] = 'v';
    assert(strcmp(route->upload_policy.allowed_types[0], "image/*") == 0);

    free_test_routes(&server);
}
/** Verifies that ResFile keeps even a 10 GiB file disk-backed instead of copying it into RAM. */
static void test_large_file_response_is_disk_backed(void)
{
    char path[] = "/tmp/libchttpx-resfile-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);

    const uint64_t file_size = 10ULL * 1024ULL * 1024ULL * 1024ULL;
    off_t sparse_size = (off_t)file_size;
    assert((uint64_t)sparse_size == file_size);
    assert(ftruncate(fd, sparse_size) == 0);
    close(fd);

    chttpx_response_t response = cHTTPX_ResFile(cHTTPX_StatusOK, cHTTPX_CTYPE_OCTET, path);
    assert(response.status == cHTTPX_StatusOK);
    assert(response.body == NULL);
    assert(response._file_stream != NULL);
    assert(response._file_size == file_size);
#if SIZE_MAX >= UINT64_MAX
    assert(response.body_size == (size_t)file_size);
#endif

    cHTTPX_ResponseCleanup(&response);
    assert(response._file_stream == NULL);
    unlink(path);
}

/** Status reasons, MIME helpers, Bearer token, and ResMessage escaping. */
static void test_helpers(void)
{
    assert(strcmp(cHTTPX_StatusReason(404), "Not Found") == 0);
    assert(cHTTPX_MimeIsImage("image/png"));
    assert(cHTTPX_MimeMatch("image/png; charset=binary", "image/*"));
    chttpx_request_t req = {0};
    strcpy(req.headers[0].name, "Authorization");
    strcpy(req.headers[0].value, "bEaReR token");
    req.headers_count = 1;
    assert(strcmp(cHTTPX_BearerToken(&req), "token") == 0);
    chttpx_response_t response = cHTTPX_ResMessage(200, "a \"quoted\" message");
    assert(strstr((const char*)response.body, "\\\"quoted\\\"") != NULL);
    cHTTPX_ResponseCleanup(&response);
}

/** Runs core unit tests for request parsing, binding, and routing helpers. */
static void test_many_form_values(void)
{
    chttpx_request_t req = {0};
    strcpy(req.content_type, cHTTPX_CTYPE_FORM);
    unsigned char body[] = "a=one+two&b=x%3Dy&c=3&d=4&e=5&f=6&g=7&h=8&n%26m=%2B";
    req.body = body;
    req.body_size = sizeof(body) - 1;
    _parse_media(&req, NULL, 0);
    assert(!req._parse_status && req.form_values_count == 9);
    assert(!strcmp(cHTTPX_FormValue(&req, "a"), "one two"));
    assert(!strcmp(cHTTPX_FormValue(&req, "b"), "x=y"));
    assert(!strcmp(cHTTPX_FormValue(&req, "n&m"), "+"));
    cHTTPX_RequestCleanup(&req);

    char big[1024];
    memset(big, 'x', sizeof(big) - 1);
    big[sizeof(big) - 1] = '\0';
    chttpx_response_t res = cHTTPX_ResHtml(200, "[%s]", big);
    assert(res.body_size == sizeof(big) + 1 && res.body[0] == '[' && res.body[res.body_size - 1] == ']');
    cHTTPX_ResponseCleanup(&res);
    res = cHTTPX_ResMessage(200, big);
    assert(res.body_size > sizeof(big) && strstr((const char*)res.body, big));
    cHTTPX_ResponseCleanup(&res);
}

static void test_failed_request_closes_stream(void)
{
    chttpx_serv_t server = {0};
    const char* invalid[] = {"bad\r\n\r\n", "POST /file?name=%zz HTTP/1.1\r\nHost: localhost\r\n\r\n"};
    for (size_t i = 0; i < CHTTPX_ARRAY_LEN(invalid); ++i)
    {
        char headers[128];
        strcpy(headers, invalid[i]);
        FILE* stream = tmpfile();
        assert(stream);
        int fd = fileno(stream);
        char* response = NULL;
        size_t size = 0;
        assert(_chttpx_execute_http1(&server, -1, NULL, headers, strlen(headers), NULL, 0,
                                    stream, 1, NULL, &response, &size, "127.0.0.1", NULL) == cHTTPX_OK);
        assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
        assert(size >= 12 && !memcmp(response, "HTTP/1.1 400", 12));
        free(response);
    }
}

int main(void)
{
    test_failed_request_closes_stream();
    test_many_form_values();
    test_request_lifecycle();
    test_request_memory_pool();
    test_cleanup_order();
    test_request_thread_exit();
    test_request_internal_indexes();
    test_typed_values();
    test_bind_and_json();
    test_multipart();
    test_header_boundary();
    test_request_framing();
    test_streamed_raw_chunked_upload();
    test_streamed_multipart();
    test_routing_api();
    test_large_file_response_is_disk_backed();
    test_helpers();
    puts("all tests passed");
    return 0;
}
