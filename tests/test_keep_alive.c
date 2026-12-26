#include "libchttpx.h"

#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define PING "GET /ping HTTP/1.1\r\nHost: localhost\r\n\r\n"
#define LAST "GET /ping HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n"
#define FILE_BYTES (2 * 65536 + 37)

static char file_path[] = "/tmp/libchttpx-keepalive-XXXXXX";
static unsigned char payload[4 * 1024 * 1024 + 19];

static void ping(chttpx_request_t* req, chttpx_response_t* res)
{
    assert(!req->body_size && !req->content_length);
    assert(!cHTTPX_HeaderGet(req, "X-Previous"));
    assert(!req->files_count);
    *res = cHTTPX_ResJson(200, "{\"ok\":1}");
}

static void echo(chttpx_request_t* req, chttpx_response_t* res)
{
    /* Borrowed data must survive until the response is sent. */
    res->status = 200;
    res->content_type = cHTTPX_CTYPE_TEXT;
    res->body = req->body;
    res->body_size = req->body_size;
}

static void binary(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResBinary(200, cHTTPX_CTYPE_OCTET, payload, sizeof(payload));
}

static void file(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResFile(200, cHTTPX_CTYPE_OCTET, file_path);
}

static void finish(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResNoContent();
    assert(cHTTPX_HeaderAdd(res, "Connection", "close") == 0);
}

static int connect_client(uint16_t port)
{
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);

    struct timeval timeout = {.tv_sec = 5};
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(port),
    };
    assert(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    return fd;
}

static void send_request(int fd, const char* text)
{
    assert(cHTTPX_SendAll(fd, text, strlen(text)) == cHTTPX_OK);
}

static void expect_end(int fd)
{
    char byte;
    assert(recv(fd, &byte, 1, 0) == 0);
    close(fd);
}

/* Read one response without consuming bytes from the next one. */
static void expect_response(int fd, int status, bool closing, const void* body, size_t size)
{
    char headers[2048];
    size_t used = 0;
    do
    {
        assert(used < sizeof(headers) - 1);
        assert(recv(fd, headers + used, 1, 0) == 1);
        ++used;
    } while (used < 4 || memcmp(headers + used - 4, "\r\n\r\n", 4));
    headers[used] = '\0';

    int received = 0;
    assert(sscanf(headers, "HTTP/1.1 %d", &received) == 1 && received == status);
    assert((strstr(headers, "\r\nConnection: close\r\n") != NULL) == closing);

    size_t length = 0;
    char* field = strstr(headers, "\r\nContent-Length: ");
    if (status != 204)
        assert(field && sscanf(field, "\r\nContent-Length: %zu", &length) == 1);
    if (body)
        assert(length == size);

    unsigned char buffer[8192];
    size_t offset = 0;
    while (offset < length)
    {
        size_t count = length - offset;
        if (count > sizeof(buffer))
            count = sizeof(buffer);

        ssize_t n = recv(fd, buffer, count, 0);
        assert(n > 0);
        if (body)
            assert(!memcmp(buffer, (const unsigned char*)body + offset, (size_t)n));
        offset += (size_t)n;
    }
}

static void expect_ping(int fd, bool closing)
{
    expect_response(fd, 200, closing, "{\"ok\":1}", 8);
}

static void test_pipeline(uint16_t port)
{
    int fd = connect_client(port);
    send_request(fd, "POST /echo HTTP/1.1\r\nHost: localhost\r\nX-Previous: set\r\n"
                     "Content-Type: text/plain\r\nContent-Length: 5\r\n\r\nfirst"
                     "POST /echo HTTP/1.1\r\nHost: localhost\r\nContent-Type: text/plain\r\n"
                     "Transfer-Encoding: chunked\r\n\r\n3\r\nsec\r\n3\r\nond\r\n0\r\nX-End: yes\r\n\r\n"
                     PING "GET /pi");
    expect_response(fd, 200, false, "first", 5);
    expect_response(fd, 200, false, "second", 6);
    expect_ping(fd, false);

    send_request(fd, "ng HTTP/1.1\r\nHost: localhost\r\nConnection: keep-alive, ClOsE\r\n\r\n" PING);
    expect_ping(fd, true);
    expect_end(fd);
}

