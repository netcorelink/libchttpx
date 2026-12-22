#include "cHTTPX_http2.h"
#include "cHTTPX_internal.h"
#include "cHTTPX_media.h"
#include <poll.h>
#include "cHTTPX_inet.h"

#include "cHTTPX_crosspltm.h"
#include "cHTTPX_headers.h"
#include "cHTTPX_http.h"
#include "cHTTPX_response.h"
#include "cHTTPX_tls.h"
#include "cHTTPX_websocket.h"

#include <nghttp2/nghttp2.h>

#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <time.h>
#include <strings.h>

#define CHTTPX_H2_PROTOCOL "HTTP/2"
#define CHTTPX_H2_CALL_TIMEOUT_SEC 30
#define CHTTPX_H2_MAX_AUTHORITY 512

typedef struct chttpx_h2_sse_chunk
{
    size_t size;
    size_t offset;
    bool completed;
    struct chttpx_h2_sse_chunk* next;
    unsigned char data[];
} chttpx_h2_sse_chunk_t;

/**
 * Per-stream HTTP/2 request/response state on the server.
 */
struct chttpx_h2_server;
typedef struct chttpx_h2_ws_send chttpx_h2_ws_send_t;

typedef struct chttpx_h2_stream
{
    int32_t id;
    char method[16];
    char protocol[32];
    char path[CHTTPX_MAX_PATH];
    char authority[CHTTPX_H2_MAX_AUTHORITY];
    /* Offsets remain valid when the byte buffer grows. */
    struct {
        size_t name;
        size_t value;
    } headers[MAX_HEADERS];
    size_t headers_count;
    size_t header_bytes;
    size_t header_capacity;
    char* header_heap;
    char header_inline[1024];
    unsigned char* body;
    size_t body_size;
    size_t body_capacity;
    size_t body_limit;
    FILE* upload;
    char upload_path[64];
    bool has_content_type;
    bool responded;
    bool request_ready;
    bool ready_queued;
    bool handler_active;
    bool closed;
    bool sse_open;
    bool sse_closing;
    bool sse_connected;
    int error_status;
    char* response;
    FILE* response_file;
    uint64_t response_size;
    uint64_t response_body_sent;
    chttpx_h2_server_t* connection;
    chttpx_wsocket_t* websocket;
    chttpx_request_t* websocket_request;
    struct chttpx_h2_stream* ready_next;
    struct chttpx_h2_stream* active_next;
    struct chttpx_h2_stream** active_link;
    chttpx_h2_sse_chunk_t* sse_chunks;
    chttpx_h2_sse_chunk_t* sse_chunks_tail;
} chttpx_h2_stream_t;

/**
 * Server-side HTTP/2 session bound to one connection.
 */
struct chttpx_h2_server
{
    chttpx_serv_t* server;
    chttpx_socket_t fd;
    void* tls_session;
    nghttp2_session* session;
    char client_ip[sizeof(((chttpx_request_t*)0)->client_ip)];
    chttpx_h2_ws_send_t* ws_outgoing;
    chttpx_h2_stream_t* active;
    bool nonblocking;
    bool streaming;
    char* output;
    size_t output_size;
    bool blocked;
    chttpx_h2_stream_t* ready_head;
    chttpx_h2_stream_t* ready_tail;
};

struct chttpx_h2_ws_send
{
    chttpx_h2_server_t* connection;
    int32_t stream_id;
    size_t size;
    size_t offset;
    bool end_stream;
    bool completed;
    chttpx_h2_ws_send_t* next;
    unsigned char data[];
};

/**
 * Client-side HTTP/2 session state for outbound calls.
 */
struct chttpx_h2_client
{
    chttpx_socket_t fd;
    void* tls_session;
    void* tls_context;
    time_t idle_since;
    uint32_t stream_error;
    nghttp2_session* session;
    int32_t stream_id;
    bool done;
    int status;
    char content_type[512];
    chttpx_response_t* response;
    unsigned char* body;
    size_t body_size;
    size_t body_capacity;
};

/**
 * Streaming request body cursor for nghttp2 data provider.
 */
typedef struct
{
    const unsigned char* body;
    FILE* upload;
    size_t size;
    size_t offset;
} chttpx_h2_client_body_t;

/**
 * Parsed remote authority and path for HTTP/2 calls.
 */
typedef struct
{
    bool tls;
    char host[CHTTPX_H2_MAX_AUTHORITY];
    char port[16];
    char base_path[CHTTPX_MAX_PATH];
} chttpx_h2_url_t;

/**
 * Build one nghttp2 name/value pair from C strings.
 *
 * @param name Header name bytes as a null-terminated C string.
 * @param value Header value bytes as a null-terminated C string.
 * @return nghttp2 name/value pair referencing the given strings.
 */
static nghttp2_nv h2_nv(const char* name, const char* value)
{
    return (nghttp2_nv){
        .name = (uint8_t*)name,
        .value = (uint8_t*)value,
        .namelen = strlen(name),
        .valuelen = strlen(value),
        .flags = NGHTTP2_NV_FLAG_NONE,
    };
}

/**
 * Return whether a header must not be forwarded on HTTP/2.
 *
 * @param name Header field name to test.
 * @return True when the header must not be forwarded on HTTP/2.
 */
static bool h2_forbidden_header(const char* name)
{
    return strcasecmp(name, "connection") == 0 ||
           strcasecmp(name, "keep-alive") == 0 ||
           strcasecmp(name, "proxy-connection") == 0 ||
           strcasecmp(name, "transfer-encoding") == 0 ||
           strcasecmp(name, "upgrade") == 0;
}

/**
 * Fetch stream user data from an nghttp2 session.
 *
 * @param session nghttp2 session owning the stream.
 * @param stream_id HTTP/2 stream id to look up.
 * @return Stream user data for the id, or NULL when unset.
 */
static chttpx_h2_stream_t* h2_stream(nghttp2_session* session, int32_t stream_id)
{
    return (chttpx_h2_stream_t*)nghttp2_session_get_stream_user_data(session, stream_id);
}

static void h2_release_body(chttpx_h2_stream_t* stream)
{
    free(stream->body);
    stream->body = NULL;
    if (stream->upload)
    {
        fclose(stream->upload);
        stream->upload = NULL;
    }
    if (*stream->upload_path)
    {
        remove(stream->upload_path);
        *stream->upload_path = '\0';
    }
}

/**
 * Release stream buffers and the stream object.
 *
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 */
static void h2_stream_free(chttpx_h2_stream_t* stream)
{
    if (!stream)
        return;
    if (stream->active_link)
    {
        *stream->active_link = stream->active_next;
        if (stream->active_next)
            stream->active_next->active_link = stream->active_link;
    }
    free(stream->header_heap);
    h2_release_body(stream);
    free(stream->response);
    if (stream->response_file)
        fclose(stream->response_file);
    if (stream->websocket)
        _chttpx_websocket_destroy(stream->websocket);
    _chttpx_free_request(stream->websocket_request, true);
    chttpx_h2_sse_chunk_t* chunk = stream->sse_chunks;
    while (chunk)
    {
        chttpx_h2_sse_chunk_t* next = chunk->next;
        free(chunk);
        chunk = next;
    }
    free(stream);
}

static void h2_ready_push(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream)
{
    if (!connection || !stream || stream->ready_queued)
        return;
    stream->ready_queued = true;
    stream->ready_next = NULL;
    if (connection->ready_tail)
        connection->ready_tail->ready_next = stream;
    else
        connection->ready_head = stream;
    connection->ready_tail = stream;
}

static void h2_ready_remove(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream)
{
    if (!connection || !stream || !stream->ready_queued)
        return;

    chttpx_h2_stream_t* previous = NULL;
    chttpx_h2_stream_t* current = connection->ready_head;
    while (current)
    {
        if (current == stream)
        {
            if (previous)
                previous->ready_next = current->ready_next;
            else
                connection->ready_head = current->ready_next;
            if (connection->ready_tail == current)
                connection->ready_tail = previous;
            current->ready_next = NULL;
            current->ready_queued = false;
            return;
        }
        previous = current;
        current = current->ready_next;
    }
}

/**
 * Decode one HPACK header into stream request state.
 *
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 * @param name Header field name bytes.
 * @param namelen Header name length in bytes.
 * @param value Header field value bytes.
 * @param valuelen Header value length in bytes.
 * @return Zero on success or a negative error code.
 */
