/*
 * Copyright (c) 2026 netcorelink
 *
 * cHTTPX application runtime for managing multiple HTTP servers.
 */

#include "cHTTPX_internal.h"
#include "cHTTPX_app.h"
#include "cHTTPX_runtime.h"

#include "cHTTPX_cookies.h"
#include "cHTTPX_headers.h"
#include "cHTTPX_http.h"
#include "cHTTPX_queries.h"
#include "cHTTPX_utils.h"
#include "cHTTPX_tls.h"
#include "cHTTPX_http2.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/**
 * Local server entry with optional listener thread.
 */
typedef struct
{
    chttpx_serv_t* server;
    thread_t thread;
    bool thread_started;
} chttpx_app_server_t;

/**
 * Named remote base URL and TLS settings.
 */
typedef struct
{
    char* name;
    char* base_url;
    chttpx_tls_client_config_t tls;
    chttpx_h2_client_t* idle;
} chttpx_app_remote_t;

/**
 * Return the local server table backing an app.
 *
 * @param app Application instance.
 * @return Pointer to the internal local server table.
 */
static chttpx_app_server_t* app_servers(chttpx_app_t* app)
{
    return (chttpx_app_server_t*)app->_servers;
}

/**
 * Return the remote server table backing an app.
 *
 * @param app Application instance.
 * @return Pointer to the internal remote target table.
 */
static chttpx_app_remote_t* app_remotes(chttpx_app_t* app)
{
    return (chttpx_app_remote_t*)app->_remotes;
}

/**
 * Find a registered local server by name.
 *
 * @param app Application instance.
 * @param name Registered local server name.
 * @return Matching server, or NULL when the name is unknown.
 */
static chttpx_serv_t* find_server(chttpx_app_t* app, const char* name)
{
    if (!app || !name)
        return NULL;

    chttpx_app_server_t* items = app_servers(app);
    for (size_t i = 0; i < app->_servers_count; i++)
    {
        if (items[i].server && items[i].server->name && strcmp(items[i].server->name, name) == 0)
            return items[i].server;
    }

    return NULL;
}

/**
 * Find a registered remote target by name.
 *
 * @param app Application instance.
 * @param name Registered remote service name.
 * @return Matching remote registration, or NULL when the name is unknown.
 */
static chttpx_app_remote_t* find_remote(chttpx_app_t* app, const char* name)
{
    if (!app || !name)
        return NULL;

    chttpx_app_remote_t* items = app_remotes(app);
    for (size_t i = 0; i < app->_remotes_count; i++)
    {
        if (items[i].name && strcmp(items[i].name, name) == 0)
            return &items[i];
    }

    return NULL;
}

/**
 * Grow the local server table when needed.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
static int ensure_server_capacity(chttpx_app_t* app)
{
    if (app->_servers_count < app->_servers_capacity)
        return cHTTPX_OK;

    size_t new_capacity = app->_servers_capacity ? app->_servers_capacity * 2 : 4;
    if (new_capacity < app->_servers_capacity || new_capacity > SIZE_MAX / sizeof(chttpx_app_server_t))
        return cHTTPX_ERR_LIMIT;

    void* resized = realloc(app->_servers, new_capacity * sizeof(chttpx_app_server_t));
    if (!resized)
        return cHTTPX_ERR_MEMORY;

    app->_servers = resized;
    memset(app_servers(app) + app->_servers_capacity, 0,
           (new_capacity - app->_servers_capacity) * sizeof(chttpx_app_server_t));
    app->_servers_capacity = new_capacity;
    return cHTTPX_OK;
}

/**
 * Grow the remote server table when needed.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
static int ensure_remote_capacity(chttpx_app_t* app)
{
    if (app->_remotes_count < app->_remotes_capacity)
        return cHTTPX_OK;

    size_t new_capacity = app->_remotes_capacity ? app->_remotes_capacity * 2 : 4;
    if (new_capacity < app->_remotes_capacity || new_capacity > SIZE_MAX / sizeof(chttpx_app_remote_t))
        return cHTTPX_ERR_LIMIT;

    void* resized = realloc(app->_remotes, new_capacity * sizeof(chttpx_app_remote_t));
    if (!resized)
        return cHTTPX_ERR_MEMORY;

    app->_remotes = resized;
    memset(app_remotes(app) + app->_remotes_capacity, 0,
           (new_capacity - app->_remotes_capacity) * sizeof(chttpx_app_remote_t));
    app->_remotes_capacity = new_capacity;
    return cHTTPX_OK;
}

/**
 * Initialize application state and platform networking.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_AppInit(chttpx_app_t* app)
{
    if (!app)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    memset(app, 0, sizeof(*app));

    app->_network_initialized = true;
    app->_initialized = true;
    return cHTTPX_OK;
}

/**
 * Create and register a named local HTTP server.
 *
 * @param app Application instance.
 * @param name Unique server name within the application.
 * @param config Server listen and resource limit configuration.
 * @return Initialized server registered with the app, or NULL on failure.
 */
