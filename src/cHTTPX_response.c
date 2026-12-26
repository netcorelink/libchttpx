/*
 * Copyright (c) 2026 netcorelink
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to
 * deal in the Software without restriction, including without limitation the
 * rights to use, copy, modify, merge, publish, distribute, sublicense, and/or
 * sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in
 * all copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING
 * FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS
 * IN THE SOFTWARE.
 */

#include "cHTTPX_internal.h"
#include "cHTTPX_response.h"

#include "cHTTPX_inet.h"
#include "internal_logger.h"
#include "cHTTPX_body.h"
#include "cHTTPX_http.h"
#include "cHTTPX_serv.h"
#include "cHTTPX_media.h"
#include "cHTTPX_headers.h"
#include "cHTTPX_cookies.h"
#include "cHTTPX_queries.h"
#include "cHTTPX_crosspltm.h"
#include "cHTTPX_tls.h"
#include "cHTTPX_http2.h"
#include "cHTTPX_metrics.h"

#include <errno.h>
#include <stdarg.h>
#include <ctype.h>
#include <limits.h>
#include <fcntl.h>
#include <sys/stat.h>

#define CHTTPX_FILE_STREAM_CHUNK 65536

int cHTTPX_SendAll(chttpx_socket_t fd, const void* data, size_t size)
{
    return _chttpx_io_send_all(fd, NULL, data, size);
}

const char* cHTTPX_StatusReason(uint16_t status)
{
    switch (status)
    {
    case 100:
        return "Continue";
    case 101:
        return "Switching Protocols";
    case 102:
        return "Processing";
    case 103:
        return "Early Hints";
    case 200:
        return "OK";
    case 201:
        return "Created";
    case 202:
        return "Accepted";
    case 203:
        return "Non-Authoritative Information";
    case 204:
        return "No Content";
    case 205:
        return "Reset Content";
    case 206:
        return "Partial Content";
    case 207:
        return "Multi-Status";
    case 208:
        return "Already Reported";
    case 226:
        return "IM Used";
    case 300:
        return "Multiple Choices";
    case 301:
        return "Moved Permanently";
    case 302:
        return "Found";
    case 303:
        return "See Other";
    case 304:
        return "Not Modified";
    case 305:
        return "Use Proxy";
    case 306:
        return "Unused";
    case 307:
        return "Temporary Redirect";
    case 308:
        return "Permanent Redirect";
    case 400:
        return "Bad Request";
    case 401:
        return "Unauthorized";
    case 402:
        return "Payment Required";
    case 403:
        return "Forbidden";
    case 404:
        return "Not Found";
    case 405:
        return "Method Not Allowed";
    case 406:
        return "Not Acceptable";
    case 407:
        return "Proxy Authentication Required";
    case 408:
        return "Request Timeout";
    case 409:
        return "Conflict";
    case 410:
        return "Gone";
    case 411:
        return "Length Required";
    case 412:
        return "Precondition Failed";
    case 413:
        return "Payload Too Large";
    case 414:
        return "URI Too Long";
    case 415:
        return "Unsupported Media Type";
    case 416:
        return "Range Not Satisfiable";
    case 417:
        return "Expectation Failed";
    case 418:
        return "I'm a Teapot";
    case 419:
        return "Authentication Timeout";
    case 421:
        return "Misdirected Request";
    case 422:
        return "Unprocessable Entity";
    case 423:
        return "Locked";
    case 424:
        return "Failed Dependency";
    case 425:
        return "Too Early";
    case 426:
        return "Upgrade Required";
    case 428:
        return "Precondition Required";
    case 429:
        return "Too Many Requests";
    case 431:
        return "Request Header Fields Too Large";
    case 449:
        return "Retry With";
    case 451:
        return "Unavailable For Legal Reasons";
    case 499:
        return "Client Closed Request";
    case 500:
        return "Internal Server Error";
    case 501:
        return "Not Implemented";
    case 502:
        return "Bad Gateway";
    case 503:
        return "Service Unavailable";
    case 504:
        return "Gateway Timeout";
    case 505:
        return "HTTP Version Not Supported";
    case 506:
        return "Variant Also Negotiates";
    case 507:
        return "Insufficient Storage";
    case 508:
        return "Loop Detected";
    case 509:
        return "Bandwidth Limit Exceeded";
    case 510:
        return "Not Extended";
    case 511:
        return "Network Authentication Required";
    case 520:
        return "Unknown Error";
    case 521:
        return "Web Server Is Down";
    case 522:
        return "Connection Timed Out";
    case 523:
        return "Origin Is Unreachable";
    case 524:
        return "A Timeout Occurred";
    case 525:
        return "SSL Handshake Failed";
    case 526:
        return "Invalid SSL Certificate";
    default:
        return "Unknown Status";
    }
}

chttpx_response_t cHTTPX_ResJson(uint16_t status, const char* fmt, ...);