static int h2_stream_add_header(chttpx_h2_stream_t* stream, const uint8_t* name, size_t namelen, const uint8_t* value, size_t valuelen)
{
    if (!stream || !name || !value)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    if (namelen == 7 && memcmp(name, ":method", 7) == 0)
    {
        if (valuelen >= sizeof(stream->method))
        {
            stream->error_status = cHTTPX_StatusBadRequest;
            return 0;
        }
        memcpy(stream->method, value, valuelen);
        stream->method[valuelen] = '\0';
        return 0;
    }

    if (namelen == 5 && memcmp(name, ":path", 5) == 0)
    {
        if (valuelen >= sizeof(stream->path))
        {
            stream->error_status = cHTTPX_StatusURITooLong;
            return 0;
        }
        memcpy(stream->path, value, valuelen);
        stream->path[valuelen] = '\0';
        return 0;
    }

    if (namelen == 10 && memcmp(name, ":authority", 10) == 0)
    {
        if (valuelen >= sizeof(stream->authority))
        {
            stream->error_status = cHTTPX_StatusRequestHeaderFieldsTooLarge;
            return 0;
        }
        memcpy(stream->authority, value, valuelen);
        stream->authority[valuelen] = '\0';
        return 0;
    }

    if (namelen == 9 && memcmp(name, ":protocol", 9) == 0)
    {
        if (valuelen >= sizeof(stream->protocol))
        {
            stream->error_status = cHTTPX_StatusBadRequest;
            return 0;
        }
        memcpy(stream->protocol, value, valuelen);
        stream->protocol[valuelen] = '\0';
        return 0;
    }

    if (namelen > 0 && name[0] == ':')
        return 0;

    if (stream->headers_count >= MAX_HEADERS || namelen >= MAX_HEADER_NAME || valuelen >= MAX_HEADER_VALUE)
    {
        stream->error_status = cHTTPX_StatusRequestHeaderFieldsTooLarge;
        return 0;
    }

    if (namelen == 12 && !strncasecmp((const char*)name, "content-type", 12))
    {
        if (stream->has_content_type)
        {
            stream->error_status = cHTTPX_StatusBadRequest;
            return 0;
        }
        stream->has_content_type = true;
    }

    /* Two terminators per pair fit in the original per-field bounds. */
    const size_t limit = (size_t)MAX_HEADERS * (MAX_HEADER_NAME + MAX_HEADER_VALUE);
    size_t added = namelen + valuelen + 2;
    if (added > limit - stream->header_bytes)
    {
        stream->error_status = cHTTPX_StatusRequestHeaderFieldsTooLarge;
        return 0;
    }
    size_t required = stream->header_bytes + added;
    size_t capacity = stream->header_heap ? stream->header_capacity : sizeof(stream->header_inline);
    if (required > capacity)
    {
        while (capacity < required)
            capacity = capacity > limit / 2 ? limit : capacity * 2;
        bool was_inline = stream->header_heap == NULL;
        char* grown = realloc(stream->header_heap, capacity);
        if (!grown)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        if (was_inline)
            memcpy(grown, stream->header_inline, stream->header_bytes);
        stream->header_heap = grown;
        stream->header_capacity = capacity;
    }

    char* bytes = stream->header_heap ? stream->header_heap : stream->header_inline;
    size_t i = stream->headers_count++;
    size_t start = stream->header_bytes;
    stream->headers[i].name = start;
    memcpy(bytes + start, name, namelen);
    bytes[start + namelen] = '\0';
    start += namelen + 1;
    stream->headers[i].value = start;
    memcpy(bytes + start, value, valuelen);
    bytes[start + valuelen] = '\0';
    stream->header_bytes = required;
    return 0;
}

static const char* h2_header_bytes(const chttpx_h2_stream_t* stream)
{
    return stream->header_heap ? stream->header_heap : stream->header_inline;
}

/**
 * Look up a request header by case-insensitive name.
 *
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 * @param name Header field name to match case-insensitively.
 * @return Header value string, or NULL when the name is absent.
 */
static const char* h2_request_header(const chttpx_h2_stream_t* stream, const char* name)
{
    if (!stream || !name)
        return NULL;
    const char* bytes = h2_header_bytes(stream);
    for (size_t i = 0; i < stream->headers_count; i++)
        if (strcasecmp(bytes + stream->headers[i].name, name) == 0)
            return bytes + stream->headers[i].value;
    return NULL;
}

/**
 * Append request body bytes with size enforcement.
 *
 * @param connection Server-side HTTP/2 connection state.
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 * @param data Payload bytes for the current chunk.
 * @param len Number of payload bytes in the chunk.
 * @return Zero on success or a negative error code.
 */
static int h2_append_body(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream, const uint8_t* data, size_t len)
{
    if (!stream || (len && !data))
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    if (stream->error_status)
        return 0;

    if (!len)
        return 0;
    if (!stream->body_size)
    {
        const char* type = h2_request_header(stream, "content-type");
        bool memory = _chttpx_memory_body(type);
        stream->body_limit = memory ? connection->server->max_body_size : connection->server->max_upload_size;
        if (!memory && len <= stream->body_limit)
        {
            stream->upload = _chttpx_upload_stream(type, stream->upload_path, sizeof(stream->upload_path));
            if (!stream->upload)
            {
                stream->error_status = cHTTPX_StatusInternalServerError;
                return 0;
            }
        }
    }

    if (stream->body_size > stream->body_limit || len > stream->body_limit - stream->body_size ||
        stream->body_size + len == SIZE_MAX)
    {
        stream->error_status = cHTTPX_StatusPayloadTooLarge;
        h2_release_body(stream);
        return 0;
    }
    if (stream->upload)
    {
        if (fwrite(data, 1, len, stream->upload) != len)
        {
            stream->error_status = cHTTPX_StatusInternalServerError;
            h2_release_body(stream);
        }
        else
            stream->body_size += len;
        return 0;
    }
    size_t required = stream->body_size + len + 1;
    if (required > stream->body_capacity)
    {
        size_t capacity = stream->body_capacity ? stream->body_capacity : 4096;
        while (capacity < required)
        {
            size_t next = capacity * 2;
            if (next < capacity || next - 1 > stream->body_limit)
                next = stream->body_limit == SIZE_MAX ? required : stream->body_limit + 1;
            capacity = next;
            if (capacity < required && capacity == stream->body_limit + 1)
                return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
        }
        unsigned char* resized = realloc(stream->body, capacity);
        if (!resized)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        stream->body = resized;
        stream->body_capacity = capacity;
    }

    if (len)
        memcpy(stream->body + stream->body_size, data, len);
    stream->body_size += len;
    stream->body[stream->body_size] = '\0';
    return 0;
}

/* Count the equivalent request line, field delimiters and final CRLF to keep
 * max_header_size identical across transports, without building HTTP/1 text. */
static int h2_request_headers(const chttpx_h2_stream_t* stream, chttpx_request_t* req)
{
    if (!stream->method[0] || !stream->path[0])
        return cHTTPX_StatusBadRequest;
    size_t used = strlen(stream->method) + strlen(stream->path) + strlen(CHTTPX_H2_PROTOCOL) + 6;
    size_t limit = req->_server->max_header_size ? req->_server->max_header_size : BUFFER_SIZE - 1;
    bool host = false, length = false;
    const char* bytes = h2_header_bytes(stream);
    for (size_t i = 0; i < stream->headers_count; ++i)
    {
        const char* name = bytes + stream->headers[i].name;
        const char* value = bytes + stream->headers[i].value;
        if (h2_forbidden_header(name))
            continue;
        size_t n = stream->headers[i].value - stream->headers[i].name - 1;
        size_t end = i + 1 < stream->headers_count ? stream->headers[i + 1].name : stream->header_bytes;
        size_t v = end - stream->headers[i].value - 1;
        used += n + v + 4;
        if (used > limit)
            return cHTTPX_StatusRequestHeaderFieldsTooLarge;
        host |= strcasecmp(name, "host") == 0;
        length |= strcasecmp(name, "content-length") == 0;
        while (v && (*value == ' ' || *value == '\t'))
        {
            value++;
            v--;
        }
        while (v && (value[v - 1] == ' ' || value[v - 1] == '\t'))
            v--;
        int status = _chttpx_append_header(req, name, n, value, v);
        if (status)
            return status;
    }
    if (!host && stream->authority[0])
    {
        size_t n = strlen(stream->authority);
        used += 8 + n;
        int status = _chttpx_append_header(req, "Host", 4, stream->authority, n);
        if (status)
            return status;
    }
    if (!length && strcmp(stream->method, "CONNECT"))
    {
        char size[32];
        int n = snprintf(size, sizeof(size), "%zu", stream->body_size);
        used += 18 + (size_t)n;
        int status = _chttpx_append_header(req, "Content-Length", 14, size, (size_t)n);
        if (status)
            return status;
    }
    return used > limit ? cHTTPX_StatusRequestHeaderFieldsTooLarge : 0;
}

/* Synchronous stream writers must finish each chunk before the handler
 * returns. Wait only for this case and periodically observe shutdown. */
static int h2_wait_io(chttpx_h2_server_t* connection, int want, unsigned seconds)
{
    struct pollfd pfd = {.fd = connection->fd, .events = want == CHTTPX_IO_WANT_WRITE ? POLLOUT : POLLIN};
    while (!__atomic_load_n(&connection->server->shutdown_requested, __ATOMIC_ACQUIRE))
    {
        int n = poll(&pfd, 1, 1000);
        if (n > 0)
            return cHTTPX_OK;
        if (n < 0 && errno != EINTR)
            return cHTTPX_ERR_IO;
        if (n == 0 && seconds && --seconds == 0)
            return cHTTPX_ERR_TIMEOUT;
    }
    return cHTTPX_ERR_STATE;
}

/**
 * nghttp2 send callback writing to the connection socket.
 *
 * @param session Active nghttp2 session for the callback.
 * @param data Payload bytes for the current chunk.
 * @param length Buffer capacity or number of bytes to transfer.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Bytes transferred or a negative nghttp2 status.
 */
