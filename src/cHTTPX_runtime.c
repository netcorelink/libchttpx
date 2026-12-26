#include "cHTTPX_runtime.h"

#include "cHTTPX_event.h"
#include "cHTTPX_timer.h"
#include "cHTTPX_worker.h"
#include "cHTTPX_http.h"
#include "cHTTPX_inet.h"
#include "cHTTPX_metrics.h"
#include "cHTTPX_tls.h"
#include "cHTTPX_http2.h"
#include "cHTTPX_internal.h"
#include "cHTTPX_utils.h"
#include "internal_logger.h"

#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <fcntl.h>
#include <sys/uio.h>

#define CHTTPX_RUNTIME_EVENTS 256
#define CHTTPX_CHUNK_LINE_MAX 128
#define CHTTPX_KEEP_ALIVE_REQUESTS 1000
#define CHTTPX_RETAINED_BUFFER 4096
#define CHTTPX_FILE_CHUNK 65536

/**
 * High-level connection lifecycle state.
 */
typedef enum
{
    CHTTPX_CONN_TLS,
    CHTTPX_CONN_PROTOCOL,
    CHTTPX_CONN_HTTP2_READY,
    CHTTPX_CONN_READING_HEADERS,
    CHTTPX_CONN_READING_BODY,
    CHTTPX_CONN_PROCESSING,
    CHTTPX_CONN_WRITING,
    CHTTPX_CONN_CLOSING
} chttpx_connection_state_t;

/**
 * Chunked transfer decoding sub-state.
 */
typedef enum
{
    CHTTPX_CHUNK_SIZE,
    CHTTPX_CHUNK_SIZE_LF,
    CHTTPX_CHUNK_DATA,
    CHTTPX_CHUNK_DATA_CR,
    CHTTPX_CHUNK_DATA_LF,
    CHTTPX_CHUNK_TRAILER,
    CHTTPX_CHUNK_TRAILER_LF,
    CHTTPX_CHUNK_DONE
} chttpx_chunk_state_t;

struct chttpx_runtime;

/**
 * One accepted client connection in the runtime.
 */
typedef struct chttpx_connection
{
    struct chttpx_runtime* runtime;
    chttpx_serv_t* server;
    chttpx_socket_t fd;
    void* tls_session;
    chttpx_connection_state_t state;
    bool http2;
    uint32_t interest;
    chttpx_h2_server_t* session;
    char client_ip[sizeof(((chttpx_request_t*)0)->client_ip)];
    char* headers;
    size_t header_size;
    size_t header_capacity;
    size_t header_end;
    unsigned char* body;
    size_t body_size;
    size_t body_capacity;
    FILE* body_stream;
    char upload_path[64];
    size_t content_length;
    size_t body_received;
    size_t body_limit;
    bool chunked;
    bool memory_body;
    chttpx_chunk_state_t chunk_state;
    char chunk_line[CHTTPX_CHUNK_LINE_MAX];
    size_t chunk_line_size;
    size_t chunk_remaining;
    size_t chunk_decoded;

    size_t next_request;
    unsigned requests_served;
    chttpx_output_t output;
    size_t write_offset;

    int worker_result;
    uint32_t h2_write_wait;
    uint64_t last_activity_ms;
    chttpx_timer_t timer;
    struct chttpx_connection* previous;
    struct chttpx_connection* next;
    struct chttpx_connection* completion_next;
} chttpx_connection_t;

/**
 * Event loop, worker pool, and connection lists for a server.
 */
typedef struct chttpx_runtime
{
    chttpx_serv_t* server;
    chttpx_event_loop_t* event_loop;
    chttpx_worker_pool_t* worker_pool;
    chttpx_route_index_t* routes;
    bool stopping;
    bool shutdown_started;
    bool listener_registered;
    pthread_mutex_t completion_mutex;
    chttpx_connection_t* completions;
    chttpx_connection_t* connections;
    chttpx_timer_wheel_t timers;
} chttpx_runtime_t;

chttpx_route_index_t** _chttpx_runtime_routes(chttpx_serv_t* server)
{
    chttpx_runtime_t* runtime = server->runtime_state;
    return runtime ? &runtime->routes : NULL;
}

/* Disk reads stay on a worker. The event loop sends one bounded chunk
 * before scheduling another read, even when the recipient is slow. */
static int read_file_chunk(chttpx_output_t* output)
{
    size_t size = output->remaining > CHTTPX_FILE_CHUNK ? CHTTPX_FILE_CHUNK : (size_t)output->remaining;

    if (output->capacity < size)
    {
        char* buffer = realloc(output->data, size);
        if (!buffer)
            return cHTTPX_ERR_MEMORY;

        output->data = buffer;
        output->capacity = size;
    }

    if (fread(output->data, 1, size, output->file) != size)
        return cHTTPX_ERR_IO;

    output->size = size;
    output->remaining -= size;

    if (!output->remaining)
    {
        fclose(output->file);
        output->file = NULL;
    }

    return cHTTPX_OK;
}

/**
 * Return whether the runtime shutdown flag is set.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @return True when graceful shutdown has been requested.
 */
static bool runtime_is_stopping(chttpx_runtime_t* runtime)
{
    return __atomic_load_n(&runtime->stopping, __ATOMIC_ACQUIRE);
}

/**
 * Return whether a server socket handle is open.
 *
 * @param fd Socket descriptor.
 * @return True when the descriptor refers to an open socket.
 */
static bool socket_valid(chttpx_socket_t fd)
{
    return fd >= 0;
}

/**
 * Return a monotonic timestamp in milliseconds.
 */
static uint64_t monotonic_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000ULL + (uint64_t)now.tv_nsec / 1000000ULL;
}

/**
 * Lock the worker completion queue.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void completion_lock(chttpx_runtime_t* runtime)
{
    pthread_mutex_lock(&runtime->completion_mutex);
}

/**
 * Unlock the worker completion queue.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void completion_unlock(chttpx_runtime_t* runtime)
{
    pthread_mutex_unlock(&runtime->completion_mutex);
}

/**
 * Initialize runtime synchronization primitives.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @return Zero on success or a negative error code.
 */
static int sync_init(chttpx_runtime_t* runtime)
{
    return pthread_mutex_init(&runtime->completion_mutex, NULL) == 0 ? 0 : -1;
}

/**
 * Destroy runtime synchronization primitives.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void sync_destroy(chttpx_runtime_t* runtime)
{
    pthread_mutex_destroy(&runtime->completion_mutex);
}

/**
 * Enqueue a connection onto the completion list.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 */
static void completion_push(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    completion_lock(runtime);
    connection->completion_next = runtime->completions;
    runtime->completions = connection;
    completion_unlock(runtime);
    _chttpx_event_wake(runtime->event_loop);
}

