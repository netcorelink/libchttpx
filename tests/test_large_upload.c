/* Optional end-to-end check of the default upload limit. The source is a
 * sparse file. No memory buffer proportional to its size is needed. */
#include "libchttpx.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>

#define UPLOAD_BYTES (500UL * 1024 * 1024)

static void check_upload(chttpx_request_t* req, chttpx_response_t* res)
{
    assert(!req->body && !req->body_size && req->content_length == UPLOAD_BYTES);
    const chttpx_file_t* file = cHTTPX_RequestFile(req);
    struct stat st;
    assert(file && file->size == UPLOAD_BYTES);
    assert(stat(file->path, &st) == 0 && st.st_size == UPLOAD_BYTES);
    FILE* data = fopen(file->path, "rb");
    assert(data && fgetc(data) == 42);
    assert(fseek(data, UPLOAD_BYTES - 1, SEEK_SET) == 0 && fgetc(data) == 255);
    assert(fclose(data) == 0);
    *res = cHTTPX_ResNoContent();
}

int main(void)
{
    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);
    chttpx_config_t config = cHTTPX_DefaultConfig();
    config.port = 0;
    config.max_body_size = 32;
    chttpx_serv_t* server = cHTTPX_AppServerBind(&app, "server", &config, "127.0.0.1");
    assert(server);
    chttpx_router_t router = cHTTPX_RoutePathPrefix(server, "");
    assert(cHTTPX_Post(&router, "/upload", check_upload));
    char url[64];
    snprintf(url, sizeof(url), "http://127.0.0.1:%u", server->port);
    assert(cHTTPX_AppRemote(&app, "loopback", url) == cHTTPX_OK);
    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);

    FILE* source = tmpfile();
    assert(source && fputc(42, source) == 42);
    assert(fseek(source, UPLOAD_BYTES - 1, SEEK_SET) == 0 && fputc(255, source) == 255);
    chttpx_request_t req = {._server = server, ._multipart_stream = source, .content_length = UPLOAD_BYTES};
    strcpy(req.content_type, cHTTPX_CTYPE_OCTET);
    chttpx_response_t res = {0};
    assert(cHTTPX_Call(&req, "loopback", "POST", "/upload", &res) == cHTTPX_OK);
    assert(res.status == 204);
    cHTTPX_ResponseCleanup(&res);
    assert(fclose(source) == 0);
    cHTTPX_AppShutdown(&app);

#ifdef __linux__
    struct rusage usage;
    assert(getrusage(RUSAGE_SELF, &usage) == 0);
    printf("Peak RSS of client and server: %ld KiB\n", usage.ru_maxrss);
#endif
    puts("500 MiB HTTP/2 upload passed");
    return 0;
}