static ssize_t h2_server_send(nghttp2_session* session, const uint8_t* data, size_t length, int flags, void* user_data)
{
    (void)session;
    (void)flags;
    chttpx_h2_server_t* connection = user_data;
    if (!connection)
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    if (connection->nonblocking && !connection->streaming)
    {
        size_t space = BUFFER_SIZE - connection->output_size;
        if (!space)
        {
            connection->blocked = true;
            return NGHTTP2_ERR_WOULDBLOCK;
        }
        size_t n = length < space ? length : space;
        memcpy(connection->output + connection->output_size, data, n);
        connection->output_size += n;
        return (ssize_t)n;
    }
    /* A synchronous SSE handler flushes each event before returning. */
    while (connection->nonblocking)
    {
        int n = _chttpx_io_send_nonblocking(connection->fd, connection->tls_session, data, length);
        if (n > 0)
            return n;
        if ((n != CHTTPX_IO_WANT_WRITE && n != CHTTPX_IO_WANT_READ) ||
            h2_wait_io(connection, n, connection->server->write_timeout_sec) != cHTTPX_OK)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    return _chttpx_io_send_all(connection->fd, connection->tls_session, data, length) == cHTTPX_OK ? (ssize_t)length
               : NGHTTP2_ERR_CALLBACK_FAILURE;
}

static void h2_sse_reap_chunks(chttpx_h2_stream_t* stream)
{
    while (stream && stream->sse_chunks && stream->sse_chunks->completed)
    {
        chttpx_h2_sse_chunk_t* chunk = stream->sse_chunks;
        stream->sse_chunks = chunk->next;
        if (!stream->sse_chunks)
            stream->sse_chunks_tail = NULL;
        free(chunk);
    }
}

static ssize_t h2_sse_read(nghttp2_session* session, int32_t stream_id, uint8_t* buf, size_t length, uint32_t* data_flags, nghttp2_data_source* source, void* user_data)
{
    (void)session;
    (void)stream_id;
    (void)user_data;
    chttpx_h2_sse_chunk_t* chunk = source ? source->ptr : NULL;
    if (!chunk || !data_flags)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    size_t remaining = chunk->size - chunk->offset;
    size_t take = remaining < length ? remaining : length;
    if (take)
        memcpy(buf, chunk->data + chunk->offset, take);
    chunk->offset += take;

    if (chunk->offset >= chunk->size)
    {
        chunk->completed = true;
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    }
    return (ssize_t)take;
}

static int h2_sse_queue(chttpx_h2_stream_t* stream, const void* data, size_t size, uint8_t flags)
{
    if (!stream || !stream->connection || !stream->connection->session || stream->closed)
        return cHTTPX_ERR_STATE;

    if (size > SIZE_MAX - sizeof(chttpx_h2_sse_chunk_t))
        return cHTTPX_ERR_LIMIT;
    chttpx_h2_sse_chunk_t* chunk = malloc(sizeof(*chunk) + size);
    if (!chunk)
        return cHTTPX_ERR_MEMORY;
    *chunk = (chttpx_h2_sse_chunk_t){0};
    if (size)
        memcpy(chunk->data, data, size);
    chunk->size = size;

    if (stream->sse_chunks_tail)
        stream->sse_chunks_tail->next = chunk;
    else
        stream->sse_chunks = chunk;
    stream->sse_chunks_tail = chunk;

    nghttp2_data_provider provider = {
        .source = {.ptr = chunk},
        .read_callback = h2_sse_read,
    };

    int rv = nghttp2_submit_data(stream->connection->session, flags, stream->id, &provider);
    if (rv != 0)
    {
        if (stream->sse_chunks == chunk)
            stream->sse_chunks = NULL;
        else
        {
            chttpx_h2_sse_chunk_t* previous = stream->sse_chunks;
            while (previous && previous->next != chunk)
                previous = previous->next;
            if (previous)
                previous->next = NULL;
        }
        stream->sse_chunks_tail = stream->sse_chunks;
        while (stream->sse_chunks_tail && stream->sse_chunks_tail->next)
            stream->sse_chunks_tail = stream->sse_chunks_tail->next;
        free(chunk);
        stream->sse_connected = false;
        return cHTTPX_ERR_PROTOCOL;
    }

    if (nghttp2_session_send(stream->connection->session) != 0)
    {
        stream->sse_connected = false;
        return cHTTPX_ERR_IO;
    }

    while (!chunk->completed && !stream->closed &&
           !__atomic_load_n(&stream->connection->server->shutdown_requested, __ATOMIC_ACQUIRE))
    {
        unsigned char input[BUFFER_SIZE];
        chttpx_h2_server_t* connection = stream->connection;
        int received = _chttpx_io_recv_nonblocking(connection->fd, connection->tls_session, input, sizeof(input));
        if (received == CHTTPX_IO_WANT_READ || received == CHTTPX_IO_WANT_WRITE)
        {
            int wait = h2_wait_io(connection, received, connection->server->read_timeout_sec);
            if (wait == cHTTPX_OK)
                continue;
            received = wait;
        }
        if (received <= 0)
        {
            stream->sse_connected = false;
            return received == cHTTPX_ERR_TIMEOUT ? cHTTPX_ERR_TIMEOUT : cHTTPX_ERR_IO;
        }

        size_t offset = 0;
        while (offset < (size_t)received)
        {
            ssize_t consumed = nghttp2_session_mem_recv(stream->connection->session, input + offset, (size_t)received - offset);
            if (consumed <= 0)
            {
                stream->sse_connected = false;
                return cHTTPX_ERR_PROTOCOL;
            }
            offset += (size_t)consumed;
        }

        if (nghttp2_session_send(stream->connection->session) != 0)
        {
            stream->sse_connected = false;
            return cHTTPX_ERR_IO;
        }
    }

    bool closed = stream->closed;
    h2_sse_reap_chunks(stream);
    if (closed && !(flags & NGHTTP2_FLAG_END_STREAM))
        return cHTTPX_ERR_STATE;
    if (__atomic_load_n(&stream->connection->server->shutdown_requested, __ATOMIC_ACQUIRE) && !(flags & NGHTTP2_FLAG_END_STREAM))
        return cHTTPX_ERR_STATE;
    return cHTTPX_OK;
}

static int h2_sse_open(void* context, const struct chttpx_response* response)
{
    chttpx_h2_stream_t* stream = context;
    if (!stream || !stream->connection || !response || stream->closed || stream->sse_open)
        return cHTTPX_ERR_STATE;

    char status_text[4];
    snprintf(status_text, sizeof(status_text), "%03d", response->status);

    nghttp2_nv headers[MAX_HEADERS + 3];
    char names[MAX_HEADERS][MAX_HEADER_NAME];
    size_t count = 0;
    headers[count++] = h2_nv(":status", status_text);
    headers[count++] = h2_nv("content-type", response->content_type ? response->content_type : cHTTPX_CTYPE_SSE);

    for (size_t i = 0; i < response->headers_count && count < CHTTPX_ARRAY_LEN(headers); i++)
    {
        if (h2_forbidden_header(response->headers[i].name) ||
            strcasecmp(response->headers[i].name, "content-length") == 0 ||
            strcasecmp(response->headers[i].name, "content-type") == 0)
            continue;

        size_t name_size = strlen(response->headers[i].name);
        if (name_size >= sizeof(names[0]))
            return cHTTPX_ERR_LIMIT;
        for (size_t j = 0; j <= name_size; j++)
            names[i][j] = (char)tolower((unsigned char)response->headers[i].name[j]);
        headers[count++] = h2_nv(names[i], response->headers[i].value);
    }

    int rv = nghttp2_submit_headers(stream->connection->session, NGHTTP2_FLAG_NONE, stream->id, NULL, headers, count, NULL);
    if (rv != 0)
        return cHTTPX_ERR_PROTOCOL;

    stream->responded = true;
    stream->connection->streaming = true;
    stream->sse_open = true;
    stream->sse_connected = true;

    if (nghttp2_session_send(stream->connection->session) != 0)
    {
        stream->sse_connected = false;
        return cHTTPX_ERR_IO;
    }
    return cHTTPX_OK;
}

static int h2_sse_write(void* context, const void* data, size_t size)
{
    chttpx_h2_stream_t* stream = context;
    if (!stream || !data || !size || !stream->sse_open || stream->sse_closing || stream->closed ||
        !stream->connection || __atomic_load_n(&stream->connection->server->shutdown_requested, __ATOMIC_ACQUIRE))
        return cHTTPX_ERR_STATE;
    return h2_sse_queue(stream, data, size, NGHTTP2_FLAG_NONE);
}

static int h2_sse_close(void* context)
{
    chttpx_h2_stream_t* stream = context;
    if (!stream || !stream->sse_open || stream->closed)
        return cHTTPX_OK;
    if (stream->sse_closing)
        return cHTTPX_OK;

    stream->sse_closing = true;
    stream->sse_connected = false;
    return h2_sse_queue(stream, NULL, 0, NGHTTP2_FLAG_END_STREAM);
}

static bool h2_sse_connected(void* context)
{
    chttpx_h2_stream_t* stream = context;
    if (!stream || !stream->connection || !stream->sse_open || stream->sse_closing || stream->closed || !stream->sse_connected)
        return false;
    return !__atomic_load_n(&stream->connection->server->shutdown_requested, __ATOMIC_ACQUIRE);
}

/**
 * nghttp2 data provider for response bodies.
 *
 * @param session Active nghttp2 session for the callback.
 * @param stream_id HTTP/2 stream identifier.
 * @param buf Output buffer filled by the nghttp2 data provider.
 * @param length Buffer capacity or number of bytes to transfer.
 * @param data_flags Out flags telling nghttp2 when body transmission ends.
 * @param source Originating request for inherited metadata.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Bytes transferred or a negative nghttp2 status.
 */
static ssize_t h2_response_read(nghttp2_session* session, int32_t stream_id, uint8_t* buf, size_t length, uint32_t* data_flags, nghttp2_data_source* source, void* user_data)
{
    (void)session;
    (void)stream_id;
    (void)user_data;
    chttpx_h2_stream_t* stream = source ? source->ptr : NULL;
    if (!stream || !data_flags)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    uint64_t body_size = stream->response_size;
    uint64_t remaining = body_size - stream->response_body_sent;
    size_t take = remaining < length ? (size_t)remaining : length;
    if (stream->response_file)
    {
        if (fread(buf, 1, take, stream->response_file) != take)
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    else if (take)
        memcpy(buf, stream->response + stream->response_body_sent, take);
    stream->response_body_sent += take;
    if (stream->response_body_sent >= body_size)
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    return (ssize_t)take;
}

/**
 * Submit a minimal HTTP/2 response without a body.
 *
 * @param connection Server-side HTTP/2 connection state.
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 * @param status HTTP status code for the response.
 * @param content_type Content-Type header value.
 * @return Zero on success or a negative error code.
 */
static int h2_submit_text_response(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream, int status, const char* content_type)
{
    char status_text[4];
    snprintf(status_text, sizeof(status_text), "%03d", status);

    nghttp2_nv headers[3];
    size_t count = 0;
    headers[count++] = h2_nv(":status", status_text);
    headers[count++] = h2_nv("content-length", "0");
    if (content_type)
        headers[count++] = h2_nv("content-type", content_type);

    int rv = nghttp2_submit_response(connection->session, stream->id, headers, count, NULL);
    if (rv == 0)
        stream->responded = true;
    return rv;
}

static ssize_t h2_websocket_data_read(nghttp2_session* session, int32_t stream_id, uint8_t* buf, size_t length,
                                      uint32_t* data_flags, nghttp2_data_source* source, void* user_data)
{
    (void)session;
    (void)stream_id;
    (void)user_data;
    chttpx_h2_ws_send_t* send = source ? source->ptr : NULL;
    if (!send || !data_flags)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    size_t remaining = send->size - send->offset;
    size_t take = remaining < length ? remaining : length;
    if (take)
        memcpy(buf, send->data + send->offset, take);
    send->offset += take;

    if (send->offset >= send->size)
    {
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
        if (!send->end_stream)
            *data_flags |= NGHTTP2_DATA_FLAG_NO_END_STREAM;
        send->completed = true;
    }
    return (ssize_t)take;
}

static void h2_websocket_cleanup_outgoing(chttpx_h2_server_t* connection, bool all)
{
    if (!connection)
        return;

    chttpx_h2_ws_send_t** current = &connection->ws_outgoing;
    while (*current)
    {
        chttpx_h2_ws_send_t* send = *current;
        if (all || send->completed)
        {
            *current = send->next;
            free(send);
            continue;
        }
        current = &send->next;
    }
}

static int h2_websocket_transport_send(void* context, const unsigned char* data, size_t len, bool end_stream)
{
    chttpx_h2_stream_t* stream = context;
    chttpx_h2_server_t* connection = stream ? stream->connection : NULL;
    if (!stream || !connection || !connection->session || (!data && len))
        return cHTTPX_ERR_STATE;

    if (len > SIZE_MAX - sizeof(chttpx_h2_ws_send_t))
        return cHTTPX_ERR_LIMIT;
    chttpx_h2_ws_send_t* send = malloc(sizeof(*send) + len);
    if (!send)
        return cHTTPX_ERR_MEMORY;
    *send = (chttpx_h2_ws_send_t){0};
    if (len)
        memcpy(send->data, data, len);
    send->connection = connection;
    send->stream_id = stream->id;
    send->size = len;
    send->end_stream = end_stream;
    send->next = connection->ws_outgoing;
    connection->ws_outgoing = send;

    nghttp2_data_provider provider = {
        .source = {.ptr = send},
        .read_callback = h2_websocket_data_read,
    };

    int rv = nghttp2_submit_data(connection->session, NGHTTP2_FLAG_NONE, stream->id, &provider);
    if (rv != 0)
    {
        connection->ws_outgoing = send->next;
        free(send);
        return cHTTPX_ERR_IO;
    }
    return cHTTPX_OK;
}

static chttpx_request_t* h2_websocket_request_create(chttpx_h2_server_t* connection, const chttpx_h2_stream_t* stream)
{
    if (!connection || !stream)
        return NULL;

    chttpx_request_t* request = calloc(1, sizeof(*request));
    if (!request)
        return NULL;

    request->method = strdup("CONNECT");
    request->path = strdup(stream->path);
    if (!request->method || !request->path)
    {
        free(request->method);
        free(request->path);
        free(request);
        return NULL;
    }

    request->client_fd = connection->fd;
    memcpy(request->client_ip, connection->client_ip, sizeof(request->client_ip));
    request->_server = connection->server;
    request->_tls_session = connection->tls_session;
    snprintf(request->protocol, sizeof(request->protocol), "%s", CHTTPX_H2_PROTOCOL);

    request->_parse_status = h2_request_headers(stream, request);
    if (!request->_parse_status)
        _chttpx_prepare_request(request);
    return request;
}

static int h2_submit_response(chttpx_request_t* req, chttpx_response_t* res);

static int h2_open_websocket(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream)
{
    if (!connection || !stream || stream->websocket || stream->responded)
        return 0;
    if (stream->error_status)
        return h2_submit_text_response(connection, stream, stream->error_status, cHTTPX_CTYPE_TEXT);
    const char* version = h2_request_header(stream, "sec-websocket-version");
    if (!version || strcmp(version, "13") != 0)
        return h2_submit_text_response(connection, stream, cHTTPX_StatusBadRequest, cHTTPX_CTYPE_TEXT);

    chttpx_request_t* request = h2_websocket_request_create(connection, stream);
    if (!request)
        return h2_submit_text_response(connection, stream, 500, cHTTPX_CTYPE_TEXT);
    if (request->_parse_status)
    {
        int status = request->_parse_status;
        _chttpx_free_request(request, true);
        return h2_submit_text_response(connection, stream, status, cHTTPX_CTYPE_TEXT);
    }

    chttpx_response_t* response = calloc(1, sizeof(*response));
    if (!response)
    {
        _chttpx_free_request(request, true);
        return h2_submit_text_response(connection, stream, 500, cHTTPX_CTYPE_TEXT);
    }
    chttpx_wsocket_route_t handler = NULL;
    int rv;
    if (!_chttpx_ws_authorize(request, response, &handler))
    {
        request->_stream_transport.context = stream;
        rv = h2_submit_response(request, response);
        goto done;
    }
    chttpx_wsocket_t* ws = _chttpx_websocket_create(connection->server, connection->fd, request,
                                                     h2_websocket_transport_send, stream);
    if (!ws)
    {
        rv = h2_submit_text_response(connection, stream, 500, cHTTPX_CTYPE_TEXT);
        goto done;
    }

    nghttp2_nv headers[MAX_HEADERS + 1];
    size_t count = 0;
    headers[count++] = h2_nv(":status", "200");
    for (size_t i = 0; i < response->headers_count && i < MAX_HEADERS; ++i)
    {
        char* name = response->headers[i].name;
        if (h2_forbidden_header(name) || !strcasecmp(name, "content-length"))
            continue;
        for (char* p = name; *p; ++p)
            *p = (char)tolower((unsigned char)*p);
        headers[count++] = h2_nv(name, response->headers[i].value);
    }
    rv = nghttp2_submit_headers(connection->session, NGHTTP2_FLAG_NONE, stream->id, NULL, headers, count, NULL);
    if (rv != 0)
    {
        _chttpx_websocket_destroy(ws);
        goto done;
    }
    stream->websocket = ws;
    stream->websocket_request = request;
    request = NULL;
    stream->responded = true;
    _chttpx_websocket_mark_connected(ws);
    handler(ws);

done:
    cHTTPX_ResponseCleanup(response);
    free(response);
    _chttpx_free_request(request, true);
    return rv;
}

/* nghttp2 copies NV_FLAG_NONE fields on submission. DATA can be pulled much
 * later, after middleware and request-owned resources have been released. */
static int h2_submit_response(chttpx_request_t* req, chttpx_response_t* res)
{
    chttpx_h2_stream_t* stream = req->_stream_transport.context;
    bool file = res->_file_stream != NULL;
    if (stream->closed || res->status < 100 || res->status > 599 ||
        (!file && res->body_size && !res->body) || res->headers_count > MAX_HEADERS)
        return cHTTPX_ERR_STATE;

    char status[4], length[32], etag[32];
    snprintf(status, sizeof(status), "%03d", res->status);
    snprintf(length, sizeof(length), "%llu", (unsigned long long)(file ? res->_file_size : res->body_size));
    nghttp2_nv headers[MAX_HEADERS + 9];
    size_t count = 0;
    headers[count++] = h2_nv(":status", status);
    headers[count++] = h2_nv("content-type", res->content_type ? res->content_type : cHTTPX_CTYPE_OCTET);
    headers[count++] = h2_nv("content-length", length);
    if (!file)
    {
        snprintf(etag, sizeof(etag), "\"%llx\"", (unsigned long long)_chttpx_etag_hash(res->body, res->body_size));
        headers[count++] = h2_nv("etag", etag);
    }
    chttpx_serv_t* server = req->_server;
    if (!file && server->cors.enabled)
    {
        const char* origin = _chttpx_allowed_origin(server, cHTTPX_HeaderGet(req, "Origin"));
        if (origin)
        {
            headers[count++] = h2_nv("access-control-allow-origin", origin);
            headers[count++] = h2_nv("access-control-allow-methods", server->cors.methods);
            headers[count++] = h2_nv("access-control-allow-headers", server->cors.headers);
            headers[count++] = h2_nv("access-control-allow-credentials", "true");
        }
    }
    if (!file && req->request_id[0])
        headers[count++] = h2_nv("x-request-id", req->request_id);
    for (size_t i = 0; i < res->headers_count; ++i)
    {
        char* name = res->headers[i].name;
        if (h2_forbidden_header(name) ||
            (file && (!strcasecmp(name, "content-length") || !strcasecmp(name, "content-type"))))
            continue;
        for (char* p = name; *p; ++p)
            *p = (char)tolower((unsigned char)*p);
        headers[count++] = h2_nv(name, res->headers[i].value);
    }
    if (file)
    {
        /* Pull only the bytes allowed by the stream's flow-control window. */
        stream->response_file = res->_file_stream;
        stream->response_size = res->_file_size;
        res->_file_stream = NULL;
    }
    else if (res->body_size)
    {
        if (res->body_ownership == cHTTPX_BODY_OWNED)
        {
            stream->response = (char*)res->body;
            res->body_ownership = cHTTPX_BODY_BORROWED;
        }
        else
        {
            stream->response = malloc(res->body_size);
            if (!stream->response)
                return cHTTPX_ERR_MEMORY;
            memcpy(stream->response, res->body, res->body_size);
        }
        stream->response_size = res->body_size;
    }
    nghttp2_data_provider provider = {.source.ptr = stream, .read_callback = h2_response_read};
    int rv = nghttp2_submit_response(stream->connection->session, stream->id, headers, count,
                                     stream->response_size ? &provider : NULL);
    if (rv != 0)
        return cHTTPX_ERR_PROTOCOL;
    stream->responded = true;
    return cHTTPX_OK;
}

/**
 * Dispatch one complete HTTP/2 request to the server core.
 *
 * @param connection Server-side HTTP/2 connection state.
 * @param stream HTTP/2 stream being decoded, buffered, or responded to.
 * @return Zero on success or a negative error code.
 */
static int h2_process_request(chttpx_h2_server_t* connection, chttpx_h2_stream_t* stream)
{
    if (!connection || !stream || stream->responded)
        return 0;

    if (stream->error_status)
        return h2_submit_text_response(connection, stream, stream->error_status, cHTTPX_CTYPE_TEXT);

    chttpx_request_t* req = calloc(1, sizeof(*req));
    if (!req)
        return h2_submit_text_response(connection, stream, 500, cHTTPX_CTYPE_TEXT);
    req->_server = connection->server;
    req->client_fd = connection->fd;
    req->_tls_session = connection->tls_session;
    int status = h2_request_headers(stream, req);
    if (status)
    {
        free(req);
        return h2_submit_text_response(connection, stream, status, cHTTPX_CTYPE_TEXT);
    }
    req->method = strdup(stream->method);
    req->path = strdup(stream->path);
    if (!req->method || !req->path)
        req->_parse_status = cHTTPX_StatusInternalServerError;
    memcpy(req->client_ip, connection->client_ip, sizeof(req->client_ip));
    memcpy(req->protocol, CHTTPX_H2_PROTOCOL, sizeof(CHTTPX_H2_PROTOCOL));
    req->body = stream->body;
    req->content_length = stream->body_size;
    req->body_size = stream->upload ? 0 : stream->body_size;
    if (stream->upload)
    {
        if (fflush(stream->upload) != 0 || fseek(stream->upload, 0, SEEK_SET) != 0)
            req->_parse_status = cHTTPX_StatusInternalServerError;
        req->_multipart_stream = stream->upload;
    }
    req->_stream_transport = (chttpx_stream_transport_t){
        .context = stream,
        .open = h2_sse_open,
        .write = h2_sse_write,
        .close = h2_sse_close,
        .connected = h2_sse_connected,
    };

    stream->handler_active = true;
    int result = _chttpx_execute_request(req, NULL, 0, stream->upload_path, h2_submit_response, NULL, NULL);
    connection->streaming = false;
    h2_release_body(stream);
    stream->handler_active = false;
    if (stream->closed)
    {
        h2_stream_free(stream);
        return 0;
    }
    if (result != cHTTPX_OK && !stream->responded)
        return h2_submit_text_response(connection, stream, 500, cHTTPX_CTYPE_TEXT);
    return result;
}

static int h2_process_ready(chttpx_h2_server_t* connection)
{
    while (connection && connection->ready_head)
    {
        chttpx_h2_stream_t* stream = connection->ready_head;
        connection->ready_head = stream->ready_next;
        if (!connection->ready_head)
            connection->ready_tail = NULL;
        stream->ready_next = NULL;
        stream->ready_queued = false;

        int rv = h2_process_request(connection, stream);
        if (rv != 0)
            return rv;
    }
    return 0;
}

/**
 * Allocate stream state when request headers begin.
 *
 * @param session Active nghttp2 session for the callback.
 * @param frame Incoming nghttp2 frame metadata.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_server_begin_headers(nghttp2_session* session, const nghttp2_frame* frame, void* user_data)
{
    chttpx_h2_server_t* connection = user_data;
    if (!connection || !frame || frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
        return 0;

    chttpx_h2_stream_t* stream = calloc(1, sizeof(*stream));
    if (!stream)
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    stream->id = frame->hd.stream_id;
    stream->connection = connection;

    int rv = nghttp2_session_set_stream_user_data(session, stream->id, stream);
    if (rv != 0)
    {
        free(stream);
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    stream->active_next = connection->active;
    stream->active_link = &connection->active;
    if (connection->active)
        connection->active->active_link = &stream->active_next;
    connection->active = stream;
    return 0;
}

/**
 * Handle one request header field on the server session.
 *
 * @param session Active nghttp2 session for the callback.
 * @param frame Incoming nghttp2 frame metadata.
 * @param name Header field name bytes.
 * @param namelen Header name length in bytes.
 * @param value Header field value bytes.
 * @param valuelen Header value length in bytes.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_server_header(nghttp2_session* session, const nghttp2_frame* frame, const uint8_t* name, size_t namelen, const uint8_t* value, size_t valuelen, uint8_t flags, void* user_data)
{
    (void)flags;
    (void)user_data;
    if (!frame || frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_REQUEST)
        return 0;
    chttpx_h2_stream_t* stream = h2_stream(session, frame->hd.stream_id);
    return h2_stream_add_header(stream, name, namelen, value, valuelen);
}

/**
 * Handle one request DATA chunk on the server session.
 *
 * @param session Active nghttp2 session for the callback.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param stream_id HTTP/2 stream identifier.
 * @param data Payload bytes for the current chunk.
 * @param len Number of payload bytes in the chunk.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_server_data(nghttp2_session* session, uint8_t flags, int32_t stream_id, const uint8_t* data, size_t len, void* user_data)
{
    (void)flags;
    chttpx_h2_server_t* connection = user_data;
    chttpx_h2_stream_t* stream = h2_stream(session, stream_id);
    if (!stream)
        return 0;

    if (stream->websocket)
    {
        int result = _chttpx_websocket_feed(stream->websocket, data, len);
        if (result == cHTTPX_OK || result == cHTTPX_ERR_PROTOCOL || result == cHTTPX_ERR_STATE)
            return 0;
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    }

    return stream->responded ? 0 : h2_append_body(connection, stream, data, len);
}

/**
 * Finalize request handling when END_STREAM is seen.
 *
 * @param session Active nghttp2 session for the callback.
 * @param frame Incoming nghttp2 frame metadata.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_server_frame_recv(nghttp2_session* session, const nghttp2_frame* frame, void* user_data)
{
    chttpx_h2_server_t* connection = user_data;
    if (!connection || !frame)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    if (frame->hd.stream_id <= 0)
        return 0;

    chttpx_h2_stream_t* stream = h2_stream(session, frame->hd.stream_id);
    if (!stream)
        return 0;

    if (frame->hd.type == NGHTTP2_HEADERS &&
        frame->headers.cat == NGHTTP2_HCAT_REQUEST &&
        (frame->hd.flags & NGHTTP2_FLAG_END_HEADERS) &&
        strcmp(stream->method, "CONNECT") == 0 &&
        strcmp(stream->protocol, "websocket") == 0)
    {
        if (frame->hd.flags & NGHTTP2_FLAG_END_STREAM)
            return h2_submit_text_response(connection, stream, cHTTPX_StatusBadRequest, cHTTPX_CTYPE_TEXT) == 0
                       ? 0
                       : NGHTTP2_ERR_CALLBACK_FAILURE;

        int rv = h2_open_websocket(connection, stream);
        return rv == 0 ? 0 : NGHTTP2_ERR_CALLBACK_FAILURE;
    }

    if (!(frame->hd.flags & NGHTTP2_FLAG_END_STREAM))
        return 0;
    if (frame->hd.type != NGHTTP2_HEADERS && frame->hd.type != NGHTTP2_DATA)
        return 0;
    if (stream->websocket)
        return 0;

    if (!stream->request_ready)
    {
        stream->request_ready = true;
        h2_ready_push(connection, stream);
    }
    return 0;
}

/**
 * Free stream state when nghttp2 closes a stream.
 *
 * @param session Active nghttp2 session for the callback.
 * @param stream_id HTTP/2 stream identifier.
 * @param error_code nghttp2 stream error code reported on close.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_server_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* user_data)
{
    (void)error_code;
    chttpx_h2_server_t* connection = user_data;
    if (connection)
        for (chttpx_h2_ws_send_t* send = connection->ws_outgoing; send; send = send->next)
            if (send->stream_id == stream_id)
                send->completed = true;

    chttpx_h2_stream_t* stream = h2_stream(session, stream_id);
    if (stream)
    {
        if (connection)
            h2_ready_remove(connection, stream);
        stream->closed = true;
        stream->sse_connected = false;
        nghttp2_session_set_stream_user_data(session, stream_id, NULL);
        if (!stream->handler_active)
            h2_stream_free(stream);
    }
    return 0;
}

static int h2_init(chttpx_h2_server_t* connection, chttpx_serv_t* server, chttpx_socket_t fd, void* tls, const char* ip)
{
    int enabled = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
    connection->server = server;
    connection->fd = fd;
    connection->tls_session = tls;
    snprintf(connection->client_ip, sizeof(connection->client_ip), "%s", ip);
    nghttp2_session_callbacks* callbacks = NULL;
    if (nghttp2_session_callbacks_new(&callbacks) != 0)
        return cHTTPX_ERR_MEMORY;

    nghttp2_session_callbacks_set_send_callback(callbacks, h2_server_send);
    nghttp2_session_callbacks_set_on_begin_headers_callback(callbacks, h2_server_begin_headers);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, h2_server_header);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, h2_server_data);
    nghttp2_session_callbacks_set_on_frame_recv_callback(callbacks, h2_server_frame_recv);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, h2_server_stream_close);

    int rv = nghttp2_session_server_new(&connection->session, callbacks, connection);
    nghttp2_session_callbacks_del(callbacks);
    if (rv != 0)
        return cHTTPX_ERR_MEMORY;

    nghttp2_settings_entry settings[] = {
        {NGHTTP2_SETTINGS_MAX_CONCURRENT_STREAMS, 128},
        {NGHTTP2_SETTINGS_ENABLE_CONNECT_PROTOCOL, 1},
    };
    return nghttp2_submit_settings(connection->session, NGHTTP2_FLAG_NONE, settings,
                                    CHTTPX_ARRAY_LEN(settings)) == 0 ? cHTTPX_OK : cHTTPX_ERR_PROTOCOL;
}

void _chttpx_http2_destroy(chttpx_h2_server_t* connection)
{
    if (!connection)
        return;
    if (connection->session)
        nghttp2_session_del(connection->session);
    connection->session = NULL;
    /* nghttp2_session_del does not run close callbacks for unfinished streams. */
    while (connection->active)
        h2_stream_free(connection->active);
    h2_websocket_cleanup_outgoing(connection, true);
    free(connection);
}

static int h2_receive(chttpx_h2_server_t* connection, const unsigned char* input, size_t size)
{
    size_t offset = 0;
    while (offset < size)
    {
        ssize_t consumed = nghttp2_session_mem_recv(connection->session, input + offset, size - offset);
        if (consumed <= 0)
            return cHTTPX_ERR_PROTOCOL;
        offset += (size_t)consumed;
    }
    return h2_process_ready(connection) == 0 ? cHTTPX_OK : cHTTPX_ERR_PROTOCOL;
}

/* The event loop owns the socket. Each job consumes a bounded input batch
 * and reuses the same storage for serialized frames. No other thread touches
 * nghttp2 while the job runs. A full buffer suspends the nghttp2 producer. */
int _chttpx_http2_step(chttpx_h2_server_t** state, chttpx_serv_t* server, chttpx_socket_t fd, void* tls, const char* ip,
                       char* buffer, size_t* size)
{
    if (!*state)
    {
        *state = calloc(1, sizeof(**state));
        if (!*state)
            return cHTTPX_ERR_MEMORY;
        (*state)->nonblocking = true;
        int result = h2_init(*state, server, fd, tls, ip);
        if (result != cHTTPX_OK)
            return result;
    }
    chttpx_h2_server_t* connection = *state;
    if (*size && h2_receive(connection, (unsigned char*)buffer, *size) != cHTTPX_OK)
        return cHTTPX_ERR_PROTOCOL;
    connection->blocked = false;
    connection->output = buffer;
    connection->output_size = 0;
    int result = nghttp2_session_send(connection->session);
    connection->output = NULL;
    if (result != 0)
        return cHTTPX_ERR_IO;
    *size = connection->output_size;
    h2_websocket_cleanup_outgoing(connection, false);
    if (connection->blocked)
        return CHTTPX_H2_RESCHEDULE;
    return nghttp2_session_want_read(connection->session) ? CHTTPX_IO_WANT_READ : cHTTPX_OK;
}

/* Standalone blocking entry point for chttpx_handle and socketpair users. */
static int h2_drive(chttpx_h2_server_t* connection)
{
    unsigned char buffer[BUFFER_SIZE];
    while (!__atomic_load_n(&connection->server->shutdown_requested, __ATOMIC_ACQUIRE))
    {
        if (nghttp2_session_send(connection->session) != 0)
            return cHTTPX_ERR_IO;
        h2_websocket_cleanup_outgoing(connection, false);
        if (!nghttp2_session_want_read(connection->session) && !nghttp2_session_want_write(connection->session))
            break;
        int n = _chttpx_io_recv(connection->fd, connection->tls_session, buffer, sizeof(buffer));
        if (n <= 0)
            return n;
        if (h2_receive(connection, buffer, (size_t)n) != cHTTPX_OK)
            return cHTTPX_ERR_PROTOCOL;
    }
    return cHTTPX_OK;
}

int _chttpx_http2_serve(chttpx_serv_t* server, chttpx_socket_t client_fd, void* tls_session)
{
    if (!server)
        return cHTTPX_ERR_INVALID_ARGUMENT;
    chttpx_h2_server_t* connection = calloc(1, sizeof(*connection));
    if (!connection)
        return cHTTPX_ERR_MEMORY;
    int result = h2_init(connection, server, client_fd, tls_session, cHTTPX_ClientInetIP(client_fd));
    if (result == cHTTPX_OK)
        result = h2_drive(connection);
    _chttpx_http2_destroy(connection);
    return result;
}

/**
 * Parse http(s) base URL into host, port, and path.
 *
 * @param base_url Remote http(s) base URL.
 * @param parsed Output structure receiving parsed URL fields.
 * @return Zero on success or a negative error code.
 */
static int h2_parse_url(const char* base_url, chttpx_h2_url_t* parsed)
{
    if (!base_url || !parsed)
        return 0;

    memset(parsed, 0, sizeof(*parsed));
    const char* cursor = NULL;
    if (strncmp(base_url, "https://", 8) == 0)
    {
        parsed->tls = true;
        cursor = base_url + 8;
    }
    else if (strncmp(base_url, "http://", 7) == 0)
        cursor = base_url + 7;
    else
        return 0;

    const char* slash = strchr(cursor, '/');
    size_t authority_len = slash ? (size_t)(slash - cursor) : strlen(cursor);
    if (!authority_len || authority_len >= CHTTPX_H2_MAX_AUTHORITY)
        return 0;

    char authority[CHTTPX_H2_MAX_AUTHORITY];
    memcpy(authority, cursor, authority_len);
    authority[authority_len] = '\0';

    if (authority[0] == '[')
    {
        char* close = strchr(authority, ']');
        if (!close)
            return 0;
        *close = '\0';
        snprintf(parsed->host, sizeof(parsed->host), "%s", authority + 1);
        if (close[1] == ':')
            snprintf(parsed->port, sizeof(parsed->port), "%s", close + 2);
    }
    else
    {
        char* colon = strrchr(authority, ':');
        if (colon && strchr(authority, ':') == colon)
        {
            *colon = '\0';
            snprintf(parsed->port, sizeof(parsed->port), "%s", colon + 1);
        }
        snprintf(parsed->host, sizeof(parsed->host), "%s", authority);
    }

    if (!parsed->host[0])
        return 0;
    if (!parsed->port[0])
        snprintf(parsed->port, sizeof(parsed->port), "%s", parsed->tls ? "443" : "80");
    if (slash)
        snprintf(parsed->base_path, sizeof(parsed->base_path), "%s", slash);
    return 1;
}

/**
 * Apply outbound call read/write timeouts on a socket.
 *
 * @param fd Socket descriptor.
 * @return Zero on success or a negative error code.
 */
static int h2_set_call_timeouts(chttpx_socket_t fd)
{
    struct timeval timeout = {.tv_sec = CHTTPX_H2_CALL_TIMEOUT_SEC, .tv_usec = 0};
    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) != 0)
        return cHTTPX_ERR_UNAVAILABLE;
    return cHTTPX_OK;
}