/**
 * Detach and return the entire completion list.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @return Head of the detached worker completion list, or NULL when empty.
 */
static chttpx_connection_t* completion_take_all(chttpx_runtime_t* runtime)
{
    completion_lock(runtime);
    chttpx_connection_t* list = runtime->completions;
    runtime->completions = NULL;
    completion_unlock(runtime);
    return list;
}

static void run_http2_job(chttpx_connection_t* connection)
{
    chttpx_output_t* output = &connection->output;
    connection->write_offset = 0;
    connection->h2_write_wait = 0;
    connection->worker_result = _chttpx_http2_step(
        &connection->session, connection->server, connection->fd, connection->tls_session,
        connection->client_ip, output->data, &output->size);

    if (connection->worker_result != CHTTPX_IO_WANT_READ || !output->size ||
        runtime_is_stopping(connection->runtime))
        return;

    /* The socket is unwatched until completion_push hands it back to the loop.
     * Try once while the serialized frames are hot. Only the loop may wait or
     * retry, using the same buffer and offset even on a TLS WANT_READ. */
    int sent = _chttpx_io_send_nonblocking(connection->fd, connection->tls_session,
                                           output->data, output->size);
    if (sent > 0)
        connection->write_offset = (size_t)sent;
    else if (sent == CHTTPX_IO_WANT_WRITE)
        connection->h2_write_wait = CHTTPX_EVENT_WRITE;
    else if (sent == CHTTPX_IO_WANT_READ)
        connection->h2_write_wait = CHTTPX_EVENT_READ;
    else
    {
        if (sent == cHTTPX_ERR_TLS)
            _chttpx_tls_log_error(connection->server, "-", "TLS response write failed");
        connection->worker_result = cHTTPX_ERR_IO;
    }
}

/**
 * Worker pool entry point that runs one connection job.
 *
 * @param job Connection job executed on a worker thread.
 * @param context Runtime instance registered at pool creation.
 */
static void runtime_worker_execute(void* job, void* context)
{
    chttpx_connection_t* connection = job;
    chttpx_runtime_t* runtime = context;

    if (runtime_is_stopping(runtime))
        connection->worker_result = cHTTPX_ERR_STATE;
    else if (connection->http2)
        run_http2_job(connection);
    else if (connection->output.file)
        connection->worker_result = read_file_chunk(&connection->output);
    else
    {
        unsigned char* body = connection->body;
        FILE* stream = connection->body_stream;
        connection->body = NULL;
        connection->body_stream = NULL;

        connection->output.keep_alive = ++connection->requests_served < CHTTPX_KEEP_ALIVE_REQUESTS;
        connection->worker_result = _chttpx_serve_http1(
            connection->server, connection->fd, connection->tls_session,
            connection->headers, connection->header_end, body, connection->body_size,
            stream, connection->content_length, NULL, &connection->output,
            connection->client_ip, connection->upload_path);
    }

    completion_push(runtime, connection);
}

/**
 * Remove a connection from the active connection list.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 */
static void connection_unlink(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    if (connection->previous)
        connection->previous->next = connection->next;
    else
        runtime->connections = connection->next;

    if (connection->next)
        connection->next->previous = connection->previous;
}

/* Arm only while waiting for socket I/O. A TLS write may need to wait for
 * readability, so the protocol state determines the timeout. */
static void connection_arm_timeout(chttpx_connection_t* connection)
{
    const chttpx_serv_t* server = connection->server;
    uint16_t timeout = connection->state == CHTTPX_CONN_WRITING
                           ? server->write_timeout_sec
                           : server->read_timeout_sec;

    if (server->idle_timeout_sec && (!timeout || server->idle_timeout_sec < timeout))
        timeout = server->idle_timeout_sec;

    if (!timeout)
    {
        chttpx_timer_cancel(&connection->timer);
        return;
    }

    uint64_t deadline = connection->last_activity_ms + (uint64_t)timeout * 1000;
    chttpx_timer_arm(&connection->runtime->timers, &connection->timer, deadline, connection);
}

/* Both socket backends are level-triggered. Keep the current interest on
 * the loop thread and register only when I/O actually needs to wait. */
static int connection_watch(chttpx_connection_t* connection, uint32_t events)
{
    /* Progress can change the deadline without changing the interest mask. */
    if (events)
        connection_arm_timeout(connection);
    else
        chttpx_timer_cancel(&connection->timer);

    if (connection->interest == events)
        return 0;
    chttpx_event_loop_t* loop = connection->runtime->event_loop;
    int result = 0;
    if (!events)
        _chttpx_event_del(loop, connection->fd);
    else if (!connection->interest)
        result = _chttpx_event_add(loop, connection->fd, events, connection);
    else
        result = _chttpx_event_mod(loop, connection->fd, events, connection);
    if (!result)
        connection->interest = events;
    return result;
}

/**
 * Close socket/TLS state and free connection buffers.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 */
static void connection_close(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    if (!runtime || !connection)
        return;

    connection->state = CHTTPX_CONN_CLOSING;
    connection_watch(connection, 0);
    connection_unlink(runtime, connection);

    STDDEBUG("client disconnected fd=%d server=%s", connection->fd, connection->server && connection->server->name ? connection->server->name : "-");

    _chttpx_http2_destroy(connection->session);
    _chttpx_tls_session_close(connection->tls_session);
    connection->tls_session = NULL;

    if (socket_valid(connection->fd))
        chttpx_close(connection->fd);

    free(connection->headers);
    free(connection->body);

    if (connection->body_stream)
        fclose(connection->body_stream);
    if (connection->upload_path[0])
        remove(connection->upload_path);

    free(connection->output.data);
    free((void*)connection->output.body);
    if (connection->output.file)
        fclose(connection->output.file);

    _chttpx_metrics_connection_closed(connection->server);
    __atomic_fetch_sub(&connection->server->current_clients, 1, __ATOMIC_SEQ_CST);

    free(connection);
}

/**
 * Refresh idle timeout tracking for a connection.
 *
 * @param connection Active client connection managed by the runtime.
 */
static void connection_touch(chttpx_connection_t* connection)
{
    connection->last_activity_ms = monotonic_ms();
}

/**
 * Compare a length-prefixed string to a literal case-insensitively.
 *
 * @param value Value as a null-terminated C string.
 * @param value_size value size for the operation.
 * @param expected Expected as a null-terminated C string.
 * @return True when the values match.
 */
static bool span_equal_ci(const char* value, size_t value_size, const char* expected)
{
    size_t expected_size = strlen(expected);
    return value_size == expected_size && strncasecmp(value, expected, value_size) == 0;
}