/**
 * Match route.
 *
 * @param template Parameter `template`.
 * @param path Parameter `path`.
 * @param params Parameter `params`.
 * @param param_count Parameter `param_count`.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int match_route(const char* template, const char* path, chttpx_param_t* params, int* param_count)
{
    int count = 0;
    const char* t = template;
    const char* p = path;

    while (*t && *p)
    {
        if (*t == '{')
        {
            const char* t_end = strchr(t, '}');
            if (!t_end)
                return 0;

            if (count >= MAX_PARAMS)
                return 0;

            size_t name_len = t_end - t - 1;
            if (name_len == 0 || name_len >= MAX_PARAM_NAME)
                return 0;
            strncpy(params[count].name, t + 1, name_len);
            params[count].name[name_len] = 0;

            const char* slash = strchr(p, '/');

            size_t val_len = slash ? (size_t)(slash - p) : strlen(p);

            if (val_len >= MAX_PARAM_VALUE)
                val_len = MAX_PARAM_VALUE - 1;
            strncpy(params[count].value, p, val_len);
            params[count].value[val_len] = 0;

            count++;
            t = t_end + 1;
            p += val_len;
        }
        else
        {
            if (*t != *p)
                return 0;
            t++;
            p++;
        }
    }

    if (*t || *p)
        return 0;
    *param_count = count;

    return 1;
}

static size_t route_bucket(const char* method, const char* path, size_t count)
{
    uint32_t hash = 2166136261U;
    for (; *method; ++method)
        hash = (hash ^ (unsigned char)*method) * 16777619U;
    for (; *path; ++path)
        hash = (hash ^ (unsigned char)*path) * 16777619U;
    return hash % count;
}

void _chttpx_index_routes(chttpx_serv_t* server)
{
    size_t n = server->routes_count;
    if (n < 16 || n > (SIZE_MAX / sizeof(size_t) - 2) / 2)
        return;
    chttpx_route_index_t** slot = _chttpx_runtime_routes(server);
    if (!slot || *slot)
        return;
    chttpx_route_index_t* index = calloc(1, sizeof(*index) + (2 * n + 1) * sizeof(size_t));
    if (!index)
        return;
    index->count = n;
    for (size_t i = n; i > 0; --i)
    {
        chttpx_route_t* route = server->routes[i - 1];
        if (!route)
            continue;
        size_t bucket = strchr(route->path, '{') ? n : route_bucket(route->method, route->path, n);
        index->slots[n + i] = index->slots[bucket];
        index->slots[bucket] = i;
    }
    *slot = index;
}

/**
 * Find a registered route by HTTP method and path.
 * @param req  Pointer to the current HTTP request structure.
 * @return Pointer to the matching chttpx_route_t if found, NULL otherwise.
 */
static chttpx_route_t* find_route(chttpx_request_t* req)
{
    chttpx_serv_t* server = req ? req->_server : NULL;
    if (!server || !server->initialized)
        return NULL;

    size_t n = server->routes_count;
    chttpx_route_index_t** slot = n >= 16 ? _chttpx_runtime_routes(server) : NULL;
    const chttpx_route_index_t* index = slot ? *slot : NULL;
    if (index && index->count == n)
    {
        const size_t* slots = index->slots;
        size_t exact = slots[route_bucket(req->method, req->path, n)];
        while (exact)
        {
            chttpx_route_t* route = server->routes[exact - 1];
            if (!strcmp(route->method, req->method) && !strcmp(route->path, req->path))
                break;
            exact = slots[n + exact];
        }
        /* An earlier template must still win over a literal or duplicate. */
        for (size_t i = slots[n]; i && (!exact || i < exact); i = slots[n + i])
        {
            chttpx_route_t* route = server->routes[i - 1];
            int count = 0;
            if (!strcmp(route->method, req->method) && match_route(route->path, req->path, req->params, &count))
            {
                req->params_count = count;
                return route;
            }
        }
        req->params_count = 0;
        return exact ? server->routes[exact - 1] : NULL;
    }

    for (size_t i = 0; i < server->routes_count; i++)
    {
        chttpx_route_t* registered = server->routes[i];
        if (!registered || strcmp(registered->method, req->method) != 0)
            continue;

        int count = 0;
        if (match_route(registered->path, req->path, req->params, &count))
        {
            req->params_count = count;
            return registered;
        }
    }

    return NULL;
}

/**
 * Set client timeout.
 *
 * @param server HTTP server instance.
 * @param client_fd Parameter `client_fd`.
 */
static void set_client_timeout(chttpx_serv_t* server, chttpx_socket_t client_fd)
{
    if (!server)
        return;

    struct timeval tv;
    tv.tv_usec = 0;

    tv.tv_sec = server->read_timeout_sec;
    setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    tv.tv_sec = server->write_timeout_sec;
    setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
}

/**
 * Find an allowed CORS origin in the sorted server origin table.
 *
 * @param server HTTP server containing the immutable CORS configuration.
 * @param req_origin Origin header value supplied by the client.
 * @return Borrowed configured origin string or NULL when it is not allowed.
 */
const char* _chttpx_allowed_origin(chttpx_serv_t* server, const char* req_origin)
{
    if (!server || !server->cors.enabled || !req_origin)
        return NULL;

    size_t left = 0;
    size_t right = server->cors.origins_count;
    while (left < right)
    {
        size_t middle = left + (right - left) / 2;
        int order = strcmp(server->cors.origins[middle], req_origin);
        if (order == 0)
            return server->cors.origins[middle];
        if (order < 0)
            left = middle + 1;
        else
            right = middle;
    }

    return NULL;
}

/**
 * Append response header.
 *
 * @param buffer Parameter `buffer`.
 * @param capacity Parameter `capacity`.
 * @param length Parameter `length`.
 * @param format Parameter `format`.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int append_response_header(char* buffer, size_t capacity, size_t* length, const char* format, ...)
{
    if (*length >= capacity)
        return 0;
    va_list args;
    va_start(args, format);
    int written = vsnprintf(buffer + *length, capacity - *length, format, args);
    va_end(args);
    if (written < 0 || (size_t)written >= capacity - *length)
        return 0;
    *length += (size_t)written;
    return 1;
}

/* Connection options may occur on multiple lines or in a comma-separated list. */
static bool wants_close(const chttpx_header_t* fields, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (strcasecmp(fields[i].name, "Connection"))
            continue;

        const char* token = fields[i].value;
        while (*token)
        {
            token += strspn(token, ", \t");
            size_t length = strcspn(token, ", \t");
            if ((length == 5 && !strncasecmp(token, "close", 5)) ||
                (length == 7 && !strncasecmp(token, "upgrade", 7)))
                return true;

            token += length;
        }
    }

    return false;
}