/**
 * TCP-connect to a parsed remote URL.
 *
 * @param remote Parsed remote host, port, and base path.
 * @param connected Output socket set when TCP connect succeeds.
 * @return Zero on success or a negative error code.
 */
static int h2_connect(const chttpx_h2_url_t* remote, chttpx_socket_t* connected)
{
    if (!remote || !connected)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    struct addrinfo hints;
    struct addrinfo* result = NULL;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    if (getaddrinfo(remote->host, remote->port, &hints, &result) != 0)
        return cHTTPX_ERR_UNAVAILABLE;

    int final_result = cHTTPX_ERR_UNAVAILABLE;
    for (struct addrinfo* current = result; current; current = current->ai_next)
    {
        chttpx_socket_t fd = socket(current->ai_family, current->ai_socktype, current->ai_protocol);
        if (fd < 0)
            continue;

        if (h2_set_call_timeouts(fd) != cHTTPX_OK)
        {
            chttpx_close(fd);
            continue;
        }

        if (connect(fd, current->ai_addr, (int)current->ai_addrlen) == 0)
        {
            int enabled = 1;
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled));
            *connected = fd;
            final_result = cHTTPX_OK;
            break;
        }
        chttpx_close(fd);
    }

    freeaddrinfo(result);
    return final_result;
}