static chttpx_serv_t* app_server(chttpx_app_t* app, const char* name, const chttpx_config_t* config, const char* address)
{
    if (!app || !app->_initialized || app->_started || !name || !*name || !config)
        return NULL;

    if (find_server(app, name) || find_remote(app, name))
        return NULL;

    if (ensure_server_capacity(app) != cHTTPX_OK)
        return NULL;

    chttpx_serv_t* server = calloc(1, sizeof(*server));
    if (!server)
        return NULL;

    int result = _chttpx_server_init_at(server, app, name, config, address);
    if (result != cHTTPX_OK)
    {
        free(server);
        return NULL;
    }

    chttpx_app_server_t* item = &app_servers(app)[app->_servers_count++];
    item->server = server;
    return server;
}

chttpx_serv_t* cHTTPX_AppServer(chttpx_app_t* app, const char* name, const chttpx_config_t* config)
{
    return app_server(app, name, config, NULL);
}

chttpx_serv_t* cHTTPX_AppServerBind(chttpx_app_t* app, const char* name, const chttpx_config_t* config, const char* address)
{
    return address && *address ? app_server(app, name, config, address) : NULL;
}

/**
 * Return default outbound TLS client settings.
 *
 * @return TLS client defaults with peer verification enabled.
 */
chttpx_tls_client_config_t cHTTPX_DefaultTLSClientConfig(void)
{
    return (chttpx_tls_client_config_t){
        .verify_peer = true,
    };
}

/**
 * Free owned strings inside a remote TLS config copy.
 *
 * @param tls TLS client settings for outbound calls.
 */
static void free_remote_tls_config(chttpx_tls_client_config_t* tls)
{
    if (!tls)
        return;

    free((void*)tls->ca_file);
    free((void*)tls->client_cert_file);
    free((void*)tls->client_key_file);
    memset(tls, 0, sizeof(*tls));
}

int cHTTPX_AppRemoteEx(chttpx_app_t* app, const char* name, const char* base_url,
                       const chttpx_tls_client_config_t* tls_config)
{
    bool https = base_url && strncmp(base_url, "https://", 8) == 0;
    bool http = base_url && strncmp(base_url, "http://", 7) == 0;

    if (!app || !app->_initialized || app->_started || !name || !*name || (!http && !https))
        return cHTTPX_ERR_INVALID_ARGUMENT;

    if (https && !_chttpx_tls_available())
        return cHTTPX_ERR_UNAVAILABLE;

    chttpx_tls_client_config_t selected = tls_config ? *tls_config : cHTTPX_DefaultTLSClientConfig();
    if ((selected.client_cert_file && !selected.client_key_file) ||
        (!selected.client_cert_file && selected.client_key_file))
        return cHTTPX_ERR_INVALID_ARGUMENT;

    if (find_server(app, name) || find_remote(app, name))
        return cHTTPX_ERR_STATE;

    int result = ensure_remote_capacity(app);
    if (result != cHTTPX_OK)
        return result;

    chttpx_app_remote_t* item = &app_remotes(app)[app->_remotes_count];
    item->name = strdup(name);
    item->base_url = strdup(base_url);
    item->tls.verify_peer = selected.verify_peer;
    item->tls.ca_file = selected.ca_file ? strdup(selected.ca_file) : NULL;
    item->tls.client_cert_file = selected.client_cert_file ? strdup(selected.client_cert_file) : NULL;
    item->tls.client_key_file = selected.client_key_file ? strdup(selected.client_key_file) : NULL;

    if (!item->name || !item->base_url ||
        (selected.ca_file && !item->tls.ca_file) ||
        (selected.client_cert_file && !item->tls.client_cert_file) ||
        (selected.client_key_file && !item->tls.client_key_file))
    {
        free(item->name);
        free(item->base_url);
        free_remote_tls_config(&item->tls);
        memset(item, 0, sizeof(*item));
        return cHTTPX_ERR_MEMORY;
    }

    app->_remotes_count++;
    return cHTTPX_OK;
}