/* The transport owns framing. Never send a second, conflicting length or
 * connection policy alongside the one used by the event loop. */
static bool framing_header(const char* name)
{
    return !strcasecmp(name, "Connection") ||
           !strcasecmp(name, "Content-Length") ||
           !strcasecmp(name, "Transfer-Encoding");
}

static int build_response_buffer(chttpx_request_t* req, chttpx_response_t* res, chttpx_output_t* output)
{
    chttpx_serv_t* server = req->_server;
    bool http11 = !strcmp(req->protocol, "HTTP/1.1");
    bool no_body = res->status < 200 || res->status == 204 || res->status == 304;
    bool head = req->method && !strcmp(req->method, "HEAD");
    bool send_body = !head && !no_body;

    if (!http11 || res->status < 200 || wants_close(res->headers, res->headers_count))
        output->keep_alive = false;

    size_t capacity = 1024;
    for (size_t i = 0; i < res->headers_count; i++)
    {
        size_t name_size = strlen(res->headers[i].name);
        size_t value_size = strlen(res->headers[i].value);
        if (capacity > SIZE_MAX - name_size - value_size - 4)
            return cHTTPX_ERR_LIMIT;
        capacity += name_size + value_size + 4;
    }

    if (server && server->cors.enabled)
    {
        size_t methods_size = server->cors.methods ? strlen(server->cors.methods) : 0;
        size_t headers_size = server->cors.headers ? strlen(server->cors.headers) : 0;
        if (capacity > SIZE_MAX - methods_size - headers_size - MAX_HEADER_VALUE - 512)
            return cHTTPX_ERR_LIMIT;
        capacity += methods_size + headers_size + MAX_HEADER_VALUE + 512;
    }

    size_t payload_size = send_body && !res->_file_stream ? res->body_size : 0;
    bool transfer_body = payload_size && !output->standalone &&
                         res->body_ownership == cHTTPX_BODY_OWNED &&
                         (!req->_tls_session || payload_size > 1024);

    if (payload_size > SIZE_MAX - capacity || (payload_size && !res->body))
        return cHTTPX_ERR_LIMIT;

    size_t required = capacity + (transfer_body ? 0 : payload_size);
    if (output->capacity < required)
    {
        char* buffer = realloc(output->data, required);
        if (!buffer)
            return cHTTPX_ERR_MEMORY;

        output->data = buffer;
        output->capacity = required;
    }

    char* header = output->data;
    size_t length = 0;
    const char* allowed_origin = server && server->cors.enabled ? _chttpx_allowed_origin(server, cHTTPX_HeaderGet(req, "Origin")) : NULL;
    const char* protocol = http11 ? "HTTP/1.1" : (!strcmp(req->protocol, "HTTP/1.0") ? "HTTP/1.0" : "HTTP/2");
    uint64_t content_length = res->_file_stream ? res->_file_size : (uint64_t)res->body_size;

    if (!append_response_header(header, capacity, &length, "%s %d %s\r\nContent-Type: %s\r\n",
                                protocol, res->status, cHTTPX_StatusReason((uint16_t)res->status),
                                res->content_type ? res->content_type : cHTTPX_CTYPE_OCTET))
        return cHTTPX_ERR_LIMIT;

    if (!no_body && !append_response_header(header, capacity, &length, "Content-Length: %llu\r\n",
                                             (unsigned long long)content_length))
        return cHTTPX_ERR_LIMIT;

    if (http11 && !output->keep_alive && !append_response_header(header, capacity, &length, "Connection: close\r\n"))
        return cHTTPX_ERR_LIMIT;

    if (!res->_file_stream && (!res->body_size || res->body) &&
        !append_response_header(header, capacity, &length, "Etag: \"%llx\"\r\n",
                                (unsigned long long)_chttpx_etag_hash(res->body, res->body_size)))
        return cHTTPX_ERR_LIMIT;

    if (allowed_origin)
    {
        if (!append_response_header(header, capacity, &length,
                                    "Access-Control-Allow-Origin: %s\r\n"
                                    "Access-Control-Allow-Methods: %s\r\n"
                                    "Access-Control-Allow-Headers: %s\r\n"
                                    "Access-Control-Allow-Credentials: true\r\n",
                                    allowed_origin, server->cors.methods, server->cors.headers))
            return cHTTPX_ERR_LIMIT;
    }

    if (req->request_id[0] && !append_response_header(header, capacity, &length, "X-Request-ID: %s\r\n", req->request_id))
        return cHTTPX_ERR_LIMIT;

    for (size_t i = 0; i < res->headers_count; i++)
    {
        const chttpx_header_t* field = &res->headers[i];
        if (framing_header(field->name))
            continue;

        if (!append_response_header(header, capacity, &length, "%s: %s\r\n", field->name, field->value))
            return cHTTPX_ERR_LIMIT;
    }

    if (!append_response_header(header, capacity, &length, "\r\n"))
        return cHTTPX_ERR_LIMIT;

    output->size = length;
    if (transfer_body)
    {
        output->body = res->body;
        output->body_size = payload_size;
        res->body_ownership = cHTTPX_BODY_BORROWED;
    }
    else if (payload_size)
    {
        memcpy(header + length, res->body, payload_size);
        output->size += payload_size;
    }
    else if (send_body && res->_file_stream && res->_file_size && !output->standalone)
    {
        output->file = res->_file_stream;
        output->remaining = res->_file_size;
        res->_file_stream = NULL;
    }

    return cHTTPX_OK;
}

