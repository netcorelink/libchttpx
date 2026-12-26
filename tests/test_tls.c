#include "libchttpx.h"

#include <assert.h>
#include <openssl/ssl.h>
#include <stdio.h>
#include <string.h>

/* Deliberately span multiple TLS records and end with a short fragment. */
static unsigned char payload[64 * 1024 + 7];

static void secure_binary(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResBinary(cHTTPX_StatusOK, cHTTPX_CTYPE_OCTET, payload, sizeof(payload));
}

/** TLS server health handler returning {"secure":true}. */
static void secure_health(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResJson(cHTTPX_StatusOK, "{\"secure\":true}");
}

static void expect_http1_response(SSL* ssl, const void* expected, size_t size, bool closing)
{
    char buffer[4096];
    size_t used = 0;
    char* end = NULL;
    while (!end)
    {
        int n = SSL_read(ssl, buffer + used, (int)(sizeof(buffer) - used - 1));
        assert(n > 0);
        used += (size_t)n;
        buffer[used] = '\0';
        end = strstr(buffer, "\r\n\r\n");
    }

    end[2] = '\0';
    char length[64];
    snprintf(length, sizeof(length), "\r\nContent-Length: %zu\r\n", size);
    assert(strncmp(buffer, "HTTP/1.1 200 ", 13) == 0);
    assert(strstr(buffer, length));
    assert((strstr(buffer, "\r\nConnection: close\r\n") != NULL) == closing);

    /* A read may contain both headers and part of the binary payload. */
    size_t received = used - (size_t)(end + 4 - buffer);
    assert(received <= size && memcmp(end + 4, expected, received) == 0);
    while (received < size)
    {
        int n = SSL_read(ssl, buffer, sizeof(buffer));
        assert(n > 0 && (size_t)n <= size - received);
        assert(memcmp(buffer, (const unsigned char*)expected + received, (size_t)n) == 0);
        received += (size_t)n;
    }
}

static void test_http1_keep_alive(uint16_t port, const char* certificate)
{
    const struct sockaddr_in address = {
        .sin_family = AF_INET,
        .sin_addr.s_addr = htonl(INADDR_LOOPBACK),
        .sin_port = htons(port),
    };
    const struct timeval timeout = {.tv_sec = 5};
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) == 0);
    assert(connect(fd, (const struct sockaddr*)&address, sizeof(address)) == 0);

    SSL_CTX* ctx = SSL_CTX_new(TLS_client_method());
    assert(ctx);
    SSL_CTX_set_verify(ctx, SSL_VERIFY_PEER, NULL);
    assert(SSL_CTX_load_verify_locations(ctx, certificate, NULL) == 1);

    SSL* ssl = SSL_new(ctx);
    assert(ssl);
    assert(SSL_set_fd(ssl, fd) == 1);
    assert(SSL_set_tlsext_host_name(ssl, "localhost") == 1);
    assert(SSL_set1_host(ssl, "localhost") == 1);
    static const unsigned char alpn[] = "\x08http/1.1";
    assert(SSL_set_alpn_protos(ssl, alpn, sizeof(alpn) - 1) == 0);
    assert(SSL_connect(ssl) == 1);
    assert(SSL_get_verify_result(ssl) == X509_V_OK);

    const unsigned char* protocol = NULL;
    unsigned int length = 0;
    SSL_get0_alpn_selected(ssl, &protocol, &length);
    assert(length == 8 && memcmp(protocol, "http/1.1", 8) == 0);

    static const char first[] = "GET /binary HTTP/1.1\r\nHost: localhost\r\n\r\n";
    static const char second[] = "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    static const char health[] = "{\"secure\":true}";

    assert(SSL_write(ssl, first, sizeof(first) - 1) == (int)sizeof(first) - 1);
    expect_http1_response(ssl, payload, sizeof(payload), false);

    assert(SSL_write(ssl, second, sizeof(second) - 1) == (int)sizeof(second) - 1);
    expect_http1_response(ssl, health, sizeof(health) - 1, true);

    char byte;
    int n = SSL_read(ssl, &byte, 1);
    assert(n == 0 && SSL_get_error(ssl, n) == SSL_ERROR_ZERO_RETURN);
    SSL_free(ssl);
    SSL_CTX_free(ctx);
    close(fd);
}

