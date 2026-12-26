/* Linux loopback HTTP/1.1 and request allocation benchmark. See compare-http1.sh. */
#define _GNU_SOURCE
#include "libchttpx.h"

#include <assert.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>

enum { WARMUP = 120, CLIENTS = 8 };

static chttpx_serv_t* server;
static const char json[] = "{\"ok\":true}";
static unsigned char binary[65536];
static uint64_t latency[CLIENTS * SAMPLES];

/* Count direct linker-visible allocations during the warm-up only. This avoids
 * contended counter updates in the timed loop. Bytes are requested sizes, not RSS. */
static atomic_bool tracking;
static atomic_uint_fast64_t calls;
static atomic_uint_fast64_t bytes;

void* __real_malloc(size_t);
void* __real_calloc(size_t, size_t);
void* __real_realloc(void*, size_t);
char* __real_strdup(const char*);

static void record_allocation(size_t size)
{
    atomic_fetch_add_explicit(&calls, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&bytes, size, memory_order_relaxed);
}

void* __wrap_malloc(size_t size)
{
    if (atomic_load_explicit(&tracking, memory_order_relaxed))
        record_allocation(size);
    return __real_malloc(size);
}

void* __wrap_calloc(size_t count, size_t width)
{
    if (atomic_load_explicit(&tracking, memory_order_relaxed))
        record_allocation(count * width);
    return __real_calloc(count, width);
}

void* __wrap_realloc(void* ptr, size_t size)
{
    if (atomic_load_explicit(&tracking, memory_order_relaxed))
        record_allocation(size);
    return __real_realloc(ptr, size);
}

char* __wrap_strdup(const char* str)
{
    if (atomic_load_explicit(&tracking, memory_order_relaxed))
        record_allocation(strlen(str) + 1);
    return __real_strdup(str);
}

