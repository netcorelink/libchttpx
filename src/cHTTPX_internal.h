#ifndef CHTTPX_INTERNAL_H
#define CHTTPX_INTERNAL_H

#include "cHTTPX_serv.h"

#if defined(__GNUC__)
#pragma GCC visibility push(hidden)
#endif

int _chttpx_server_init_at(chttpx_serv_t* server, struct chttpx_app* app, const char* name,
                           const chttpx_config_t* config, const char* address);
bool _chttpx_memory_body(const char* type);
FILE* _chttpx_upload_stream(const char* type, char* path, size_t size);
int _chttpx_track_raw(chttpx_request_t* req, const char* path);
void _chttpx_prepare_request(chttpx_request_t* req);
void _chttpx_free_request(chttpx_request_t* req, bool owns_body);

/* Internal requests own the path until cleanup. Decoded strings live inside it. */
void _chttpx_query_inplace(chttpx_request_t* req, char* query);
int _chttpx_append_header(chttpx_request_t* req, const char* name, size_t name_len, const char* value, size_t value_len);

const char* _chttpx_allowed_origin(chttpx_serv_t* server, const char* req_origin);
uint64_t _chttpx_etag_hash(const unsigned char* body, size_t body_size);
/* Reuse the wire buffer across requests. Owned bodies can travel as a second
 * segment, while borrowed bytes must be copied before request cleanup. */
typedef struct
{
    char* data;
    size_t size;
    size_t capacity;

    const unsigned char* body;
    size_t body_size;
    FILE* file;
    uint64_t remaining;

    bool keep_alive;
    bool standalone;
} chttpx_output_t;

int _chttpx_serve_http1(chttpx_serv_t* server, chttpx_socket_t fd, void* tls, char* headers, size_t size,
                         unsigned char* body, size_t body_size, FILE* stream, size_t length,
                         const chttpx_stream_transport_t* transport, chttpx_output_t* output,
                         const char* ip, char* upload_path);

typedef int (*chttpx_submit_fn)(chttpx_request_t*, chttpx_response_t*);
int _chttpx_execute_request(chttpx_request_t* req, char* headers, size_t header_size, char* upload_path, chttpx_submit_fn submit, chttpx_output_t* output);
int _chttpx_execute_http1(chttpx_serv_t* server, chttpx_socket_t fd, void* tls, char* headers, size_t size,
                         unsigned char* body, size_t body_size, FILE* stream, size_t length,
                         const chttpx_stream_transport_t* transport, char** output, size_t* output_size, const char* ip, char* upload_path);

#define CHTTPX_H2_RESCHEDULE 1
typedef struct chttpx_h2_server chttpx_h2_server_t;
int _chttpx_http2_step(chttpx_h2_server_t** state, chttpx_serv_t* server, chttpx_socket_t fd, void* tls, const char* ip,
                         char* buffer, size_t* size);
void _chttpx_http2_destroy(chttpx_h2_server_t* connection);

typedef struct
{
    size_t count;
    /* count hash buckets, one template list, then one link per route.
     * Indices are one-based so zero is the end of a list. */
    size_t slots[];
} chttpx_route_index_t;
void _chttpx_index_routes(chttpx_serv_t* server);
chttpx_route_index_t** _chttpx_runtime_routes(chttpx_serv_t* server);

typedef struct chttpx_h2_client chttpx_h2_client_t;
void _chttpx_http2_client_free(chttpx_h2_client_t* client);
int _chttpx_http2_call_cached(chttpx_h2_client_t** idle, chttpx_request_t* source, const char* base_url,
                              const chttpx_tls_client_config_t* tls_config, const char* method, const char* path,
                              const void* body, size_t body_size, const char* content_type, FILE* upload, chttpx_response_t* res);

#if defined(__GNUC__)
#pragma GCC visibility pop
#endif

#endif