/**
 * Map arbitrary content types to library constants.
 *
 * @param content_type Content-Type value from the remote response.
 * @return Stable library Content-Type constant for the given value.
 */
static const char* h2_stable_content_type(const char* content_type)
{
    if (!content_type || !*content_type)
        return cHTTPX_CTYPE_OCTET;
#define CHTTPX_H2_MATCH_CTYPE(value) if (strcasecmp(content_type, value) == 0) return value
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_HTML);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_TEXT);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_XML);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_CSS);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_CSV);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_JSON);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_SSE);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_FORM);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_MULTI);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_OCTET);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_JS);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_PNG);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_JPEG);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_GIF);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_WEBP);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_SVG);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_MP3);
    CHTTPX_H2_MATCH_CTYPE(cHTTPX_CTYPE_MP4);
#undef CHTTPX_H2_MATCH_CTYPE
    return cHTTPX_CTYPE_OCTET;
}

/**
 * nghttp2 send callback for outbound client sessions.
 *
 * @param session Active nghttp2 session for the callback.
 * @param data Payload bytes for the current chunk.
 * @param length Buffer capacity or number of bytes to transfer.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Bytes transferred or a negative nghttp2 status.
 */
static ssize_t h2_client_send(nghttp2_session* session, const uint8_t* data, size_t length, int flags, void* user_data)
{
    (void)session;
    (void)flags;
    chttpx_h2_client_t* client = user_data;
    if (!client)
        return NGHTTP2_ERR_CALLBACK_FAILURE;
    return _chttpx_io_send_all(client->fd, client->tls_session, data, length) == cHTTPX_OK ? (ssize_t)length
               : NGHTTP2_ERR_CALLBACK_FAILURE;
}