/**
 * Parse a decimal size from a header value span.
 *
 * @param value Value as a null-terminated C string.
 * @param value_size value size for the operation.
 * @param output Output pointer receiving allocated request header text.
 * @return Zero on success or a negative error code.
 */
static int parse_size_value(const char* value, size_t value_size, size_t* output)
{
    if (!value || !value_size || !output || value_size >= 32)
        return 0;

    char buffer[32];
    memcpy(buffer, value, value_size);
    buffer[value_size] = '\0';

    if (buffer[0] == '-')
        return 0;

    errno = 0;
    char* end = NULL;
    unsigned long long parsed = strtoull(buffer, &end, 10);

    if (errno == ERANGE || !end || *end || parsed > SIZE_MAX)
        return 0;

    *output = (size_t)parsed;
    return 1;
}

/**
 * Initialize body storage mode from request headers.
 *
 * @param connection Active client connection managed by the runtime.
 * @return Zero on success or a negative error code.
 */
static int connection_prepare_body(chttpx_connection_t* connection)
{
    const char* start = connection->headers;
    const char* end = connection->headers + connection->header_end;
    const char* line = chttpx_memmem(start, connection->header_end, "\r\n", 2);
    if (!line)
        return cHTTPX_StatusBadRequest;
    line += 2;

    bool has_content_length = false;
    bool has_transfer_encoding = false;
    size_t content_length = 0;
    char content_type[512] = {0};
    bool has_content_type = false;

    while (line < end)
    {
        const char* line_end = chttpx_memmem(line, (size_t)(end - line), "\r\n", 2);
        if (!line_end)
            return cHTTPX_StatusBadRequest;
        if (line_end == line)
            break;

        const char* colon = memchr(line, ':', (size_t)(line_end - line));
        if (!colon)
            return cHTTPX_StatusBadRequest;

        const char* name_start = line;
        const char* name_end = colon;
        while (name_end > name_start && (name_end[-1] == ' ' || name_end[-1] == '\t'))
            name_end--;

        const char* value_start = colon + 1;
        while (value_start < line_end && (*value_start == ' ' || *value_start == '\t'))
            value_start++;
        const char* value_end = line_end;
        while (value_end > value_start && (value_end[-1] == ' ' || value_end[-1] == '\t'))
            value_end--;

        size_t name_size = (size_t)(name_end - name_start);
        size_t value_size = (size_t)(value_end - value_start);

        if (span_equal_ci(name_start, name_size, "Content-Length"))
        {
            size_t parsed = 0;
            if (!parse_size_value(value_start, value_size, &parsed))
                return cHTTPX_StatusBadRequest;
            if (has_content_length && parsed != content_length)
                return cHTTPX_StatusBadRequest;
            has_content_length = true;
            content_length = parsed;
        }
        else if (span_equal_ci(name_start, name_size, "Transfer-Encoding"))
        {
            if (has_transfer_encoding || !span_equal_ci(value_start, value_size, "chunked"))
                return cHTTPX_StatusBadRequest;
            has_transfer_encoding = true;
        }
        else if (span_equal_ci(name_start, name_size, "Content-Type"))
        {
            if (has_content_type)
                return cHTTPX_StatusBadRequest;
            has_content_type = true;
            size_t copy = value_size < sizeof(content_type) - 1 ? value_size : sizeof(content_type) - 1;
            memcpy(content_type, value_start, copy);
            content_type[copy] = '\0';
        }

        line = line_end + 2;
    }

    if (has_content_length && has_transfer_encoding)
        return cHTTPX_StatusBadRequest;

    connection->memory_body = _chttpx_memory_body(content_type);
    connection->body_limit = connection->memory_body ? connection->server->max_body_size : connection->server->max_upload_size;
    connection->chunked = has_transfer_encoding;
    connection->content_length = has_content_length ? content_length : 0;

    if (connection->content_length > connection->body_limit)
        return cHTTPX_StatusPayloadTooLarge;
    if (!connection->chunked && connection->content_length == 0)
        return 0;

    if (connection->chunked)
        connection->chunk_state = CHTTPX_CHUNK_SIZE;

    if (!connection->memory_body)
    {
        connection->body_stream = _chttpx_upload_stream(content_type, connection->upload_path, sizeof(connection->upload_path));
        if (!connection->body_stream)
            return cHTTPX_StatusInternalServerError;
    }
    else if (!connection->chunked)
    {
        if (connection->content_length == SIZE_MAX)
            return cHTTPX_StatusPayloadTooLarge;
        connection->body = malloc(connection->content_length + 1);
        if (!connection->body)
            return cHTTPX_StatusInternalServerError;
        connection->body_capacity = connection->content_length + 1;
    }

    connection->state = CHTTPX_CONN_READING_BODY;
    return 0;
}

/**
 * Store decoded body bytes respecting configured limits.
 *
 * @param connection Active client connection managed by the runtime.
 * @param data Payload bytes for the current chunk.
 * @param size Buffer size in bytes for the I/O operation.
 * @return Zero on success or a negative error code.
 */
static int connection_store_decoded(chttpx_connection_t* connection, const unsigned char* data, size_t size)
{
    if (size == 0)
        return 1;
    if (connection->chunk_decoded > connection->body_limit || size > connection->body_limit - connection->chunk_decoded)
        return 0;

    if (connection->memory_body)
    {
        if (connection->chunk_decoded + size == SIZE_MAX)
            return 0;
        size_t required = connection->chunk_decoded + size + 1;
        if (required > connection->body_capacity)
        {
            size_t capacity = connection->body_capacity ? connection->body_capacity : 4096;
            while (capacity < required)
            {
                if (capacity > SIZE_MAX / 2 || capacity * 2 - 1 > connection->body_limit)
                {
                    capacity = connection->body_limit == SIZE_MAX ? required : connection->body_limit + 1;
                    break;
                }
                capacity *= 2;
            }
            if (capacity < required)
                return 0;
            unsigned char* resized = realloc(connection->body, capacity);
            if (!resized)
                return 0;
            connection->body = resized;
            connection->body_capacity = capacity;
        }
        memcpy(connection->body + connection->chunk_decoded, data, size);
        connection->body[connection->chunk_decoded + size] = '\0';
    }
    else if (connection->body_stream)
    {
        if (fwrite(data, 1, size, connection->body_stream) != size)
            return 0;
    }

    connection->chunk_decoded += size;
    return 1;
}

/**
 * Advance chunked transfer decoding for one connection.
 *
 * @param connection Active client connection managed by the runtime.
 * @param data Payload bytes for the current chunk.
 * @param size Buffer size in bytes for the I/O operation.
 * @param consumed Bytes belonging to this request, excluding any following request.
 * @return Zero on success or a negative error code.
 */
