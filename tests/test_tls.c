#include "libchttpx.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>

/** TLS server health handler returning {"secure":true}. */
static void secure_health(chttpx_request_t* req, chttpx_response_t* res)
{
    (void)req;
    *res = cHTTPX_ResJson(cHTTPX_StatusOK, "{\"secure\":true}");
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

    char base_url[128];
    snprintf(base_url, sizeof(base_url), "https://localhost:%u", server->port);

    /* HTTPS verifies certificates by default: the self-signed test cert must fail. */
    assert(cHTTPX_AppRemote(&app, "untrusted", base_url) == cHTTPX_OK);

    chttpx_tls_client_config_t tls = cHTTPX_DefaultTLSClientConfig();
    assert(tls.verify_peer);
    tls.ca_file = argv[1];
    assert(cHTTPX_AppRemoteEx(&app, "trusted", base_url, &tls) == cHTTPX_OK);

    assert(cHTTPX_AppStart(&app) == cHTTPX_OK);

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