/**
 * Collect response headers for an outbound HTTP/2 call.
 *
 * @param session Active nghttp2 session for the callback.
 * @param frame Incoming nghttp2 frame metadata.
 * @param name Header field name bytes.
 * @param namelen Header name length in bytes.
 * @param value Header field value bytes.
 * @param valuelen Header value length in bytes.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_client_header(nghttp2_session* session, const nghttp2_frame* frame, const uint8_t* name, size_t namelen, const uint8_t* value, size_t valuelen, uint8_t flags, void* user_data)
{
    (void)session;
    (void)flags;
    chttpx_h2_client_t* client = user_data;
    if (!client || !frame || frame->hd.stream_id != client->stream_id || frame->hd.type != NGHTTP2_HEADERS || frame->headers.cat != NGHTTP2_HCAT_RESPONSE)
        return 0;

    if (namelen == 7 && memcmp(name, ":status", 7) == 0)
    {
        char status[4] = {0};
        if (valuelen != 3)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        memcpy(status, value, 3);
        client->status = atoi(status);
    }
    else if (namelen > 0 && name[0] != ':')
    {
        if (namelen == 12 && memcmp(name, "content-type", 12) == 0)
        {
            size_t copy = valuelen < sizeof(client->content_type) - 1 ? valuelen : sizeof(client->content_type) - 1;
            memcpy(client->content_type, value, copy);
            client->content_type[copy] = '\0';
            return 0;
        }

        /*
         * chttpx_response_t owns representation metadata separately from the
         * generic header array. Copying Content-Length here would make a
         * proxied response emit two content-length fields when it is serialized
         * again by the receiving server.
         */
        if (namelen == 14 && memcmp(name, "content-length", 14) == 0)
            return 0;

        /* nghttp2 supplies NUL-terminated fields. Preserve duplicate headers. */
        if (client->response->headers_count < MAX_HEADERS && namelen < MAX_HEADER_NAME && valuelen < MAX_HEADER_VALUE &&
            cHTTPX_HeaderAdd(client->response, (const char*)name, (const char*)value) != 0)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
    }
    return 0;
}