static int connection_feed_chunked(chttpx_connection_t* connection, const unsigned char* data, size_t size, size_t* consumed)
{
    size_t offset = 0;
    while (offset < size && connection->chunk_state != CHTTPX_CHUNK_DONE)
    {
        switch (connection->chunk_state)
        {
        case CHTTPX_CHUNK_SIZE:
            if (data[offset] == '\r')
                connection->chunk_state = CHTTPX_CHUNK_SIZE_LF;
            else
            {
                if (connection->chunk_line_size + 1 >= sizeof(connection->chunk_line))
                    return cHTTPX_StatusBadRequest;
                connection->chunk_line[connection->chunk_line_size++] = (char)data[offset];
            }
            offset++;
            break;

        case CHTTPX_CHUNK_SIZE_LF:
        {
            if (data[offset++] != '\n')
                return cHTTPX_StatusBadRequest;
            connection->chunk_line[connection->chunk_line_size] = '\0';
            char* extension = strchr(connection->chunk_line, ';');
            if (extension)
                *extension = '\0';
            if (!connection->chunk_line[0])
                return cHTTPX_StatusBadRequest;
            errno = 0;
            char* end = NULL;
            unsigned long long parsed = strtoull(connection->chunk_line, &end, 16);
            if (errno == ERANGE || !end || *end || parsed > SIZE_MAX)
                return cHTTPX_StatusBadRequest;
            if ((size_t)parsed > connection->body_limit - connection->chunk_decoded)
                return cHTTPX_StatusPayloadTooLarge;
            connection->chunk_line_size = 0;
            connection->chunk_remaining = (size_t)parsed;
            connection->chunk_state = connection->chunk_remaining ? CHTTPX_CHUNK_DATA : CHTTPX_CHUNK_TRAILER;
            break;
        }

        case CHTTPX_CHUNK_DATA:
        {
            size_t available = size - offset;
            size_t take = connection->chunk_remaining < available ? connection->chunk_remaining : available;
            if (!connection_store_decoded(connection, data + offset, take))
                return cHTTPX_StatusInternalServerError;
            offset += take;
            connection->chunk_remaining -= take;
            if (connection->chunk_remaining == 0)
                connection->chunk_state = CHTTPX_CHUNK_DATA_CR;
            break;
        }

        case CHTTPX_CHUNK_DATA_CR:
            if (data[offset++] != '\r')
                return cHTTPX_StatusBadRequest;
            connection->chunk_state = CHTTPX_CHUNK_DATA_LF;
            break;

        case CHTTPX_CHUNK_DATA_LF:
            if (data[offset++] != '\n')
                return cHTTPX_StatusBadRequest;
            connection->chunk_state = CHTTPX_CHUNK_SIZE;
            break;

        case CHTTPX_CHUNK_TRAILER:
            if (data[offset] == '\r')
                connection->chunk_state = CHTTPX_CHUNK_TRAILER_LF;
            else
            {
                if (connection->chunk_line_size + 1 >= sizeof(connection->chunk_line))
                    return cHTTPX_StatusBadRequest;
                connection->chunk_line[connection->chunk_line_size++] = (char)data[offset];
            }
            offset++;
            break;

        case CHTTPX_CHUNK_TRAILER_LF:
            if (data[offset++] != '\n')
                return cHTTPX_StatusBadRequest;
            if (connection->chunk_line_size == 0)
                connection->chunk_state = CHTTPX_CHUNK_DONE;
            else
            {
                connection->chunk_line_size = 0;
                connection->chunk_state = CHTTPX_CHUNK_TRAILER;
            }
            break;

        case CHTTPX_CHUNK_DONE:
            break;
        }
    }

    *consumed = offset;
    if (connection->chunk_state == CHTTPX_CHUNK_DONE)
    {
        connection->content_length = connection->chunk_decoded;
        connection->body_size = connection->memory_body ? connection->chunk_decoded : 0;
    }
    return 0;
}

/**
 * Append body bytes for fixed-length or decoded bodies.
 *
 * @param connection Active client connection managed by the runtime.
 * @param data Payload bytes for the current chunk.
 * @param size Buffer size in bytes for the I/O operation.
 * @param consumed Bytes belonging to this request, excluding any following request.
 * @return Zero on success or a negative error code.
 */
static int connection_feed_body(chttpx_connection_t* connection, const unsigned char* data, size_t size, size_t* consumed)
{
    *consumed = 0;
    if (connection->chunked)
        return connection_feed_chunked(connection, data, size, consumed);

    if (connection->body_received >= connection->content_length)
        return 0;

    size_t remaining = connection->content_length - connection->body_received;
    size_t take = size < remaining ? size : remaining;

    if (connection->memory_body && take)
        memcpy(connection->body + connection->body_received, data, take);
    else if (connection->body_stream && take && fwrite(data, 1, take, connection->body_stream) != take)
        return cHTTPX_StatusInternalServerError;

    *consumed = take;
    connection->body_received += take;
    if (connection->memory_body && connection->body_received == connection->content_length)
    {
        connection->body[connection->body_received] = '\0';
        connection->body_size = connection->body_received;
    }
    return 0;
}

/**
 * Return whether the expected request body has been received.
 *
 * @param connection Active client connection managed by the runtime.
 * @return True when the buffered body size matches Content-Length.
 */
static bool connection_body_complete(chttpx_connection_t* connection)
{
    return connection->chunked ? connection->chunk_state == CHTTPX_CHUNK_DONE : connection->body_received >= connection->content_length;
}

/**
 * Queue a short error response for a connection.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 * @param status HTTP status code for the response.
 * @return Zero on success or a negative error code.
 */
static int connection_error_response(chttpx_runtime_t* runtime, chttpx_connection_t* connection, int status)
{
    const char* reason = cHTTPX_StatusReason((uint16_t)status);
    char buffer[256];
    int size = snprintf(buffer, sizeof(buffer), "HTTP/1.1 %d %s\r\nContent-Length: 0\r\nConnection: close\r\n\r\n", status, reason);
    if (size <= 0 || (size_t)size >= sizeof(buffer))
    {
        connection_close(runtime, connection);
        return 0;
    }

    connection->output.keep_alive = false;
    free(connection->output.data);
    connection->output.data = malloc((size_t)size);
    if (!connection->output.data)
    {
        connection_close(runtime, connection);
        return 0;
    }

    memcpy(connection->output.data, buffer, (size_t)size);
    connection->output.size = (size_t)size;
    connection->write_offset = 0;
    connection->state = CHTTPX_CONN_WRITING;
    connection_touch(connection);

    if (connection_watch(connection, CHTTPX_EVENT_WRITE) != 0)
    {
        connection_close(runtime, connection);
        return 0;
    }
    return 1;
}