/**
 * Register a remote base URL using default TLS client settings.
 *
 * @param app Application instance.
 * @param name Unique remote service name within the application.
 * @param base_url Remote http(s) base URL.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_AppRemote(chttpx_app_t* app, const char* name, const char* base_url)
{
    chttpx_tls_client_config_t tls = cHTTPX_DefaultTLSClientConfig();
    return cHTTPX_AppRemoteEx(app, name, base_url, &tls);
}

/**
 * Thread entry that runs one server listen loop.
 *
 * @param arg Server whose listen loop should run on this thread.
 * @return Always NULL; required by the thread API.
 */
static void* app_listener(void* arg)
{
    _chttpx_server_listen((chttpx_serv_t*)arg);
    return NULL;
}

/* A listener may be serving a local call to an earlier server. Drain all
 * listeners before releasing any routes or metrics, even on partial start. */
static void stop_listeners(chttpx_app_server_t* items, size_t count)
{
    for (size_t i = 0; i < count; ++i)
    {
        if (!items[i].thread_started)
            continue;
        __atomic_store_n(&items[i].server->shutdown_requested, true, __ATOMIC_RELEASE);
        _chttpx_runtime_request_stop(items[i].server);
    }
    for (size_t i = 0; i < count; ++i)
    {
        if (!items[i].thread_started)
            continue;
        _thread_join(items[i].thread);
        items[i].thread_started = false;
    }
}

/**
 * Start listener threads for all registered servers.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_AppStart(chttpx_app_t* app)
{
    if (!app || !app->_initialized || app->_started)
        return cHTTPX_ERR_STATE;

    chttpx_app_server_t* items = app_servers(app);

    /* Finish all indexes before any listener can dispatch a local call. */
    for (size_t i = 0; i < app->_servers_count; ++i)
        if (items[i].server)
            _chttpx_index_routes(items[i].server);

    for (size_t i = 0; i < app->_servers_count; i++)
    {
        if (!items[i].server || items[i].server->network_mode == cHTTPX_NETWORK_INTERNAL)
            continue;

        if (_thread_create(&items[i].thread, app_listener, items[i].server) != 0)
        {
            stop_listeners(items, i);
            return cHTTPX_ERR_IO;
        }

        items[i].thread_started = true;
    }

    app->_started = true;
    return cHTTPX_OK;
}

/**
 * Join all server listener threads.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_AppWait(chttpx_app_t* app)
{
    if (!app || !app->_initialized || !app->_started)
        return cHTTPX_ERR_STATE;

    chttpx_app_server_t* items = app_servers(app);

    for (size_t i = 0; i < app->_servers_count; i++)
    {
        if (!items[i].thread_started)
            continue;

        _thread_join(items[i].thread);
        items[i].thread_started = false;
    }

    app->_started = false;
    return cHTTPX_OK;
}

/**
 * Start servers and block until they stop.
 *
 * @param app Application instance.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_AppRun(chttpx_app_t* app)
{
    int result = cHTTPX_AppStart(app);
    if (result != cHTTPX_OK)
        return result;

    return cHTTPX_AppWait(app);
}

/**
 * Stop servers and release all application resources.
 *
 * @param app Application instance.
 */
void cHTTPX_AppShutdown(chttpx_app_t* app)
{
    if (!app || !app->_initialized)
        return;

    chttpx_app_server_t* items = app_servers(app);

    stop_listeners(items, app->_servers_count);

    for (size_t i = 0; i < app->_servers_count; ++i)
    {
        _chttpx_server_shutdown(items[i].server);
        free(items[i].server);
    }

    free(app->_servers);

    chttpx_app_remote_t* remote_items = app_remotes(app);
    for (size_t i = 0; i < app->_remotes_count; i++)
    {
        _chttpx_http2_client_free(remote_items[i].idle);
        free(remote_items[i].name);
        free(remote_items[i].base_url);
        free_remote_tls_config(&remote_items[i].tls);
    }
    free(app->_remotes);

    memset(app, 0, sizeof(*app));
}