/* Handle browser CORS preflight without hijacking ordinary OPTIONS routes. */
/**
 * Build cors preflight.
 *
 * @param req Current HTTP request.
 * @param response HTTP response.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int build_cors_preflight(chttpx_request_t* req, chttpx_response_t* res)
{
    chttpx_serv_t* server = req ? req->_server : NULL;
    if (!req || !res || !server || !server->cors.enabled || strcasecmp(req->method, cHTTPX_MethodOptions) != 0)
        return 0;
    if (!cHTTPX_HeaderGet(req, "Origin") || !cHTTPX_HeaderGet(req, "Access-Control-Request-Method"))
        return 0;
    *res = (chttpx_response_t){.status = cHTTPX_StatusNoContent, .content_type = cHTTPX_CTYPE_TEXT, .body = NULL, .body_size = 0};
    return 1;
}

/**
 * Valid request id.
 *
 * @param value Parameter `value`.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int valid_request_id(const char* value)
{
    if (!value || !*value || strlen(value) > 64)
        return 0;
    for (const unsigned char* p = (const unsigned char*)value; *p; p++)
    {
        if (!isalnum(*p) && *p != '-' && *p != '_' && *p != '.' && *p != ':')
            return 0;
    }
    return 1;
}

/**
 * Set request id.
 *
 * @param req Current HTTP request.
 */
static void set_request_id(chttpx_request_t* req, const char* supplied)
{
    chttpx_serv_t* server = req ? req->_server : NULL;
    if (!server || !server->request_id_enabled)
        return;
    if (valid_request_id(supplied))
    {
        snprintf(req->request_id, sizeof(req->request_id), "%s", supplied);
        return;
    }
    static unsigned long long counter = 0;
    unsigned long long sequence = __atomic_add_fetch(&counter, 1, __ATOMIC_SEQ_CST);
    struct timespec now = {0};
    clock_gettime(CLOCK_REALTIME, &now);
    snprintf(req->request_id, sizeof(req->request_id), "%08llx-%08llx-%08llx", (unsigned long long)now.tv_sec, (unsigned long long)now.tv_nsec,
             sequence);
}

/**
 * Language allowed.
 *
 * @param server HTTP server instance.
 * @param language Parameter `language`.
 * @return Non-zero on success, 0 on failure, or a negative error code.
 */
static int language_allowed(chttpx_serv_t* server, const char* language)
{
    if (!server || !language || !*language)
        return 0;
    if (server->languages_count == 0)
        return server->default_language && strcasecmp(language, server->default_language) == 0;
    for (size_t i = 0; i < server->languages_count; i++)
    {
        if (server->languages[i] && strcasecmp(language, server->languages[i]) == 0)
            return 1;
    }
    return 0;
}

/**
 * Set request language.
 *
 * @param req Current HTTP request.
 */
static void set_request_language(chttpx_request_t* req, const char* header)
{
    chttpx_serv_t* server = req ? req->_server : NULL;
    snprintf(req->language, sizeof(req->language), "%s", server && server->default_language ? server->default_language : "en");
    if (!header)
        return;

    double best_quality = -1.0;
    const char* cursor = header;
    while (*cursor)
    {
        while (*cursor == ' ' || *cursor == ',')
            cursor++;
        const char* end = strchr(cursor, ',');
        size_t length = end ? (size_t)(end - cursor) : strlen(cursor);
        char item[128];
        if (length >= sizeof(item))
            length = sizeof(item) - 1;
        memcpy(item, cursor, length);
        item[length] = '\0';

        double quality = 1.0;
        char* semicolon = strchr(item, ';');
        if (semicolon)
        {
            *semicolon++ = '\0';
            while (*semicolon == ' ')
                semicolon++;
            if (strncmp(semicolon, "q=", 2) == 0)
                quality = strtod(semicolon + 2, NULL);
        }
        char* tail = item + strlen(item);
        while (tail > item && isspace((unsigned char)tail[-1]))
            *--tail = '\0';
        char* dash = strchr(item, '-');
        if (dash)
            *dash = '\0';
        if (quality > best_quality && language_allowed(server, item))
        {
            size_t bytes = strnlen(item, sizeof(req->language) - 1);
            memcpy(req->language, item, bytes);
            req->language[bytes] = '\0';
            best_quality = quality;
        }
        if (!end)
            break;
        cursor = end + 1;
    }
}

/**
 * Close prefetched stream.
 *
 * @param resource Parameter `resource`.
 */
static void close_prefetched_stream(void* resource)
{
    if (resource)
        fclose((FILE*)resource);
}

/**
 * Free request object.
 *
 * @param req Current HTTP request.
 */
static void free_request(chttpx_request_t* req, bool owns_body, bool owns_line)
{
    if (!req)
        return;

    cHTTPX_RequestCleanup(req);
    chttpx_free_req_cookie(req);

    if (owns_line)
    {
        free(req->method);
        free(req->path);
    }

    if (owns_body)
        free(req->body);

    free(req->query);
    free(req);
}

void _chttpx_free_request(chttpx_request_t* req, bool owns_body)
{
    free_request(req, owns_body, true);
}

/* Runtime headers remain private to this request until all cleanup callbacks
 * have run. The standalone adapter also accepts buffers reused by its caller. */