/**
 * Hand a ready connection to the worker pool.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 * @return Zero on success or a negative error code.
 */
static int connection_submit(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    if (connection->http2 && !connection->output.data)
    {
        /* TLS can finish before the first application bytes arrive. */
        connection->output.data = malloc(BUFFER_SIZE);
        if (!connection->output.data)
        {
            connection_close(runtime, connection);
            return 0;
        }
    }
    if (!connection->http2 && connection->body_stream)
    {
        if (fflush(connection->body_stream) != 0 || fseek(connection->body_stream, 0, SEEK_SET) != 0)
            return connection_error_response(runtime, connection, cHTTPX_StatusInternalServerError);
    }

    connection_watch(connection, 0);
    connection->state = CHTTPX_CONN_PROCESSING;
    if (!_chttpx_worker_submit(runtime->worker_pool, connection))
    {
        connection_close(runtime, connection);
        return 0;
    }
    return 1;
}

/* At most one socket read can extend beyond the current request. The suffix
 * stays in the connection buffer while the worker uses the header prefix. */
static int append_input(chttpx_connection_t* connection, const unsigned char* data, size_t size)
{
    size_t limit = connection->server->max_header_size;
    if (!limit)
        limit = BUFFER_SIZE - 1;

    if (limit > SIZE_MAX - BUFFER_SIZE - 1)
        return cHTTPX_StatusRequestHeaderFieldsTooLarge;

    size_t maximum = limit + BUFFER_SIZE + 1;
    if (connection->header_size >= maximum || size >= maximum - connection->header_size)
        return cHTTPX_StatusRequestHeaderFieldsTooLarge;

    size_t required = connection->header_size + size + 1;
    if (required > connection->header_capacity)
    {
        size_t capacity = connection->header_capacity ? connection->header_capacity : CHTTPX_RETAINED_BUFFER;
        while (capacity < required)
            capacity = capacity > maximum / 2 ? maximum : capacity * 2;

        char* buffer = realloc(connection->headers, capacity);
        if (!buffer)
            return cHTTPX_StatusInternalServerError;

        connection->headers = buffer;
        connection->header_capacity = capacity;
    }

    memcpy(connection->headers + connection->header_size, data, size);
    connection->header_size += size;
    connection->headers[connection->header_size] = '\0';
    return 0;
}

static int connection_process_bytes(chttpx_runtime_t* runtime, chttpx_connection_t* connection,
                                    const unsigned char* data, size_t size)
{
    int status = 0;
    bool reading_headers = connection->state == CHTTPX_CONN_READING_HEADERS;
    if (reading_headers)
    {
        /* A zero-size call resumes a request already buffered by a previous read. */
        size_t previous = size ? connection->header_size : 0;
        if (size)
        {
            status = append_input(connection, data, size);
            if (status)
                goto error;
        }

        size_t limit = connection->server->max_header_size;
        if (!limit)
            limit = BUFFER_SIZE - 1;

        size_t start = previous > 3 ? previous - 3 : 0;
        char* delimiter = chttpx_memmem(connection->headers + start, connection->header_size - start, "\r\n\r\n", 4);
        if (!delimiter && connection->header_size <= limit)
            return 1;

        if (!delimiter || (size_t)(delimiter - connection->headers) + 4 > limit)
        {
            status = cHTTPX_StatusRequestHeaderFieldsTooLarge;
            goto error;
        }

        connection->header_end = (size_t)(delimiter - connection->headers) + 4;
        status = connection_prepare_body(connection);
        if (status)
            goto error;

        data = (const unsigned char*)connection->headers + connection->header_end;
        size = connection->header_size - connection->header_end;
    }

    size_t consumed = 0;
    status = connection_feed_body(connection, data, size, &consumed);
    if (status)
        goto error;

    if (!connection_body_complete(connection))
    {
        connection->header_size = connection->header_end;
        return 1;
    }

    if (reading_headers)
        connection->next_request = connection->header_end + consumed;
    else
    {
        connection->next_request = connection->header_end;
        if (size > consumed)
        {
            status = append_input(connection, data + consumed, size - consumed);
            if (status)
                goto error;
        }
    }

    return connection_submit(runtime, connection);

error:
    _chttpx_metrics_parser_failure(connection->server);
    return connection_error_response(runtime, connection, status);
}

/**
 * Detect HTTP/2 prior knowledge or fall back to HTTP/1.1 without consuming bytes.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 * @return Non-zero while the connection remains active.
 */
static int connection_detect_protocol(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    static const unsigned char h2_preface[] = "PRI * HTTP/2.0\r\n\r\nSM\r\n\r\n";
    unsigned char probe[sizeof(h2_preface) - 1];

    int result = recv(connection->fd, (char*)probe, sizeof(probe), MSG_PEEK);
    if (result > 0)
    {
        size_t received = (size_t)result;
        size_t compare_size = received < sizeof(probe) ? received : sizeof(probe);

        if (memcmp(probe, h2_preface, compare_size) == 0)
        {
            if (received < sizeof(probe))
                return 1;
            connection->http2 = true;
            connection->state = CHTTPX_CONN_HTTP2_READY;
        }
        else
        {
            connection->http2 = false;
            connection->state = CHTTPX_CONN_READING_HEADERS;
        }

        connection_touch(connection);
        return 1;
    }

    if (result == 0)
    {
        connection_close(runtime, connection);
        return 0;
    }

    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return 1;

    connection_close(runtime, connection);
    return 0;
}

/**
 * Advance non-blocking server TLS handshake for a connection.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 * @return Zero on success or a negative error code.
 */
static int connection_tls_step(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    int result = _chttpx_tls_accept_step(connection->tls_session);
    if (result == cHTTPX_OK)
    {
        connection->http2 = _chttpx_tls_is_http2(connection->tls_session) != 0;
        connection->state = connection->http2 ? CHTTPX_CONN_HTTP2_READY : CHTTPX_CONN_READING_HEADERS;
        connection_touch(connection);
        if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
        {
            connection_close(runtime, connection);
            return 0;
        }
        return 1;
    }
    if (result == CHTTPX_IO_WANT_READ)
    {
        if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
        {
            connection_close(runtime, connection);
            return 0;
        }
        return 1;
    }
    if (result == CHTTPX_IO_WANT_WRITE)
    {
        if (connection_watch(connection, CHTTPX_EVENT_WRITE) != 0)
        {
            connection_close(runtime, connection);
            return 0;
        }
        return 1;
    }
    _chttpx_metrics_connection_rejected(connection->server);
    _chttpx_tls_log_error(connection->server, "-", "TLS handshake failed");
    connection_close(runtime, connection);
    return 0;
}

/**
 * Read available bytes when a socket is readable.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 * @param connection Active client connection managed by the runtime.
 * @return Zero on success or a negative error code.
 */