/**
 * Buffer response body bytes for an outbound HTTP/2 call.
 *
 * @param session Active nghttp2 session for the callback.
 * @param flags Frame or DATA flags supplied by nghttp2.
 * @param stream_id HTTP/2 stream identifier.
 * @param data Payload bytes for the current chunk.
 * @param len Number of payload bytes in the chunk.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_client_data(nghttp2_session* session, uint8_t flags, int32_t stream_id, const uint8_t* data, size_t len, void* user_data)
{
    (void)session;
    (void)flags;
    chttpx_h2_client_t* client = user_data;
    if (!client || stream_id != client->stream_id)
        return 0;

    if (client->body_size > MAX_BUFFER_BODY || len > MAX_BUFFER_BODY - client->body_size)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    size_t required = client->body_size + len + 1;
    if (required > client->body_capacity)
    {
        size_t capacity = client->body_capacity ? client->body_capacity : 4096;
        while (capacity < required)
        {
            if (capacity > MAX_BUFFER_BODY / 2)
            {
                capacity = MAX_BUFFER_BODY + 1;
                break;
            }
            capacity *= 2;
        }
        unsigned char* resized = realloc(client->body, capacity);
        if (!resized)
            return NGHTTP2_ERR_CALLBACK_FAILURE;
        client->body = resized;
        client->body_capacity = capacity;
    }

    if (len)
        memcpy(client->body + client->body_size, data, len);
    client->body_size += len;
    client->body[client->body_size] = '\0';
    return 0;
}

/**
 * Mark client stream complete when nghttp2 closes it.
 *
 * @param session Active nghttp2 session for the callback.
 * @param stream_id HTTP/2 stream identifier.
 * @param error_code nghttp2 stream error code reported on close.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Zero on success or a negative error code.
 */
static int h2_client_stream_close(nghttp2_session* session, int32_t stream_id, uint32_t error_code, void* user_data)
{
    (void)session;
    chttpx_h2_client_t* client = user_data;
    if (client && stream_id == client->stream_id)
    {
        client->stream_error = error_code;
        client->done = true;
    }
    return 0;
}

/**
 * nghttp2 data provider for outbound request bodies.
 *
 * @param session Active nghttp2 session for the callback.
 * @param stream_id HTTP/2 stream identifier.
 * @param buf Output buffer filled by the nghttp2 data provider.
 * @param length Buffer capacity or number of bytes to transfer.
 * @param data_flags Out flags telling nghttp2 when body transmission ends.
 * @param source Originating request for inherited metadata.
 * @param user_data User pointer registered with the nghttp2 callback.
 * @return Bytes transferred or a negative nghttp2 status.
 */
static ssize_t h2_client_body_read(nghttp2_session* session, int32_t stream_id, uint8_t* buf, size_t length, uint32_t* data_flags, nghttp2_data_source* source, void* user_data)
{
    (void)session;
    (void)stream_id;
    (void)user_data;
    chttpx_h2_client_body_t* body = source ? source->ptr : NULL;
    if (!body || !data_flags)
        return NGHTTP2_ERR_CALLBACK_FAILURE;

    size_t remaining = body->size - body->offset;
    size_t take = remaining < length ? remaining : length;
    if (take && body->upload)
    {
        if (fread(buf, 1, take, body->upload) != take)
            return NGHTTP2_ERR_TEMPORAL_CALLBACK_FAILURE;
    }
    else if (take)
        memcpy(buf, body->body + body->offset, take);
    body->offset += take;
    if (body->offset >= body->size)
        *data_flags |= NGHTTP2_DATA_FLAG_EOF;
    return (ssize_t)take;
}

void _chttpx_http2_client_free(chttpx_h2_client_t* client)
{
    if (!client)
        return;
    if (client->session)
        nghttp2_session_del(client->session);
    free(client->body);
    _chttpx_tls_client_close(client->tls_context, client->tls_session);
    if (client->fd >= 0)
        chttpx_close(client->fd);
    free(client);
}

static int h2_client_init(chttpx_h2_client_t* client, const chttpx_h2_url_t* remote,
                          const chttpx_tls_client_config_t* tls_config)
{
    client->fd = -1;
    int result = h2_connect(remote, &client->fd);
    if (result != cHTTPX_OK)
        return result;
    if (remote->tls)
    {
        result = _chttpx_tls_client_connect(client->fd, remote->host, tls_config, &client->tls_context, &client->tls_session);
        if (result != cHTTPX_OK)
            return result;
    }

    nghttp2_session_callbacks* callbacks = NULL;
    if (nghttp2_session_callbacks_new(&callbacks) != 0)
    {
        return cHTTPX_ERR_MEMORY;
    }

    nghttp2_session_callbacks_set_send_callback(callbacks, h2_client_send);
    nghttp2_session_callbacks_set_on_header_callback(callbacks, h2_client_header);
    nghttp2_session_callbacks_set_on_data_chunk_recv_callback(callbacks, h2_client_data);
    nghttp2_session_callbacks_set_on_stream_close_callback(callbacks, h2_client_stream_close);

    if (nghttp2_session_client_new(&client->session, callbacks, client) != 0)
    {
        nghttp2_session_callbacks_del(callbacks);
        return cHTTPX_ERR_MEMORY;
    }
    nghttp2_session_callbacks_del(callbacks);

    nghttp2_settings_entry settings = {NGHTTP2_SETTINGS_ENABLE_PUSH, 0};
    if (nghttp2_submit_settings(client->session, NGHTTP2_FLAG_NONE, &settings, 1) != 0)
    {
        return cHTTPX_ERR_PROTOCOL;
    }

    return cHTTPX_OK;
}