static int parse_request_line(chttpx_request_t* req, char* headers, size_t size, bool standalone)
{
    char* end = chttpx_memmem(headers, size, "\r\n", 2);
    if (!end)
        return cHTTPX_StatusBadRequest;

    char* first = memchr(headers, ' ', (size_t)(end - headers));
    if (!first || first == headers || first - headers >= 16)
        return cHTTPX_StatusBadRequest;

    char* path = first + 1;
    char* second = memchr(path, ' ', (size_t)(end - path));
    if (!second || second == path || second - path >= CHTTPX_MAX_PATH)
        return cHTTPX_StatusBadRequest;

    char* version = second + 1;
    size_t version_length = (size_t)(end - version);
    if (!version_length || version_length >= sizeof(req->protocol))
        return cHTTPX_StatusBadRequest;

    for (char* p = headers; p < end; ++p)
    {
        if (p != first && p != second && ((unsigned char)*p <= ' ' || *p == 0x7f))
            return cHTTPX_StatusBadRequest;
    }

    if (!standalone && (version_length != 8 || memcmp(version, "HTTP/1.", 7) ||
                        (version[7] != '1' && version[7] != '0')))
        return cHTTPX_StatusBadRequest;

    memcpy(req->protocol, version, version_length);
    req->protocol[version_length] = '\0';

    /* Standalone callers may reuse their input. The request allocation
     * includes enough space for its private method and path in that case. */
    char* line = standalone ? (char*)(req + 1) : headers;
    if (standalone)
        memcpy(line, headers, (size_t)(second - headers));

    line[first - headers] = '\0';
    line[second - headers] = '\0';
    req->method = line;
    req->path = line + (path - headers);

    return 0;
}

static chttpx_request_t* parse_prefetched_request(chttpx_serv_t* server, chttpx_socket_t client_fd,
                                                  void* tls_session, char* headers, size_t header_size,
                                                  unsigned char* body, size_t body_size, FILE* body_stream,
                                                  size_t content_length, const char* client_ip, bool standalone)
{
    size_t max_line = CHTTPX_MAX_PATH + 16;
    size_t extra = standalone ? (header_size < max_line ? header_size : max_line) : 0;
    chttpx_request_t* req = calloc(1, sizeof(*req) + extra);
    if (!req)
    {
        free(body);
        if (body_stream)
            fclose(body_stream);
        return NULL;
    }

    strcpy(req->protocol, "HTTP/1.1");
    req->body = body;
    req->body_size = body_size;
    req->content_length = content_length;
    req->client_fd = client_fd;
    req->_server = server;
    req->_tls_session = tls_session;

    if (body_stream)
    {
        if (cHTTPX_Defer(req, body_stream, close_prefetched_stream) != 0)
        {
            fclose(body_stream);
            req->_parse_status = cHTTPX_StatusInternalServerError;
            return req;
        }
        req->_multipart_stream = body_stream;
    }

    req->_parse_status = parse_request_line(req, headers, header_size, standalone);
    if (req->_parse_status)
        return req;

    if (client_ip)
        snprintf(req->client_ip, sizeof(req->client_ip), "%s", client_ip);

    _parse_req_headers(req, headers, header_size);
    return req;
}

/* Scan the fields once before middleware can modify them. First occurrence wins. */
void _chttpx_prepare_request(chttpx_request_t* req)
{
    const char *type = NULL, *agent = NULL, *id = NULL, *language = NULL;
    bool cookies = false;
    for (size_t i = 0; i < req->headers_count; ++i)
    {
        const chttpx_header_t* field = &req->headers[i];
        switch (tolower((unsigned char)field->name[0]))
        {
        case 'c':
            if (!type && !strcasecmp(field->name, "Content-Type"))
                type = field->value;
            else if (!strcasecmp(field->name, "Cookie"))
                cookies = true;
            break;
        case 'u':
            if (!agent && !strcasecmp(field->name, "User-Agent"))
                agent = field->value;
            break;
        case 'x':
            if (!id && !strcasecmp(field->name, "X-Request-ID"))
                id = field->value;
            break;
        case 'a':
            if (!language && !strcasecmp(field->name, "Accept-Language"))
                language = field->value;
            break;
        }
    }
    if (cookies)
        _parse_req_cookies(req);
    if (req->_parse_status)
        return;

    if (type)
        snprintf(req->content_type, sizeof(req->content_type), "%s", type);
    if (agent)
        snprintf(req->user_agent, sizeof(req->user_agent), "%s", agent);
    set_request_id(req, id);
    set_request_language(req, language);

    char* query = strchr(req->path, '?');
    if (query)
    {
        *query = '\0';
        _chttpx_query_inplace(req, query + 1);
    }
}