static uint64_t now_ns(clockid_t clock)
{
    struct timespec t;
    assert(clock_gettime(clock, &t) == 0);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int compare_latency(const void* a, const void* b)
{
    uint64_t left = *(const uint64_t*)a;
    uint64_t right = *(const uint64_t*)b;
    return (left > right) - (left < right);
}

static void serve_json(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResJson(200, json);
}

static void serve_binary(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResBinary(200, cHTTPX_CTYPE_OCTET, binary, sizeof(binary));
}

static int connect_local(void)
{
    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(server->port),
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
    };

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(connect(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0);
    return fd;
}

static void wait_for_clients(size_t expected)
{
    uint64_t start = now_ns(CLOCK_MONOTONIC);
    while (__atomic_load_n(&server->current_clients, __ATOMIC_SEQ_CST) != expected)
    {
        assert(now_ns(CLOCK_MONOTONIC) - start < 5000000000ULL);
        usleep(1000);
    }
}

typedef struct
{
    int fd;
    unsigned connections;
    char request[256];
    size_t request_size;
    char length_header[64];
    const void* body;
    size_t body_size;
    bool force_close;
} client_t;

static void disconnect(client_t* client)
{
    if (client->fd >= 0)
    {
        close(client->fd);
        client->fd = -1;
    }
}

/* One outstanding request. Validate the complete binary body using Content-Length
 * before deciding whether the next request can use this socket. Never retry. */
static void exchange(client_t* client)
{
    if (client->fd < 0)
    {
        client->fd = connect_local();
        client->connections++;
    }
    assert(cHTTPX_SendAll(client->fd, client->request, client->request_size) == cHTTPX_OK);

    char buffer[4096 + sizeof(binary) + 1];
    size_t used = 0;
    char* end = NULL;
    while (!end)
    {
        ssize_t n = recv(client->fd, buffer + used, sizeof(buffer) - 1 - used, 0);
        assert(n > 0);
        used += (size_t)n;
        buffer[used] = '\0';
        end = strstr(buffer, "\r\n\r\n");
    }

    end[2] = '\0';
    assert(strncmp(buffer, "HTTP/1.1 200 ", 13) == 0);
    assert(strcasestr(buffer, client->length_header));
    bool closing = strcasestr(buffer, "\r\nConnection: close\r\n") != NULL;
    assert(!client->force_close || closing);

    char* body = end + 4;
    size_t total = (size_t)(body - buffer) + client->body_size;
    assert(used <= total && total < sizeof(buffer));
    while (used < total)
    {
        ssize_t n = recv(client->fd, buffer + used, total - used, 0);
        assert(n > 0);
        used += (size_t)n;
    }

    assert(memcmp(body, client->body, client->body_size) == 0);
    if (closing)
        disconnect(client);
}

/* Cover both a small request and a burst of short-lived allocations. */
static void allocate_small(unsigned count)
{
    static chttpx_request_t req;

    for (unsigned i = 0; i < count; ++i)
    {
        unsigned char* data = cHTTPX_Alloc(&req, 64);
        assert(data && !data[0] && !data[63]);
        data[0] = data[63] = 42;
    }
    cHTTPX_RequestCleanup(&req);
}

static void allocate_four(client_t* unused)
{
    (void)unused;
    allocate_small(4);
}

static void allocate_many(client_t* unused)
{
    (void)unused;
    allocate_small(32);
}

static void measure(const char* name, unsigned idle, client_t* client, void (*operation)(client_t*))
{
    calls = bytes = 0;
    tracking = true;
    for (int i = 0; i < WARMUP; ++i)
        operation(client);
    tracking = false;

    disconnect(client);
    wait_for_clients(idle);
    client->connections = 0;

    /* Include initial connect and all reconnects. CPU covers both endpoints. */
    uint64_t cpu = now_ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t start = now_ns(CLOCK_MONOTONIC);
    for (int i = 0; i < SAMPLES; ++i)
    {
        uint64_t before = now_ns(CLOCK_MONOTONIC);
        operation(client);
        latency[i] = now_ns(CLOCK_MONOTONIC) - before;
    }
    uint64_t elapsed = now_ns(CLOCK_MONOTONIC) - start;
    cpu = now_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;

    disconnect(client);
    wait_for_clients(idle);
    qsort(latency, SAMPLES, sizeof(*latency), compare_latency);

    printf("%s,%u,%d,%u,%.1f,%.1f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%.1f\n",
           name, idle, SAMPLES, client->connections, SAMPLES * 1e9 / elapsed, (double)cpu / SAMPLES,
           latency[(SAMPLES * 50 - 1) / 100], latency[(SAMPLES * 95 - 1) / 100],
           latency[(SAMPLES * 99 - 1) / 100], (double)calls / WARMUP, (double)bytes / WARMUP);
}

static client_t make_client(bool large, bool force_close)
{
    client_t client = {
        .fd = -1,
        .body = large ? (const void*)binary : (const void*)json,
        .body_size = large ? sizeof(binary) : sizeof(json) - 1,
        .force_close = force_close,
    };

    snprintf(client.length_header, sizeof(client.length_header), "\r\nContent-Length: %zu\r\n", client.body_size);
    int n = snprintf(client.request, sizeof(client.request),
                     "GET /%s HTTP/1.1\r\nHost: localhost\r\nX-Request-ID: bench\r\n%s\r\n",
                     large ? "binary" : "json", force_close ? "Connection: close\r\n" : "");
    assert(n > 0 && (size_t)n < sizeof(client.request));
    client.request_size = (size_t)n;
    return client;
}

static void measure_http(const char* name, unsigned idle, bool large, bool force_close)
{
    client_t client = make_client(large, force_close);
    measure(name, idle, &client, exchange);
}

typedef struct
{
    pthread_barrier_t* barrier;
    uint64_t* times;
    unsigned connections;
} load_t;

static void* run_client(void* arg)
{
    load_t* load = arg;
    client_t client = make_client(false, false);

    for (int i = 0; i < WARMUP; ++i)
        exchange(&client);

    disconnect(&client);
    client.connections = 0;
    pthread_barrier_wait(load->barrier);
    pthread_barrier_wait(load->barrier);

    for (size_t i = 0; i < SAMPLES; ++i)
    {
        uint64_t before = now_ns(CLOCK_MONOTONIC);
        exchange(&client);
        load->times[i] = now_ns(CLOCK_MONOTONIC) - before;
    }

    load->connections = client.connections;
    pthread_barrier_wait(load->barrier);
    disconnect(&client);
    return NULL;
}

/* Warm up in parallel, then start all clients together. Each client owns
 * its connection and its portion of the latency array. */
static void measure_parallel(void)
{
    pthread_t threads[CLIENTS];
    load_t clients[CLIENTS];
    pthread_barrier_t barrier;
    assert(pthread_barrier_init(&barrier, NULL, CLIENTS + 1) == 0);

    calls = bytes = 0;
    tracking = true;
    for (unsigned i = 0; i < CLIENTS; ++i)
    {
        clients[i] = (load_t){.barrier = &barrier, .times = latency + i * SAMPLES};
        assert(pthread_create(&threads[i], NULL, run_client, &clients[i]) == 0);
    }

    pthread_barrier_wait(&barrier);
    tracking = false;
    wait_for_clients(0);

    uint64_t cpu = now_ns(CLOCK_PROCESS_CPUTIME_ID);
    uint64_t start = now_ns(CLOCK_MONOTONIC);
    pthread_barrier_wait(&barrier);
    pthread_barrier_wait(&barrier);
    uint64_t elapsed = now_ns(CLOCK_MONOTONIC) - start;
    cpu = now_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;

    unsigned connections = 0;
    for (unsigned i = 0; i < CLIENTS; ++i)
    {
        assert(pthread_join(threads[i], NULL) == 0);
        connections += clients[i].connections;
    }
    pthread_barrier_destroy(&barrier);
    wait_for_clients(0);

    size_t count = CLIENTS * SAMPLES;
    qsort(latency, count, sizeof(*latency), compare_latency);
    printf("json_parallel8,0,%zu,%u,%.1f,%.1f,%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.3f,%.1f\n",
           count, connections, count * 1e9 / elapsed, (double)cpu / count,
           latency[(count * 50 - 1) / 100], latency[(count * 95 - 1) / 100], latency[(count * 99 - 1) / 100],
           (double)calls / (CLIENTS * WARMUP), (double)bytes / (CLIENTS * WARMUP));
}

int main(void)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    for (size_t i = 0; i < sizeof(binary); ++i)
        binary[i] = (unsigned char)i;

    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);
    chttpx_config_t config = cHTTPX_DefaultConfig();
    config.port = 0;
    config.network_mode = cHTTPX_NETWORK_IPV4;
    config.max_clients = IDLE_CLIENTS + 32;
    config.log_level = cHTTPX_LOG_OFF;

    server = cHTTPX_AppServerBind(&app, "bench", &config, "127.0.0.1");
    assert(server);
    chttpx_router_t router = cHTTPX_RoutePathPrefix(server, "");
    assert(cHTTPX_Get(&router, "/json", serve_json));
    assert(cHTTPX_Get(&router, "/binary", serve_binary));
    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);

    if (getenv("BENCH_PARALLEL_ONLY"))
    {
        measure_parallel();
        cHTTPX_AppShutdown(&app);
        return 0;
    }

    if (getenv("BENCH_CLOSE_ONLY"))
    {
        measure_http("json_close", 0, false, true);
        measure_http("bin64k_close", 0, true, true);
        cHTTPX_AppShutdown(&app);
        return 0;
    }

    client_t local = {.fd = -1};
    measure("alloc4", 0, &local, allocate_four);
    measure("alloc32", 0, &local, allocate_many);
    measure_http("json_close", 0, false, true);
    measure_http("json_default", 0, false, false);
    measure_http("bin64k_close", 0, true, true);
    measure_http("bin64k_default", 0, true, false);
    measure_parallel();

    /* Hold accepted sockets silent on both revisions. Only the active client
     * exchanges data. The explicit-close case isolates connection bookkeeping. */
    static int peers[IDLE_CLIENTS];
    for (size_t i = 0; i < IDLE_CLIENTS; ++i)
    {
        peers[i] = connect_local();
        if ((i + 1) % 64 == 0)
            wait_for_clients(i + 1);
    }
    wait_for_clients(IDLE_CLIENTS);

    measure_http("json_close", IDLE_CLIENTS, false, true);
    measure_http("json_default", IDLE_CLIENTS, false, false);

    for (size_t i = 0; i < IDLE_CLIENTS; ++i)
        close(peers[i]);
    cHTTPX_AppShutdown(&app);
    return 0;
}