static int connection_read_ready(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    unsigned char buffer[BUFFER_SIZE];
    for (;;)
    {
        int result = _chttpx_io_recv_nonblocking(connection->fd, connection->tls_session, buffer, sizeof(buffer));
        if (result > 0)
        {
            connection_touch(connection);
            if (!connection_process_bytes(runtime, connection, buffer, (size_t)result))
                return 0;
            if (connection->state == CHTTPX_CONN_PROCESSING || connection->state == CHTTPX_CONN_WRITING)
                return 1;
            continue;
        }
        if (result == 0)
        {
            connection_close(runtime, connection);
            return 0;
        }
        if (result == CHTTPX_IO_WANT_READ)
        {
            if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
            {
                connection_close(runtime, connection);
                return 0;
            }
            return 1;
        }
        if (result == CHTTPX_IO_WANT_WRITE)
        {
            if (connection_watch(connection, CHTTPX_EVENT_WRITE) != 0)
            {
                connection_close(runtime, connection);
                return 0;
            }
            return 1;
        }
        if (result == cHTTPX_ERR_TLS)
            _chttpx_tls_log_error(connection->server, "-", "TLS request read failed");
        connection_close(runtime, connection);
        return 0;
    }
}

/* Read here, including bytes buffered by OpenSSL. A worker only gets a job
 * when there are bytes to decode or frames left to serialize. */
static int connection_h2_read(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    connection->state = CHTTPX_CONN_HTTP2_READY;
    if (!connection->output.data)
        connection->output.data = malloc(BUFFER_SIZE);
    if (connection->output.data)
    {
        int n = _chttpx_io_recv_nonblocking(connection->fd, connection->tls_session, connection->output.data, BUFFER_SIZE);
        if (n > 0)
        {
            connection->output.size = (size_t)n;
            return connection_submit(runtime, connection);
        }
        if (n == CHTTPX_IO_WANT_READ || n == CHTTPX_IO_WANT_WRITE)
        {
            uint32_t events = n == CHTTPX_IO_WANT_WRITE ? CHTTPX_EVENT_WRITE : CHTTPX_EVENT_READ;
            if (connection_watch(connection, events) == 0)
                return 1;
        }
    }
    connection_close(runtime, connection);
    return 0;
}

/* A worker has finished with the current request. Only the buffered suffix,
 * reusable small buffers and transport state survive into the next request. */
static int connection_reuse(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    size_t pending = connection->header_size - connection->next_request;
    if (pending)
        memmove(connection->headers, connection->headers + connection->next_request, pending);

    if (!pending && connection->header_capacity > CHTTPX_RETAINED_BUFFER)
    {
        free(connection->headers);
        connection->headers = NULL;
        connection->header_capacity = 0;
    }

    connection->header_size = pending;
    connection->header_end = 0;
    connection->next_request = 0;

    connection->body_size = 0;
    connection->body_capacity = 0;
    connection->body_received = 0;
    connection->content_length = 0;

    connection->chunk_line_size = 0;
    connection->chunk_decoded = 0;
    connection->chunk_remaining = 0;
    connection->chunk_state = CHTTPX_CHUNK_SIZE;

    if (connection->upload_path[0])
    {
        remove(connection->upload_path);
        connection->upload_path[0] = '\0';
    }

    chttpx_output_t* output = &connection->output;
    free((void*)output->body);
    output->body = NULL;
    output->body_size = 0;
    output->size = 0;
    output->keep_alive = false;

    if (output->capacity > CHTTPX_RETAINED_BUFFER)
    {
        free(output->data);
        output->data = NULL;
        output->capacity = 0;
    }

    connection->state = CHTTPX_CONN_READING_HEADERS;
    connection_touch(connection);

    if (pending)
    {
        if (!connection_process_bytes(runtime, connection, NULL, 0))
            return 0;

        if (connection->state == CHTTPX_CONN_PROCESSING || connection->state == CHTTPX_CONN_WRITING)
            return 1;
    }

    /* OpenSSL can have decrypted bytes even without another socket event. */
    if (connection->tls_session)
        return connection_read_ready(runtime, connection);

    if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
    {
        connection_close(runtime, connection);
        return 0;
    }

    return 1;
}

/* A single cursor covers both segments, including partial header writes.
 * TLS writes must retry the exact same buffer after WANT_READ / WANT_WRITE. */
static int send_pending(chttpx_connection_t* connection)
{
    chttpx_output_t* output = &connection->output;
    size_t offset = connection->write_offset;
    if (offset >= output->size)
    {
        offset -= output->size;
        return _chttpx_io_send_nonblocking(connection->fd, connection->tls_session,
                                           output->body + offset, output->body_size - offset);
    }

    char* header = output->data + offset;
    size_t length = output->size - offset;
    if (!output->body_size || connection->tls_session || length >= INT_MAX)
        return _chttpx_io_send_nonblocking(connection->fd, connection->tls_session, header, length);

    size_t available = INT_MAX - length;
    struct iovec vectors[] = {
        {.iov_base = header, .iov_len = length},
        {.iov_base = (void*)output->body, .iov_len = output->body_size < available ? output->body_size : available},
    };
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};

    int flags = 0;
#ifdef MSG_NOSIGNAL
    flags = MSG_NOSIGNAL;
#elif defined(SO_NOSIGPIPE)
    int enabled = 1;
    setsockopt(connection->fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif

    ssize_t sent = sendmsg(connection->fd, &message, flags);
    if (sent >= 0)
        return (int)sent;

    if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
        return CHTTPX_IO_WANT_WRITE;

    return cHTTPX_ERR_IO;
}

static int connection_write_ready(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    while (connection->write_offset < connection->output.size + connection->output.body_size)
    {
        int result = send_pending(connection);
        if (result > 0)
        {
            connection->write_offset += (size_t)result;
            connection_touch(connection);
            continue;
        }
        if (result == CHTTPX_IO_WANT_WRITE)
        {
            if (connection_watch(connection, CHTTPX_EVENT_WRITE) != 0)
            {
                connection_close(runtime, connection);
                return 0;
            }
            return 1;
        }
        if (result == CHTTPX_IO_WANT_READ)
        {
            if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
            {
                connection_close(runtime, connection);
                return 0;
            }
            return 1;
        }
        if (result == cHTTPX_ERR_TLS)
            _chttpx_tls_log_error(connection->server, "-", "TLS response write failed");
        connection_close(runtime, connection);
        return 0;
    }
    if (connection->http2)
    {
        connection->output.size = connection->write_offset = 0;
        if (connection->worker_result == CHTTPX_H2_RESCHEDULE)
            return connection_submit(runtime, connection);
        if (connection->worker_result == CHTTPX_IO_WANT_READ)
        {
            /* OpenSSL may already hold decrypted bytes. Plain sockets can
             * wait for the next readable event without a speculative recv. */
            if (connection->tls_session)
                return connection_h2_read(runtime, connection);
            connection->state = CHTTPX_CONN_HTTP2_READY;
            if (connection_watch(connection, CHTTPX_EVENT_READ) == 0)
                return 1;
        }
    }
    else if (connection->output.file)
        return connection_submit(runtime, connection);
    else if (connection->output.keep_alive && !runtime_is_stopping(runtime))
        return connection_reuse(runtime, connection);

    connection_close(runtime, connection);
    return 0;
}