int _chttpx_dispatch(chttpx_serv_t* server, chttpx_request_t* req, chttpx_response_t* res)
{
    if (!server || !server->initialized || !req || !res || !req->method || !req->path)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    req->_server = server;

    struct timespec request_start;
    clock_gettime(CLOCK_MONOTONIC, &request_start);
    _chttpx_metrics_request_begin(server, req->_multipart_stream ? req->content_length : req->body_size);

    chttpx_route_t* route = find_route(req);
    memset(res, 0, sizeof(*res));
    res->start_ts = request_start;

    if (route)
    {
        for (size_t i = 0; i < server->middleware.middleware_count; i++)
        {
            if (!server->middleware.middlewares[i](req, res))
                goto after_route_middlewares;
        }

        if (route->has_upload_policy && req->files_count > 0)
        {
            for (size_t file_index = 0; file_index < req->files_count; file_index++)
            {
                const chttpx_file_t* file = &req->files[file_index];
                if (route->upload_policy.max_size && file->size > route->upload_policy.max_size)
                {
                    *res = cHTTPX_ResError(cHTTPX_StatusPayloadTooLarge, "upload is too large");
                    goto after_route_middlewares;
                }

                if (route->upload_policy.allowed_types_count > 0)
                {
                    bool allowed = false;
                    for (size_t type_index = 0; type_index < route->upload_policy.allowed_types_count; type_index++)
                    {
                        if (cHTTPX_MimeMatch(file->content_type, route->upload_policy.allowed_types[type_index]))
                        {
                            allowed = true;
                            break;
                        }
                    }

                    if (!allowed)
                    {
                        *res = cHTTPX_ResError(cHTTPX_StatusUnsupportedMediaType, "unsupported upload media type");
                        goto after_route_middlewares;
                    }
                }
            }
        }

        for (size_t i = 0; i < route->middleware_count; i++)
        {
            if (!route->middlewares[i](req, res))
                goto after_route_middlewares;
        }

        route->handler(req, res);

    after_route_middlewares:
        for (size_t i = route->after_middleware_count; i > 0; i--)
            route->after_middlewares[i - 1](req, res);

        if (route->compression_disabled)
            res->compression_disabled = true;
    }
    else
    {
        *res = cHTTPX_ResJson(cHTTPX_StatusNotFound, "{\"error\": \"not found\"}");
    }

    for (size_t i = server->middleware.after_middleware_count; i > 0; i--)
        server->middleware.after_middlewares[i - 1](req, res);

    if (res->status < 100 || res->status > 599)
    {
        cHTTPX_ResponseCleanup(res);
        *res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "handler did not produce a valid response");
    }

    res->start_ts = request_start;
    clock_gettime(CLOCK_MONOTONIC, &res->end_ts);

    double duration_seconds =
        (double)(res->end_ts.tv_sec - request_start.tv_sec) +
        (double)(res->end_ts.tv_nsec - request_start.tv_nsec) / 1000000000.0;

    _chttpx_metrics_request_end(server,
                                route ? route->method : req->method,
                                route ? route->path : NULL,
                                res->status,
                                res->body_size,
                                duration_seconds);

    postmiddleware_logging_write(req, res);
    return cHTTPX_OK;
}

static int stream_file_response(chttpx_request_t* req, chttpx_response_t* res)
{
    if (!req || !res || !res->_file_stream)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    FILE* file = (FILE*)res->_file_stream;
    unsigned char buffer[CHTTPX_FILE_STREAM_CHUNK];

    if (req->_stream_transport.open)
    {
        int result = req->_stream_transport.open(req->_stream_transport.context, res);
        if (result != cHTTPX_OK)
            return result;

        res->_streaming_response = true;
        for (;;)
        {
            size_t read_size = fread(buffer, 1, sizeof(buffer), file);
            if (read_size)
            {
                result = req->_stream_transport.write(req->_stream_transport.context, buffer, read_size);
                if (result != cHTTPX_OK)
                {
                    if (req->_stream_transport.close)
                        req->_stream_transport.close(req->_stream_transport.context);
                    return result;
                }
            }

            if (read_size < sizeof(buffer))
            {
                if (ferror(file))
                {
                    if (req->_stream_transport.close)
                        req->_stream_transport.close(req->_stream_transport.context);
                    return cHTTPX_ERR_IO;
                }
                break;
            }
        }

        return req->_stream_transport.close
                   ? req->_stream_transport.close(req->_stream_transport.context)
                   : cHTTPX_OK;
    }

    int flags = fcntl(req->client_fd, F_GETFL, 0);
    if (flags < 0 || fcntl(req->client_fd, F_SETFL, flags & ~O_NONBLOCK) != 0)
        return cHTTPX_ERR_IO;
    set_client_timeout(req->_server, req->client_fd);

    chttpx_output_t output = {.standalone = true};
    int result = build_response_buffer(req, res, &output);
    if (result == cHTTPX_OK)
        result = _chttpx_io_send_all(req->client_fd, req->_tls_session, output.data, output.size);

    free(output.data);
    if (result != cHTTPX_OK || (req->method && !strcmp(req->method, "HEAD")))
        return result;

    for (;;)
    {
        size_t read_size = fread(buffer, 1, sizeof(buffer), file);
        if (read_size)
        {
            result = _chttpx_io_send_all(req->client_fd, req->_tls_session, buffer, read_size);
            if (result != cHTTPX_OK)
                return result;
        }

        if (read_size < sizeof(buffer))
        {
            if (ferror(file))
                return cHTTPX_ERR_IO;
            break;
        }
    }

    return cHTTPX_OK;
}

int _chttpx_execute_prefetched(chttpx_serv_t* server, chttpx_socket_t client_fd, void* tls_session,
                               char* headers, size_t header_size, unsigned char* body, size_t body_size,
                               FILE* body_stream, size_t content_length, const chttpx_stream_transport_t* stream_transport,
                               char** output, size_t* output_size)
{
    return _chttpx_execute_http1(server, client_fd, tls_session, headers, header_size, body, body_size, body_stream,
                                 content_length, stream_transport, output, output_size, cHTTPX_ClientInetIP(client_fd), NULL);
}

int _chttpx_execute_http1(chttpx_serv_t* server, chttpx_socket_t client_fd, void* tls_session,
                          char* headers, size_t header_size, unsigned char* body, size_t body_size,
                          FILE* body_stream, size_t content_length, const chttpx_stream_transport_t* stream_transport,
                          char** output, size_t* output_size, const char* client_ip, char* upload_path)
{
    if (!server || !headers || !output || !output_size)
    {
        free(body);
        if (body_stream)
            fclose(body_stream);
        return cHTTPX_ERR_INVALID_ARGUMENT;
    }

    chttpx_output_t wire = {.standalone = true};
    int result = _chttpx_serve_http1(server, client_fd, tls_session, headers, header_size,
                                    body, body_size, body_stream, content_length, stream_transport,
                                    &wire, client_ip, upload_path);
    if (result != cHTTPX_OK)
    {
        free(wire.data);
        wire.data = NULL;
        wire.size = 0;
    }

    *output = wire.data;
    *output_size = wire.size;
    return result;
}