static void test_large_responses(uint16_t port)
{
    int fd = connect_client(port);
    send_request(fd, "GET /file HTTP/1.1\r\nHost: localhost\r\n\r\n"
                     "GET /binary HTTP/1.1\r\nHost: localhost\r\n\r\n");
    expect_response(fd, 200, false, payload, FILE_BYTES);

    /* A large response may still be in flight when the peer half-closes. */
    send_request(fd, LAST);
    assert(shutdown(fd, SHUT_WR) == 0);
    expect_response(fd, 200, false, payload, sizeof(payload));
    expect_ping(fd, true);
    expect_end(fd);
}

static void test_body_boundary(uint16_t port)
{
    int fd = connect_client(port);
    size_t size = 3 * BUFFER_SIZE + 17;
    char header[256];
    snprintf(header, sizeof(header), "POST /echo HTTP/1.1\r\nHost: localhost\r\n"
                                     "Content-Type: text/plain\r\nContent-Length: %zu\r\n\r\n", size);
    send_request(fd, header);

    unsigned char* input = malloc(size + sizeof(LAST) - 1);
    assert(input);
    memcpy(input, payload, size);
    memcpy(input + size, LAST, sizeof(LAST) - 1);
    assert(cHTTPX_SendAll(fd, input, size + sizeof(LAST) - 1) == cHTTPX_OK);
    free(input);

    expect_response(fd, 200, false, payload, size);
    expect_ping(fd, true);
    expect_end(fd);
}

static void test_close_policy(uint16_t port)
{
    int fd = connect_client(port);
    send_request(fd, PING "GET /finish HTTP/1.1\r\nHost: localhost\r\n\r\n" PING);
    expect_ping(fd, false);
    expect_response(fd, 204, true, NULL, 0);
    expect_end(fd);

    fd = connect_client(port);
    send_request(fd, PING "GET /ping?bad=%zz HTTP/1.1\r\nHost: localhost\r\n\r\n" PING);
    expect_ping(fd, false);
    expect_response(fd, 400, true, NULL, 0);
    expect_end(fd);

    fd = connect_client(port);
    send_request(fd, PING "POST /echo HTTP/1.1\r\nContent-Length: 9999999\r\n\r\n");
    expect_ping(fd, false);
    expect_response(fd, 413, true, NULL, 0);
    expect_end(fd);
}

static void test_request_limit(uint16_t port)
{
    enum { REQUESTS = 1000 };
    int fd = connect_client(port);
    for (int i = 0; i < REQUESTS; ++i)
    {
        send_request(fd, PING);
        expect_ping(fd, i == REQUESTS - 1);
    }

    expect_end(fd);
}

static void test_idle_timeout(uint16_t port)
{
    int fd = connect_client(port);
    send_request(fd, PING);
    expect_ping(fd, false);

    struct pollfd pfd = {.fd = fd, .events = POLLIN};
    assert(poll(&pfd, 1, 100) == 0);
    assert(poll(&pfd, 1, 3000) == 1);
    expect_end(fd);
}

int main(void)
{
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = (unsigned char)i;

    int file_fd = mkstemp(file_path);
    assert(file_fd >= 0);
    assert(write(file_fd, payload, FILE_BYTES) == FILE_BYTES);
    close(file_fd);

    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);

    chttpx_config_t config = cHTTPX_DefaultConfig();
    config.port = 0;
    config.idle_timeout_sec = 1;
    config.max_body_size = 128 * 1024;
    config.max_upload_size = 128 * 1024;
    chttpx_serv_t* server = cHTTPX_AppServerBind(&app, "keep-alive", &config, "127.0.0.1");
    assert(server);

    chttpx_router_t router = cHTTPX_RoutePathPrefix(server, "");
    assert(cHTTPX_Get(&router, "/ping", ping));
    assert(cHTTPX_Post(&router, "/echo", echo));
    assert(cHTTPX_Get(&router, "/file", file));
    assert(cHTTPX_Get(&router, "/binary", binary));
    assert(cHTTPX_Get(&router, "/finish", finish));
    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);

    test_pipeline(server->port);
    test_body_boundary(server->port);
    test_large_responses(server->port);
    test_close_policy(server->port);
    test_request_limit(server->port);
    test_idle_timeout(server->port);

    cHTTPX_AppShutdown(&app);
    unlink(file_path);
    puts("HTTP/1.1 keep-alive tests passed");
    return 0;
}