/* The HTTP/2 worker may have sent none, some or all of the current batch.
 * Keep its cursor and its socket interest separate from the session result. */
static void complete_http2_job(chttpx_runtime_t* runtime, chttpx_connection_t* connection)
{
    int result = connection->worker_result;
    bool ready = result == cHTTPX_OK || result == CHTTPX_H2_RESCHEDULE || result == CHTTPX_IO_WANT_READ;
    if (!ready || runtime_is_stopping(runtime))
    {
        connection_close(runtime, connection);
        return;
    }

    connection->state = CHTTPX_CONN_WRITING;
    connection_touch(connection);

    if (!connection->h2_write_wait)
        connection_write_ready(runtime, connection);
    else if (connection_watch(connection, connection->h2_write_wait) != 0)
        connection_close(runtime, connection);
}

/**
 * Apply worker results and close finished connections.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void drain_completions(chttpx_runtime_t* runtime)
{
    chttpx_connection_t* connection = completion_take_all(runtime);
    while (connection)
    {
        chttpx_connection_t* next = connection->completion_next;
        connection->completion_next = NULL;

        if (connection->http2)
            complete_http2_job(runtime, connection);
        else if (connection->worker_result != cHTTPX_OK || !connection->output.data ||
                 connection->output.size == SIZE_MAX || runtime_is_stopping(runtime))
            connection_close(runtime, connection);
        else
        {
            connection->state = CHTTPX_CONN_WRITING;
            connection->write_offset = 0;
            connection_touch(connection);
            connection_write_ready(runtime, connection);
        }

        connection = next;
    }
}

/**
 * Accept new clients until the server limit is reached.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void accept_connections(chttpx_runtime_t* runtime)
{
    chttpx_serv_t* server = runtime->server;
    for (;;)
    {
        chttpx_socket_t fd = accept(server->server_fd, NULL, NULL);
        if (!socket_valid(fd))
        {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)
                return;
            return;
        }

        _chttpx_metrics_connection_accepted(server);

        if (runtime_is_stopping(runtime) || __atomic_load_n(&server->current_clients, __ATOMIC_SEQ_CST) >= server->max_clients)
        {
            _chttpx_metrics_connection_rejected(server);
            chttpx_close(fd);
            continue;
        }

        if (_chttpx_socket_set_nonblocking(fd) != 0)
        {
            _chttpx_metrics_connection_rejected(server);
            chttpx_close(fd);
            continue;
        }

        chttpx_connection_t* connection = calloc(1, sizeof(*connection));
        if (!connection)
        {
            STDERROR("memory allocation failed: client connection");
            _chttpx_metrics_connection_rejected(server);
            chttpx_close(fd);
            continue;
        }

        connection->runtime = runtime;
        connection->server = server;
        connection->fd = fd;
        connection->state = CHTTPX_CONN_TLS;
        connection_touch(connection);
        connection->next = runtime->connections;
        if (connection->next)
            connection->next->previous = connection;
        runtime->connections = connection;
        __atomic_fetch_add(&server->current_clients, 1, __ATOMIC_SEQ_CST);
        _chttpx_metrics_connection_opened(server);
        snprintf(connection->client_ip, sizeof(connection->client_ip), "%s", cHTTPX_ClientInetIP(fd));
        STDINFO("client connected fd=%d ip=%s server=%s", fd, connection->client_ip, server->name ? server->name : "-");

        int tls_result = _chttpx_tls_accept_begin(server, fd, &connection->tls_session);
        if (tls_result != cHTTPX_OK)
        {
            _chttpx_metrics_connection_rejected(server);
            connection_close(runtime, connection);
            continue;
        }

        if (!server->tls.enabled)
        {
            connection->state = CHTTPX_CONN_PROTOCOL;
            if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
                connection_close(runtime, connection);
            continue;
        }

        uint32_t interest = CHTTPX_EVENT_READ;
        int step = _chttpx_tls_accept_step(connection->tls_session);
        if (step == cHTTPX_OK)
        {
            connection->http2 = _chttpx_tls_is_http2(connection->tls_session) != 0;
            connection->state = connection->http2 ? CHTTPX_CONN_HTTP2_READY : CHTTPX_CONN_READING_HEADERS;
            if (connection->http2)
            {
                connection_submit(runtime, connection);
                continue;
            }
            if (connection_watch(connection, CHTTPX_EVENT_READ) != 0)
                connection_close(runtime, connection);
            continue;
        }
        if (step == CHTTPX_IO_WANT_READ)
            interest = CHTTPX_EVENT_READ;
        else if (step == CHTTPX_IO_WANT_WRITE)
            interest = CHTTPX_EVENT_WRITE;
        else
        {
            _chttpx_metrics_connection_rejected(server);
            _chttpx_tls_log_error(server, "-", "TLS handshake failed");
            connection_close(runtime, connection);
            continue;
        }

        if (connection_watch(connection, interest) != 0)
        {
            connection_close(runtime, connection);
            continue;
        }
    }
}

static void connection_expire(void* owner)
{
    chttpx_connection_t* connection = owner;
    _chttpx_metrics_timeout_failure(connection->server);
    connection_close(connection->runtime, connection);
}

/**
 * Stop accepting and close active connections during shutdown.
 *
 * @param runtime Runtime coordinating accepts, I/O, and worker dispatch.
 */
static void begin_shutdown(chttpx_runtime_t* runtime)
{
    if (runtime->shutdown_started)
        return;
    runtime->shutdown_started = true;
    if (runtime->listener_registered)
    {
        _chttpx_event_del(runtime->event_loop, runtime->server->server_fd);
        runtime->listener_registered = false;
    }

    chttpx_connection_t* connection = runtime->connections;
    while (connection)
    {
        chttpx_connection_t* next = connection->next;
        if (connection->state != CHTTPX_CONN_PROCESSING)
            connection_close(runtime, connection);
        connection = next;
    }
}

/**
 * Create event loop and worker pool for a server.
 *
 * @param server Server instance.
 * @return Zero on success or a negative error code.
 */