int _chttpx_serve_http1(chttpx_serv_t* server, chttpx_socket_t fd, void* tls, char* headers, size_t size,
                         unsigned char* body, size_t body_size, FILE* stream, size_t length,
                         const chttpx_stream_transport_t* transport, chttpx_output_t* output,
                         const char* ip, char* upload_path)
{
    chttpx_request_t* req = parse_prefetched_request(server, fd, tls, headers, size, body, body_size,
                                                    stream, length, ip, output->standalone);
    if (!req)
        return cHTTPX_ERR_MEMORY;

    if (transport)
        req->_stream_transport = *transport;

    if (req->_parse_status || strcmp(req->protocol, "HTTP/1.1") || wants_close(req->headers, req->headers_count))
        output->keep_alive = false;

    return _chttpx_execute_request(req, headers, size, upload_path, NULL, output);
}

int _chttpx_execute_request(chttpx_request_t* req, char* headers, size_t header_size, char* upload_path,
                            chttpx_submit_fn submit, chttpx_output_t* output)
{
    chttpx_serv_t* server = req->_server;
    if (!req->_parse_status)
    {
        _chttpx_prepare_request(req);
        if (!req->_parse_status && req->content_length && upload_path && *upload_path)
        {
            if (!req->content_type[0])
                strcpy(req->content_type, cHTTPX_CTYPE_OCTET);
            if (_chttpx_track_raw(req, upload_path))
                *upload_path = '\0'; /* The request now owns removal of the file. */
            else
                req->_parse_status = cHTTPX_StatusInternalServerError;
        }
        else
            _parse_media(req, headers, header_size);
    }
    /* Error and preflight assign the whole response. Dispatch initializes it
     * before running any middleware or handler. */
    chttpx_response_t res;
    if (req->_parse_status)
    {
        _chttpx_metrics_parser_failure(server);
        const char* message = "invalid request";
        if (req->_parse_status == cHTTPX_StatusPayloadTooLarge)
            message = "payload too large";
        else if (req->_parse_status == cHTTPX_StatusInternalServerError)
            message = "internal server error";

        res = cHTTPX_ResError((uint16_t)req->_parse_status, message);
    }
    else if (!build_cors_preflight(req, &res))
    {
        int dispatch_result = _chttpx_dispatch(server, req, &res);
        if (dispatch_result != cHTTPX_OK)
            res = cHTTPX_ResError(cHTTPX_StatusInternalServerError, "request dispatch failed");
    }

    int result = cHTTPX_OK;
    if (output && req->_parse_status)
        output->keep_alive = false;

    if ((output && output->standalone && res._file_stream) || res._streaming_response)
    {
        if (res._file_stream)
            result = stream_file_response(req, &res);
        else if (req->_stream_transport.close)
            req->_stream_transport.close(req->_stream_transport.context);
        if (output)
        {
            output->keep_alive = false;
            output->size = SIZE_MAX;
        }
    }
    else if (submit)
        result = submit(req, &res);
    else
        result = build_response_buffer(req, &res, output);

    cHTTPX_ResponseCleanup(&res);
    /* Lines live in the connection, stream or request allocation itself.
     * Only HTTP/1.1 transfers ownership of the body to the request. */
    free_request(req, !submit, false);
    return result;
}

/**
 * Handle one accepted socket. The argument is a chttpx_client_ctx_t carrying
 * both the socket and the exact App-managed server that accepted it.
 */
void* chttpx_handle(void* arg)
{
    chttpx_client_ctx_t* context = arg;
    if (!context)
        return NULL;

    chttpx_serv_t* server = context->server;
    chttpx_socket_t client_sock = context->client_fd;
    free(context);

    if (!server || !server->initialized)
    {
        chttpx_close(client_sock);
        return NULL;
    }

    set_client_timeout(server, client_sock);

    void* tls_session = NULL;
    if (_chttpx_tls_accept(server, client_sock, &tls_session) != cHTTPX_OK)
    {
        _chttpx_metrics_connection_rejected(server);
        chttpx_close(client_sock);
        return NULL;
    }

    _chttpx_http2_serve(server, client_sock, tls_session);
    _chttpx_tls_session_close(tls_session);
    chttpx_close(client_sock);
    return NULL;
}

uint64_t _chttpx_etag_hash(const unsigned char* body, size_t body_size)
{
    uint64_t hash = 5381;
    for (size_t i = 0; i < body_size; i++)
    {
        hash = ((hash << 5) + hash) + body[i];
    }

    return hash;
}

/* Format short bodies once without constructing another full response. */
static unsigned char* response_format(const char* fmt, va_list args, size_t* length)
{
    char small[256];
    va_list measured;
    va_copy(measured, args);
    int required = vsnprintf(small, sizeof(small), fmt, measured);
    va_end(measured);
    if (required < 0)
        return NULL;
    *length = (size_t)required;
    unsigned char* body = malloc(*length + 1);
    if (!body)
        return NULL;
    if (*length < sizeof(small))
        memcpy(body, small, *length + 1);
    else if (vsnprintf((char*)body, *length + 1, fmt, args) != required)
    {
        free(body);
        return NULL;
    }
    return body;
}

