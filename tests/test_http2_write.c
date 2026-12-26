#include "libchttpx.h"
#include "cHTTPX_event.h"
#include "cHTTPX_tls.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>

enum write_phase
{
    IDLE,
    PARTIAL_WRITE,
    WAIT_WRITE,
    WAIT_READ,
    RESUMING,
    COMPLETE
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static enum write_phase phase;
static pthread_t worker;
static chttpx_socket_t server_fd;
static const unsigned char* pending;
static size_t remaining;
static uint32_t expected_event;

int __real__chttpx_io_send_nonblocking(chttpx_socket_t fd, void* tls, const void* data, size_t size);
int __real__chttpx_event_add(chttpx_event_loop_t* loop, chttpx_socket_t fd, uint32_t events, void* data);

int __wrap__chttpx_event_add(chttpx_event_loop_t* loop, chttpx_socket_t fd, uint32_t events, void* data)
{
    pthread_mutex_lock(&lock);
    if (fd == server_fd && expected_event)
    {
        assert(!pthread_equal(pthread_self(), worker));
        assert(events == expected_event);
        expected_event = 0;

        /* Simulate readiness for TLS WANT_READ on a plain TCP connection.
         * The client waits for its response and will not send another frame. */
        events = CHTTPX_EVENT_WRITE;
    }
    pthread_mutex_unlock(&lock);
    return __real__chttpx_event_add(loop, fd, events, data);
}

int __wrap__chttpx_io_send_nonblocking(chttpx_socket_t fd, void* tls, const void* data, size_t size)
{
    pthread_mutex_lock(&lock);
    if (phase == IDLE || fd != server_fd)
    {
        pthread_mutex_unlock(&lock);
        return __real__chttpx_io_send_nonblocking(fd, tls, data, size);
    }

    int sent;
    if (phase == RESUMING)
    {
        assert(!pthread_equal(pthread_self(), worker));
        assert(!expected_event);
        assert(data == pending && size == remaining);
        sent = __real__chttpx_io_send_nonblocking(fd, tls, data, size);
    }
    else
    {
        assert(phase == PARTIAL_WRITE || phase == WAIT_WRITE || phase == WAIT_READ);
        assert(pthread_equal(pthread_self(), worker));
        pending = data;
        remaining = size;

        if (phase == PARTIAL_WRITE)
        {
            /* Split the first frame header so replaying the prefix breaks the stream. */
            assert(size > 5);
            sent = __real__chttpx_io_send_nonblocking(fd, tls, data, 5);
            assert(sent > 0 && sent <= 5);
        }
        else
        {
            expected_event = phase == WAIT_READ ? CHTTPX_EVENT_READ : CHTTPX_EVENT_WRITE;
            sent = phase == WAIT_READ ? CHTTPX_IO_WANT_READ : CHTTPX_IO_WANT_WRITE;
        }

        phase = RESUMING;
    }

    if (sent > 0)
    {
        assert((size_t)sent <= remaining);
        pending += sent;
        remaining -= (size_t)sent;
        if (!remaining)
            phase = COMPLETE;
    }
    pthread_mutex_unlock(&lock);
    return sent;
}

static void echo_path(chttpx_request_t* req, chttpx_response_t* res)
{
    /* Leave the initial SETTINGS exchange alone. */
    pthread_mutex_lock(&lock);
    assert(phase == IDLE);
    server_fd = req->client_fd;
    worker = pthread_self();
    if (strcmp(req->path, "/partial") == 0)
        phase = PARTIAL_WRITE;
    else if (strcmp(req->path, "/wait-write") == 0)
        phase = WAIT_WRITE;
    else if (strcmp(req->path, "/wait-read") == 0)
        phase = WAIT_READ;
    pthread_mutex_unlock(&lock);

    *res = cHTTPX_ResHtml(cHTTPX_StatusOK, "%s", req->path);
}

static void check_call(chttpx_request_t* source, const char* path, enum write_phase expected)
{
    chttpx_response_t res;
    assert(cHTTPX_Call(source, "remote", cHTTPX_MethodGet, path, &res) == cHTTPX_OK);
    assert(res.status == cHTTPX_StatusOK);
    assert(res.body_size == strlen(path));
    assert(memcmp(res.body, path, res.body_size) == 0);
    cHTTPX_ResponseCleanup(&res);

    pthread_mutex_lock(&lock);
    assert(phase == expected);
    phase = IDLE;
    pthread_mutex_unlock(&lock);
}

int main(void)
{
    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);

    chttpx_config_t config = cHTTPX_DefaultConfig();
    config.port = 0;
    config.metrics_enabled = true;
    chttpx_serv_t* server = cHTTPX_AppServerBind(&app, "local", &config, "127.0.0.1");
    assert(server);

    chttpx_router_t router = cHTTPX_RoutePathPrefix(server, "");
    assert(cHTTPX_Get(&router, "/partial", echo_path));
    assert(cHTTPX_Get(&router, "/wait-write", echo_path));
    assert(cHTTPX_Get(&router, "/wait-read", echo_path));
    assert(cHTTPX_Get(&router, "/next", echo_path));

    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", server->port);
    assert(cHTTPX_AppRemote(&app, "remote", url) == cHTTPX_OK);
    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);

    chttpx_request_t source = {._server = server};
    check_call(&source, "/partial", COMPLETE);
    check_call(&source, "/next", IDLE);
    check_call(&source, "/wait-write", COMPLETE);
    check_call(&source, "/next", IDLE);
    check_call(&source, "/wait-read", COMPLETE);
    check_call(&source, "/next", IDLE);

    chttpx_metrics_t metrics;
    assert(cHTTPX_ServerMetrics(server, &metrics) == cHTTPX_OK);
    assert(metrics.connections_accepted_total == 1);
    assert(metrics.requests_total == 6);
    cHTTPX_AppShutdown(&app);

    puts("HTTP/2 partial write and retry tests passed");
    return 0;
}