int _chttpx_runtime_init(chttpx_serv_t* server)
{
    if (!server || !socket_valid(server->server_fd) || server->max_clients == 0)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    chttpx_runtime_t* runtime = calloc(1, sizeof(*runtime));
    if (!runtime)
    {
        STDERROR("memory allocation failed: runtime");
        return cHTTPX_ERR_MEMORY;
    }
    runtime->server = server;
    runtime->timers.cursor_ms = monotonic_ms();

    if (sync_init(runtime) != 0)
    {
        STDERROR("runtime sync init failed server=%s", server->name ? server->name : "-");
        free(runtime);
        return cHTTPX_ERR_IO;
    }

    runtime->event_loop = _chttpx_event_create();
    if (!runtime->event_loop || _chttpx_socket_set_nonblocking(server->server_fd) != 0 || _chttpx_event_add(runtime->event_loop, server->server_fd, CHTTPX_EVENT_READ, runtime) != 0)
        goto error;
    runtime->listener_registered = true;

    if (_chttpx_worker_pool_create(&runtime->worker_pool, server->max_clients, runtime_worker_execute, runtime) != 0)
        goto error;

    server->runtime_state = runtime;
    _chttpx_log_start();
    STDINFO("runtime ready server=%s max_clients=%u", server->name ? server->name : "-", (unsigned)server->max_clients);
    return cHTTPX_OK;

error:
    STDERROR("runtime init failed server=%s", server->name ? server->name : "-");
    _chttpx_worker_pool_destroy(runtime->worker_pool);

    if (runtime->event_loop)
        _chttpx_event_destroy(runtime->event_loop);

    sync_destroy(runtime);
    free(runtime);
    return cHTTPX_ERR_IO;
}

/**
 * Run the accept/read/write event loop until stop is requested.
 *
 * @param server Server instance.
 */
void _chttpx_runtime_listen(chttpx_serv_t* server)
{
    chttpx_runtime_t* runtime = server ? server->runtime_state : NULL;
    if (!runtime)
        return;

    chttpx_event_t events[CHTTPX_RUNTIME_EVENTS];
    while (true)
    {
        if (runtime_is_stopping(runtime) || __atomic_load_n(&server->shutdown_requested, __ATOMIC_ACQUIRE))
            begin_shutdown(runtime);

        drain_completions(runtime);

        if (runtime->shutdown_started && __atomic_load_n(&server->current_clients, __ATOMIC_SEQ_CST) == 0)
            break;

        int count = _chttpx_event_wait(runtime->event_loop, events, CHTTPX_RUNTIME_EVENTS, 100);
        if (count < 0)
            continue;

        for (int i = 0; i < count; i++)
        {
            if (events[i].events & CHTTPX_EVENT_WAKE)
            {
                drain_completions(runtime);
                continue;
            }

            if (events[i].data == runtime)
            {
                if (!runtime_is_stopping(runtime))
                    accept_connections(runtime);
                continue;
            }

            chttpx_connection_t* connection = events[i].data;
            if (!connection || connection->state == CHTTPX_CONN_PROCESSING)
                continue;

            int alive = 1;
            if (connection->state == CHTTPX_CONN_TLS)
            {
                alive = connection_tls_step(runtime, connection);
                if (alive && connection->state == CHTTPX_CONN_HTTP2_READY)
                    alive = connection_submit(runtime, connection);
            }
            else if (connection->state == CHTTPX_CONN_PROTOCOL)
            {
                alive = connection_detect_protocol(runtime, connection);
                if (alive && connection->state == CHTTPX_CONN_HTTP2_READY)
                    alive = connection_h2_read(runtime, connection);
                else if (alive && connection->state == CHTTPX_CONN_READING_HEADERS)
                    alive = connection_read_ready(runtime, connection);
            }
            else if (connection->state == CHTTPX_CONN_HTTP2_READY)
                alive = connection_h2_read(runtime, connection);
            else if (connection->state == CHTTPX_CONN_READING_HEADERS || connection->state == CHTTPX_CONN_READING_BODY)
                alive = connection_read_ready(runtime, connection);
            else if (connection->state == CHTTPX_CONN_WRITING)
                alive = connection_write_ready(runtime, connection);

            if (alive && (events[i].events & CHTTPX_EVENT_ERROR))
            {
                /* A peer can half-close after sending a pipelined request.
                 * Drain the readable side before interpreting EOF as a close. */
                if (connection->state == CHTTPX_CONN_READING_HEADERS || connection->state == CHTTPX_CONN_READING_BODY)
                    connection_read_ready(runtime, connection);
                else if (connection->state != CHTTPX_CONN_PROCESSING && connection->state != CHTTPX_CONN_WRITING)
                    connection_close(runtime, connection);
            }
        }

        if (!runtime->shutdown_started)
            chttpx_timer_advance(&runtime->timers, monotonic_ms(), connection_expire);
    }

    drain_completions(runtime);
}

/**
 * Copy worker pool statistics for a server.
 *
 * @param server Server instance.
 * @param stats Output buffer receiving worker statistics.
 * @return Zero on success or a negative error code.
 */
int _chttpx_runtime_worker_stats(chttpx_serv_t* server, chttpx_worker_stats_t* stats)
{
    if (!server || !stats)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    chttpx_runtime_t* runtime = server->runtime_state;
    if (!runtime || !runtime->worker_pool)
        return cHTTPX_ERR_UNAVAILABLE;

    _chttpx_worker_stats(runtime->worker_pool, stats);
    return cHTTPX_OK;
}

/**
 * Request graceful runtime shutdown.
 *
 * @param server Server instance.
 */
void _chttpx_runtime_request_stop(chttpx_serv_t* server)
{
    chttpx_runtime_t* runtime = server ? server->runtime_state : NULL;
    if (!runtime)
        return;

    __atomic_store_n(&runtime->stopping, true, __ATOMIC_RELEASE);
    _chttpx_event_wake(runtime->event_loop);
}

/**
 * Tear down runtime resources after listen returns.
 *
 * @param server Server instance.
 */
void _chttpx_runtime_cleanup(chttpx_serv_t* server)
{
    chttpx_runtime_t* runtime = server ? server->runtime_state : NULL;
    if (!runtime)
        return;

    __atomic_store_n(&runtime->stopping, true, __ATOMIC_RELEASE);
    begin_shutdown(runtime);

    _chttpx_worker_pool_destroy(runtime->worker_pool);
    runtime->worker_pool = NULL;

    drain_completions(runtime);

    while (runtime->connections)
        connection_close(runtime, runtime->connections);

    _chttpx_event_destroy(runtime->event_loop);
    sync_destroy(runtime);
    free(runtime->routes);
    free(runtime);
    server->runtime_state = NULL;
    _chttpx_log_stop();
}