chttpx_response_t cHTTPX_ResJson(uint16_t status, const char* fmt, ...)
{
    if (!fmt)
        return (chttpx_response_t){.status = status, .content_type = cHTTPX_CTYPE_JSON};
    size_t size;
    va_list args;
    va_start(args, fmt);
    unsigned char* body = response_format(fmt, args, &size);
    va_end(args);
    static const unsigned char fallback[] = "{\"error\":\"internal server error\"}";
    return (chttpx_response_t){.status = body ? status : cHTTPX_StatusInternalServerError,
                               .content_type = cHTTPX_CTYPE_JSON,
                               .body = body ? body : fallback,
                               .body_size = body ? size : sizeof(fallback) - 1,
                               .body_ownership = body ? cHTTPX_BODY_OWNED : cHTTPX_BODY_BORROWED};
}

/**
 * Creates an HTTP response with HTML content.
 *
 * This function generates a chttpx_response_t structure with the specified
 * HTTP status code and HTML body. The body is created using a printf-style
 * format string (fmt) and additional arguments. Memory for the body is
 * dynamically allocated and must be freed after sending the response.
 *
 * @param status HTTP status code (e.g., 200, 404, 500).
 * @param fmt Format string containing the HTML content (like printf).
 * @param ... Arguments corresponding to the format string.
 */
chttpx_response_t cHTTPX_ResHtml(uint16_t status, const char* fmt, ...)
{
    if (!fmt)
        return (chttpx_response_t){.status = status, .content_type = cHTTPX_CTYPE_HTML};
    size_t size;
    va_list args;
    va_start(args, fmt);
    unsigned char* body = response_format(fmt, args, &size);
    va_end(args);
    static const unsigned char fallback[] = "<h1>Internal Server Error</h1>";
    return (chttpx_response_t){.status = body ? status : cHTTPX_StatusInternalServerError,
                               .content_type = cHTTPX_CTYPE_HTML,
                               .body = body ? body : fallback,
                               .body_size = body ? size : sizeof(fallback) - 1,
                               .body_ownership = body ? cHTTPX_BODY_OWNED : cHTTPX_BODY_BORROWED};
}

/**
 * Create a binary HTTP response (file, media, etc.).
 *
 * Allocates memory for the response body and returns a fully initialized
 * chttpx_response_t structure.
 *
 * @param status HTTP status code (e.g. 200, 400, 404)
 * @param content_type MIME type of the response (e.g. "image/png")
 * @param body Pointer to the data buffer
 * @param body_size Size of the data buffer in bytes
 * @return Initialized chttpx_response_t
 */
chttpx_response_t cHTTPX_ResBinary(uint16_t status, const char* content_type, const unsigned char* body, size_t body_size)
{
    if (body_size == 0)
        return (chttpx_response_t){.status = status, .content_type = content_type, .body = NULL, .body_size = 0};
    if (!body)
        return cHTTPX_ResError(cHTTPX_StatusInternalServerError, "invalid response body");
    unsigned char* buffer = malloc(body_size);
    if (!buffer)
    {
        perror("malloc failed");
        return cHTTPX_ResJson(cHTTPX_StatusInternalServerError, "{\"error\": \"internal server error\"}");
    }

    memcpy(buffer, body, body_size);

    return (chttpx_response_t){.status = status,
                               .content_type = content_type,
                               .body = buffer,
                               .body_size = body_size,
                               .body_ownership = cHTTPX_BODY_OWNED,
                               .start_ts = {0},
                               .end_ts = {0}};
}

/**
 * Create a binary HTTP response from FILE.
 *
 * @param status HTTP status code (e.g. 200, 400, 404)
 * @param content_type MIME type of the response (e.g. "image/png")
 * @param path Path from return file
 * @return Initialized chttpx_response_t
 */
chttpx_response_t cHTTPX_ResFile(uint16_t status, const char* content_type, const char* path)
{
    if (!path || !*path)
    {
        STDERROR("file lookup failed: empty path");
        return cHTTPX_ResError(cHTTPX_StatusNotFound, "file not found");
    }

    FILE* file = fopen(path, "rb");
    if (!file)
    {
        STDERROR("file open failed path=%s errno=%d", path, errno);
        return cHTTPX_ResJson(cHTTPX_StatusNotFound, "{\"error\": \"file not found\"}");
    }

    struct stat info;
    if (fstat(fileno(file), &info) != 0 || info.st_size < 0 || !S_ISREG(info.st_mode))
    {
        STDERROR("file stat failed path=%s errno=%d", path, errno);
        fclose(file);
        return cHTTPX_ResError(cHTTPX_StatusInternalServerError, "failed to stat file");
    }

    uint64_t file_size = (uint64_t)info.st_size;
    return (chttpx_response_t){.status = status,
                               .content_type = content_type,
                               .body = NULL,
                               .body_size = file_size <= SIZE_MAX ? (size_t)file_size : 0,
                               .body_ownership = cHTTPX_BODY_BORROWED,
                               ._file_stream = file,
                               ._file_size = file_size,
                               .compression_disabled = true,
                               .start_ts = {0},
                               .end_ts = {0}};
}

void cHTTPX_ResponseCleanup(chttpx_response_t* res)
{
    if (!res)
        return;
    if (res->body_ownership == cHTTPX_BODY_OWNED)
        free((void*)res->body);
    if (res->_file_stream)
        fclose((FILE*)res->_file_stream);
    res->_file_stream = NULL;
    res->_file_size = 0;
    res->body = NULL;
    res->body_size = 0;
    res->body_ownership = cHTTPX_BODY_BORROWED;
    res->_streaming_response = false;
}

chttpx_response_t cHTTPX_ResNoContent(void)
{
    return (chttpx_response_t){.status = cHTTPX_StatusNoContent, .content_type = cHTTPX_CTYPE_TEXT};
}