/**
 * Release heap data owned by a synthetic internal request.
 *
 * @param req Current inbound HTTP request.
 */
static void free_internal_request(chttpx_request_t* req)
{
    if (!req)
        return;

    cHTTPX_RequestCleanup(req);
    chttpx_free_req_cookie(req);

    free(req->method);
    free(req->path);
    free(req->body);

    free(req->query);
}

/**
 * Copy borrowed response bodies into owned storage.
 *
 * @param res Response object filled by the outbound HTTP/2 call.
 * @return Zero on success or a negative error code.
 */
static int stabilize_response(chttpx_response_t* res)
{
    if (!res || !res->body || res->body_size == 0 || res->body_ownership == cHTTPX_BODY_OWNED)
        return cHTTPX_OK;

    unsigned char* copy = malloc(res->body_size);
    if (!copy)
        return cHTTPX_ERR_MEMORY;

    memcpy(copy, res->body, res->body_size);
    res->body = copy;
    res->body_ownership = cHTTPX_BODY_OWNED;
    return cHTTPX_OK;
}

static int local_call(chttpx_request_t* source, chttpx_serv_t* target, const char* method, const char* path, const void* body,
                      size_t body_size, const char* content_type, FILE* upload, chttpx_response_t* res)
{
    if (!source || !target || !target->initialized || !method || !path || !res || (body_size && !body && !upload))
        return cHTTPX_ERR_INVALID_ARGUMENT;

    const char* type = content_type && *content_type ? content_type :
                       (source->content_type[0] ? source->content_type : cHTTPX_CTYPE_JSON);
    /* A local call copies the entire input. Enforce the memory ceiling even
     * for binary data, as well as the upload ceiling for file types. */
    if (body_size == SIZE_MAX || body_size > target->max_body_size ||
        (!_chttpx_memory_body(type) && body_size > target->max_upload_size))
        return cHTTPX_ERR_LIMIT;
    if (__atomic_load_n(&target->current_clients, __ATOMIC_SEQ_CST) >= target->max_clients)
        return cHTTPX_ERR_LIMIT;

    chttpx_request_t internal = {0};
    internal._server = target;
    internal.client_fd = -1;

    internal.method = strdup(method);
    internal.path = strdup(path);
    if (!internal.method || !internal.path)
    {
        free_internal_request(&internal);
        return cHTTPX_ERR_MEMORY;
    }

    if (body_size)
    {
        internal.body = malloc(body_size + 1);
        if (!internal.body)
        {
            free_internal_request(&internal);
            return cHTTPX_ERR_MEMORY;
        }

        if (upload)
        {
            if (fseek(upload, 0, SEEK_SET) != 0 || fread(internal.body, 1, body_size, upload) != body_size)
            {
                free_internal_request(&internal);
                return cHTTPX_ERR_IO;
            }
        }
        else
            memcpy(internal.body, body, body_size);
        internal.body[body_size] = '\0';
        internal.body_size = body_size;
        internal.content_length = body_size;
    }

    snprintf(internal.content_type, sizeof(internal.content_type), "%s", type);
    snprintf(internal.request_id, sizeof(internal.request_id), "%s", source->request_id);
    snprintf(internal.language, sizeof(internal.language), "%s", source->language);
    snprintf(internal.client_ip, sizeof(internal.client_ip), "%s", source->client_ip);
    snprintf(internal.user_agent, sizeof(internal.user_agent), "%s", source->user_agent);
    snprintf(internal.protocol, sizeof(internal.protocol), "INTERNAL/1.0");

    internal.headers_count = source->headers_count > MAX_HEADERS ? MAX_HEADERS : source->headers_count;
    for (size_t i = 0; i < internal.headers_count; ++i)
    {
        const chttpx_header_t* field = &source->headers[i];
        memcpy(internal.headers[i].name, field->name, strnlen(field->name, sizeof(field->name)));
        memcpy(internal.headers[i].value, field->value, strnlen(field->value, sizeof(field->value)));
    }

    cHTTPX_HeaderSet(&internal, "Content-Type", internal.content_type);

    char content_length[32];
    snprintf(content_length, sizeof(content_length), "%zu", body_size);
    cHTTPX_HeaderSet(&internal, "Content-Length", content_length);

    char* query = strchr(internal.path, '?');
    if (query)
    {
        *query++ = '\0';
        _chttpx_query_inplace(&internal, query);
        if (internal._parse_status)
        {
            free_internal_request(&internal);
            return cHTTPX_ERR_PROTOCOL;
        }
    }

    _parse_req_cookies(&internal);
    if (internal._parse_status)
    {
        free_internal_request(&internal);
        return cHTTPX_ERR_PROTOCOL;
    }

    if (__atomic_fetch_add(&target->current_clients, 1, __ATOMIC_SEQ_CST) >= target->max_clients)
    {
        __atomic_fetch_sub(&target->current_clients, 1, __ATOMIC_SEQ_CST);
        free_internal_request(&internal);
        return cHTTPX_ERR_LIMIT;
    }
    int result = _chttpx_dispatch(target, &internal, res);
    __atomic_fetch_sub(&target->current_clients, 1, __ATOMIC_SEQ_CST);

    if (result == cHTTPX_OK)
        result = stabilize_response(res);

    free_internal_request(&internal);
    return result;
}