/** Verifies TLS verify failure and trusted CA success for AppRemote CallEx. */
int main(int argc, char** argv)
{
    if (argc != 3)
    {
        fprintf(stderr, "usage: %s <certificate.pem> <private-key.pem>\n", argv[0]);
        return 2;
    }

    chttpx_app_t app;
    assert(cHTTPX_AppInit(&app) == cHTTPX_OK);

    chttpx_config_t config = cHTTPX_DefaultConfig();
    config.port = 0;
    config.metrics_enabled = true;
    config.tls.enabled = true;
    config.tls.cert_file = argv[1];
    config.tls.key_file = argv[2];

    chttpx_serv_t* server = cHTTPX_AppServer(&app, "secure-local", &config);
    assert(server != NULL);

    chttpx_router_t router = cHTTPX_RoutePathPrefix(server, "");
    assert(cHTTPX_Get(&router, "/health", secure_health) != NULL);
    for (size_t i = 0; i < sizeof(payload); ++i)
        payload[i] = (unsigned char)(i ^ (i >> 8));
    assert(cHTTPX_Get(&router, "/binary", secure_binary) != NULL);

    char base_url[128];
    snprintf(base_url, sizeof(base_url), "https://localhost:%u", server->port);

    /* HTTPS verifies certificates by default: the self-signed test cert must fail. */
    assert(cHTTPX_AppRemote(&app, "untrusted", base_url) == cHTTPX_OK);

    chttpx_tls_client_config_t tls = cHTTPX_DefaultTLSClientConfig();
    assert(tls.verify_peer);
    tls.ca_file = argv[1];
    assert(cHTTPX_AppRemoteEx(&app, "trusted", base_url, &tls) == cHTTPX_OK);

    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);
    test_http1_keep_alive(server->port, argv[1]);

    chttpx_request_t source = {0};
    source._server = server;
    snprintf(source.request_id, sizeof(source.request_id), "%s", "tls-integration-test");
    snprintf(source.language, sizeof(source.language), "%s", "en");
    snprintf(source.content_type, sizeof(source.content_type), "%s", cHTTPX_CTYPE_JSON);

    chttpx_call_options_t options = {
        .content_type = cHTTPX_CTYPE_JSON,
    };

    chttpx_response_t rejected = {0};
    assert(cHTTPX_CallEx(&source, "untrusted", cHTTPX_MethodGet, "/health", &options, &rejected) == cHTTPX_ERR_TLS);
    cHTTPX_ResponseCleanup(&rejected);

    chttpx_response_t response = {0};
    assert(cHTTPX_CallEx(&source, "trusted", cHTTPX_MethodGet, "/health", &options, &response) == cHTTPX_OK);
    assert(response.status == cHTTPX_StatusOK);
    assert(response.body != NULL);
    assert(response.body_size == strlen("{\"secure\":true}"));
    assert(memcmp(response.body, "{\"secure\":true}", response.body_size) == 0);
    cHTTPX_ResponseCleanup(&response);

    chttpx_metrics_t before, after;
    assert(cHTTPX_ServerMetrics(server, &before) == cHTTPX_OK);
    assert(cHTTPX_CallEx(&source, "trusted", cHTTPX_MethodGet, "/health", &options, &response) == cHTTPX_OK);
    assert(response.status == cHTTPX_StatusOK && response.body_size == strlen("{\"secure\":true}"));
    cHTTPX_ResponseCleanup(&response);
    assert(cHTTPX_ServerMetrics(server, &after) == cHTTPX_OK);
    assert(after.connections_accepted_total == before.connections_accepted_total);
    assert(after.requests_total == before.requests_total + 1);
    assert(cHTTPX_CallEx(&source, "untrusted", cHTTPX_MethodGet, "/health", &options, &rejected) == cHTTPX_ERR_TLS);
    cHTTPX_ResponseCleanup(&rejected);

    cHTTPX_AppShutdown(&app);
    puts("TLS integration test passed");
    return 0;
}