/* One idle session per AppRemote registration, including its TLS config.
 * Checkout transfers exclusive ownership. A concurrent caller opens its own
 * connection. Discard stale sockets before sending and never replay a call. */
static chttpx_h2_client_t* h2_checkout(chttpx_h2_client_t** idle)
{
    if (!idle)
        return NULL;
    chttpx_h2_client_t* client = __atomic_exchange_n(idle, NULL, __ATOMIC_ACQ_REL);
    if (!client)
        return NULL;
    struct timespec now;
    struct pollfd fd = {.fd = client->fd, .events = POLLIN};
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 || now.tv_sec - client->idle_since >= 10 || poll(&fd, 1, 0) != 0)
    {
        _chttpx_http2_client_free(client);
        return NULL;
    }
    return client;
}

static int h2_call(chttpx_h2_client_t** idle, chttpx_request_t* source, const char* base_url, const chttpx_tls_client_config_t* tls_config,
                       const char* method, const char* path, const void* body, size_t body_size, const char* content_type,
                       FILE* upload, bool remote_call, chttpx_response_t* res)
{
    if (!source || !base_url || !method || !path || !res || (body_size && !body && !upload))
        return cHTTPX_ERR_INVALID_ARGUMENT;

    if (upload && fseek(upload, 0, SEEK_SET) != 0)
        return cHTTPX_ERR_IO;
    chttpx_h2_url_t remote;
    if (!h2_parse_url(base_url, &remote))
        return cHTTPX_ERR_PROTOCOL;

    int result = cHTTPX_OK;
    chttpx_h2_client_t* client = h2_checkout(idle);
    if (!client)
    {
        client = calloc(1, sizeof(*client));
        if (!client)
            return cHTTPX_ERR_MEMORY;
        result = h2_client_init(client, &remote, tls_config);
        if (result != cHTTPX_OK)
            goto done;
    }
    client->done = false;
    client->stream_error = 0;
    client->status = 0;
    client->content_type[0] = '\0';
    client->body_size = client->body_capacity = 0;

    char full_path[CHTTPX_MAX_PATH];
    if (remote.base_path[0] && strcmp(remote.base_path, "/") != 0)
    {
        int n = snprintf(full_path, sizeof(full_path), "%s%s%s",
                         remote.base_path,
                         remote.base_path[strlen(remote.base_path) - 1] == '/' || path[0] == '/' ? "" : "/",
                         path);
        if (n < 0 || (size_t)n >= sizeof(full_path))
        {
            result = cHTTPX_ERR_LIMIT;
            goto done;
        }
    }
    else
        snprintf(full_path, sizeof(full_path), "%s", path);

    char authority[CHTTPX_H2_MAX_AUTHORITY + 24];
    bool default_port = (remote.tls && strcmp(remote.port, "443") == 0) || (!remote.tls && strcmp(remote.port, "80") == 0);
    if (default_port)
        snprintf(authority, sizeof(authority), "%s", remote.host);
    else
        snprintf(authority, sizeof(authority), "%s:%s", remote.host, remote.port);

    char content_length[32];
    snprintf(content_length, sizeof(content_length), "%zu", body_size);

    const char* selected_content_type = content_type && *content_type ? content_type
        : (source->content_type[0] ? source->content_type : cHTTPX_CTYPE_JSON);

    nghttp2_nv headers[MAX_HEADERS + 8];
    char lowercase_names[MAX_HEADERS][MAX_HEADER_NAME];
    size_t count = 0;
    headers[count++] = h2_nv(":method", method);
    headers[count++] = h2_nv(":scheme", remote.tls ? "https" : "http");
    headers[count++] = h2_nv(":authority", authority);
    headers[count++] = h2_nv(":path", full_path);
    headers[count++] = h2_nv("content-type", selected_content_type);
    headers[count++] = h2_nv("content-length", content_length);

    /* AppRemote calls cross a service boundary. Only forward representation
     * preferences and correlation metadata. The direct wire client accepts
     * explicit request headers for protocol tests and application clients. */
    if (source->request_id[0] && (remote_call || !cHTTPX_HeaderGet(source, "X-Request-ID")))
        headers[count++] = h2_nv("x-request-id", source->request_id);
    if (source->language[0] && (remote_call || !cHTTPX_HeaderGet(source, "Accept-Language")))
        headers[count++] = h2_nv("accept-language", source->language);

    size_t copied_names = 0;
    for (size_t i = 0; i < source->headers_count && count < CHTTPX_ARRAY_LEN(headers); i++)
    {
        const char* name = source->headers[i].name;
        const char* value = source->headers[i].value;
        if (remote_call && strcasecmp(name, "accept") != 0 &&
            (source->language[0] || strcasecmp(name, "accept-language") != 0))
            continue;
        if (!name[0] || name[0] == ':' || h2_forbidden_header(name) ||
            strcasecmp(name, "host") == 0 ||
            strcasecmp(name, "content-length") == 0 ||
            strcasecmp(name, "content-type") == 0)
            continue;

        size_t name_len = strlen(name);
        if (name_len >= MAX_HEADER_NAME || copied_names >= MAX_HEADERS)
            continue;
        for (size_t j = 0; j < name_len; j++)
            lowercase_names[copied_names][j] = (char)tolower((unsigned char)name[j]);
        lowercase_names[copied_names][name_len] = '\0';
        headers[count++] = h2_nv(lowercase_names[copied_names], value);
        copied_names++;
    }

    chttpx_h2_client_body_t request_body = {
        .body = body,
        .upload = upload,
        .size = body_size,
    };
    nghttp2_data_provider provider = {
        .source = {.ptr = &request_body},
        .read_callback = h2_client_body_read,
    };

    client->stream_id = nghttp2_submit_request(client->session, NULL, headers, count, body_size ? &provider : NULL, NULL);
    if (client->stream_id < 0 || nghttp2_session_send(client->session) != 0)
    {
        result = cHTTPX_ERR_PROTOCOL;
        goto done;
    }

    memset(res, 0, sizeof(*res));
    client->response = res;
    unsigned char buffer[BUFFER_SIZE];
    while (!client->done)
    {
        int received = _chttpx_io_recv(client->fd, client->tls_session, buffer, sizeof(buffer));
        if (received <= 0)
        {
            result = received == cHTTPX_ERR_TIMEOUT ? cHTTPX_ERR_TIMEOUT : cHTTPX_ERR_IO;
            goto done;
        }

        size_t offset = 0;
        while (offset < (size_t)received)
        {
            ssize_t consumed = nghttp2_session_mem_recv(client->session, buffer + offset, (size_t)received - offset);
            if (consumed <= 0)
            {
                result = cHTTPX_ERR_PROTOCOL;
                goto done;
            }
            offset += (size_t)consumed;
        }

        if (nghttp2_session_send(client->session) != 0)
        {
            result = cHTTPX_ERR_IO;
            goto done;
        }
    }

    if (client->stream_error || client->status < 100 || client->status > 599)
    {
        result = cHTTPX_ERR_PROTOCOL;
        goto done;
    }

    res->status = client->status;
    res->content_type = h2_stable_content_type(client->content_type);
    if (client->body_size)
    {
        res->body = client->body;
        res->body_size = client->body_size;
        res->body_ownership = cHTTPX_BODY_OWNED;
        client->body = NULL;
    }
    else
    {
        free(client->body);
        client->body = NULL;
    }
    client->response = NULL;

    struct timespec now;
    if (idle && nghttp2_session_check_request_allowed(client->session) &&
        nghttp2_session_want_read(client->session) && !nghttp2_session_want_write(client->session) &&
        clock_gettime(CLOCK_MONOTONIC, &now) == 0)
    {
        client->idle_since = now.tv_sec;
        client = __atomic_exchange_n(idle, client, __ATOMIC_ACQ_REL);
    }

done:
    if (result != cHTTPX_OK && client->response)
        memset(res, 0, sizeof(*res));
    _chttpx_http2_client_free(client);
    return result;
}

int _chttpx_http2_call(chttpx_request_t* source, const char* base_url, const chttpx_tls_client_config_t* tls_config,
                       const char* method, const char* path, const void* body, size_t body_size, const char* content_type,
                       chttpx_response_t* res)
{
    return h2_call(NULL, source, base_url, tls_config, method, path, body, body_size, content_type, NULL, false, res);
}

int _chttpx_http2_call_cached(chttpx_h2_client_t** idle, chttpx_request_t* source, const char* base_url, const chttpx_tls_client_config_t* tls_config,
                       const char* method, const char* path, const void* body, size_t body_size, const char* content_type,
                       FILE* upload, chttpx_response_t* res)
{
    return h2_call(idle, source, base_url, tls_config, method, path, body, body_size, content_type, upload, true, res);
}