/**
 * Log remote TLS failures through the source server logger.
 *
 * @param source Originating request for inherited metadata.
 * @param message Log message text.
 */
static void log_remote_tls_error(chttpx_request_t* source, const char* message)
{
    chttpx_serv_t* server = source ? source->_server : NULL;
    if (server && server->logger && server->log_level <= cHTTPX_LOG_ERROR)
        server->logger(cHTTPX_LOG_ERROR, source->request_id, message, server->logger_data);
}

static int remote_call(chttpx_request_t* source, chttpx_app_remote_t* target, const char* method, const char* path, const void* body,
                       size_t body_size, const char* content_type, FILE* upload, chttpx_response_t* res)
{
    if (!source || !target)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    int result = _chttpx_http2_call_cached(&target->idle, source, target->base_url, &target->tls, method, path, body, body_size, content_type, upload, res);
    if (result == cHTTPX_ERR_TLS)
        log_remote_tls_error(source, "remote HTTP/2 TLS handshake, ALPN, or certificate verification failed");
    return result;
}

static int app_call(chttpx_request_t* source, const char* server_name, const char* method, const char* path,
                    const chttpx_call_options_t* options, FILE* upload, chttpx_response_t* res)
{
    if (!source || !source->_server || !source->_server->app || !server_name || !*server_name || !method || !path || !options || !res ||
        (options->body_size && !options->body && !upload))
        return cHTTPX_ERR_INVALID_ARGUMENT;

    const void* body = options->body;
    size_t body_size = options->body_size;
    const char* content_type = options->content_type;

    chttpx_app_t* app = source->_server->app;

    chttpx_serv_t* local = find_server(app, server_name);
    if (local)
        return local_call(source, local, method, path, body, body_size, content_type, upload, res);

    chttpx_app_remote_t* remote = find_remote(app, server_name);
    if (remote)
        return remote_call(source, remote, method, path, body, body_size, content_type, upload, res);

    return cHTTPX_ERR_NOT_FOUND;
}

int cHTTPX_CallEx(chttpx_request_t* source, const char* server_name, const char* method, const char* path,
                  const chttpx_call_options_t* options, chttpx_response_t* res)
{
    return app_call(source, server_name, method, path, options, NULL, res);
}

/**
 * Dispatch a request to a local or remote app server by name.
 *
 * @param req Current inbound HTTP request.
 * @param server_name Server name as a null-terminated C string.
 * @param method HTTP method name.
 * @param path Request path or route pattern.
 * @param res Response object filled by the outbound HTTP/2 call.
 * @return Zero on success or a negative error code.
 */
int cHTTPX_Call(chttpx_request_t* req, const char* server_name, const char* method, const char* path, chttpx_response_t* res)
{
    if (!req)
        return cHTTPX_ERR_INVALID_ARGUMENT;

    FILE* upload = req->body ? NULL : req->_multipart_stream;
    chttpx_call_options_t options = {
        .body = req->body,
        .body_size = upload ? req->content_length : req->body_size,
        .content_type = req->content_type[0] ? req->content_type : cHTTPX_CTYPE_JSON,
    };

    return app_call(req, server_name, method, path, &options, upload, res);
}
