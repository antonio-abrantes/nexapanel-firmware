#include "panel_provisioning.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "cJSON.h"
#include "esp_http_server.h"
#include "panel_client.h"
#include "sdkconfig.h"

static httpd_handle_t server;
static char setup_token[33];
static panel_setup_submit_cb_t submit_callback;
static bool pairing_recovery_required;

static const char page_start[] =
    "<!doctype html><html lang=pt-BR><meta charset=utf-8>"
    "<meta name=viewport content='width=device-width,initial-scale=1'>"
    "<meta name=setup-token content='";

static const char page_fields[] =
    "'><title>Configurar NexaPanel</title><style>"
    "body{background:#101923;color:#eaf1fb;font:16px system-ui;margin:24px auto;padding:0 20px;max-width:480px}"
    "label,input,button{display:block;box-sizing:border-box;width:100%;margin:8px 0}"
    "input,button{padding:10px;border-radius:6px;border:1px solid #678;background:#182535;color:inherit}"
    "input[type=checkbox]{display:inline;width:auto}label{margin-top:16px}button{margin-top:20px;cursor:pointer}"
    "small{color:#b7c9dd}#result{white-space:pre-wrap}</style>"
    "<h1>NexaPanel</h1><p>Conecte o painel à rede Wi-Fi de 2,4 GHz e ao servidor.</p>"
    "<form id=setup><label>Nome do painel<input name=name maxlength=64 value=NexaPanel required></label>"
    "<label>Nome da rede Wi-Fi<input name=ssid maxlength=32 required autocomplete=off></label>"
    "<label>Senha Wi-Fi<input name=password type=password maxlength=64 autocomplete=new-password></label>"
    "<label>Endereço do servidor<input name=serverUrl type=url maxlength=192 placeholder=https://seu-servidor required></label>"
    "<label>Fuso horário<input name=timezone maxlength=64 value=UTC0 required></label>"
    "<small>UTC0: horário universal. BRT3: horário de Brasília.</small>"
    "<label>Brilho (%)<input name=brightness type=number min=10 max=100 value=100 required></label>"
    "<label>Intervalo entre páginas (segundos)<input name=interval type=number min=3 max=3600 value=10 required></label>"
    "<label>Retomar após inatividade (segundos)<input name=idle type=number min=0 max=3600 value=30 required></label>"
    "<label><input name=autorotate type=checkbox> Alternar páginas automaticamente</label>"
#ifdef CONFIG_NEXAPANEL_ALLOW_INSECURE_DEVELOPMENT
    "<label><input name=allowInsecure type=checkbox> Servidor HTTP local de desenvolvimento</label>"
#endif
    ;

static const char pairing_option[] =
    "<label><input name=resetPairing type=checkbox> Solicitar novo pareamento</label>";

static const char pairing_recovery_notice[] =
    "<p>Ao salvar, o painel vai solicitar um novo pareamento. Aprove o código no servidor.</p>";

static const char page_end[] =
    "<button>Salvar e conectar</button></form><p id=result role=status></p>"
    "<button id=forget type=button>Esquecer somente a rede</button>"
    "<script>const form=document.querySelector('#setup'),result=document.querySelector('#result');"
    "async function send(path,body){try{const r=await fetch(path,{method:'POST',headers:{'Content-Type':'application/json',"
    "'X-NexaPanel-Setup':document.querySelector('meta[name=setup-token]').content},body:JSON.stringify(body)});"
    "const data=await r.json();result.textContent=data.message;if(r.ok&&path==='/api/setup')form.querySelector('button').disabled=true;"
    "}catch{result.textContent='Conexão encerrada. Confira o estado no painel.'}}"
    "form.addEventListener('submit',e=>{e.preventDefault();const f=new FormData(form);send('/api/setup',{"
    "name:f.get('name'),ssid:f.get('ssid'),password:f.get('password'),serverUrl:f.get('serverUrl'),timezone:f.get('timezone'),"
    "brightness:Number(f.get('brightness')),intervalMs:Number(f.get('interval'))*1000,idleMs:Number(f.get('idle'))*1000,"
    "autorotate:f.has('autorotate'),allowInsecure:f.has('allowInsecure'),resetPairing:f.has('resetPairing')})});"
    "document.querySelector('#forget').addEventListener('click',()=>{if(confirm('Esquecer a rede Wi-Fi, preservando preferências e calibração?'))"
    "send('/api/reset-network',{})});</script></html>";

static void response_headers(httpd_req_t *request) {
    httpd_resp_set_hdr(request, "Cache-Control", "no-store");
    httpd_resp_set_hdr(request, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(request, "Connection", "close");
}

static bool valid_host(httpd_req_t *request) {
    char host[32];
    return httpd_req_get_hdr_value_str(request, "Host", host, sizeof(host)) == ESP_OK &&
        (strcmp(host, "192.168.4.1") == 0 || strcmp(host, "192.168.4.1:80") == 0);
}

static esp_err_t json_response(httpd_req_t *request, const char *status, const char *message) {
    httpd_resp_set_status(request, status);
    httpd_resp_set_type(request, "application/json");
    response_headers(request);
    return httpd_resp_send(request, message, HTTPD_RESP_USE_STRLEN);
}

static esp_err_t page_get(httpd_req_t *request) {
    if (!valid_host(request)) return httpd_resp_send_err(request, HTTPD_400_BAD_REQUEST, "Host invalido");
    response_headers(request);
    httpd_resp_set_type(request, "text/html; charset=utf-8");
    httpd_resp_set_hdr(request, "Content-Security-Policy", "default-src 'self'; script-src 'unsafe-inline'; style-src 'unsafe-inline'; frame-ancestors 'none'; base-uri 'none'");
    esp_err_t err = httpd_resp_send_chunk(request, page_start, strlen(page_start));
    if (err == ESP_OK) err = httpd_resp_send_chunk(request, setup_token, strlen(setup_token));
    if (err == ESP_OK) err = httpd_resp_send_chunk(request, page_fields, strlen(page_fields));
    const char *pairing_controls = pairing_recovery_required ? pairing_recovery_notice : pairing_option;
    if (err == ESP_OK) err = httpd_resp_send_chunk(request, pairing_controls, strlen(pairing_controls));
    if (err == ESP_OK) err = httpd_resp_send_chunk(request, page_end, strlen(page_end));
    if (err == ESP_OK) err = httpd_resp_send_chunk(request, NULL, 0);
    return err;
}

static bool field_string(const cJSON *root, const char *key, char *destination, size_t capacity) {
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsString(value) || !value->valuestring || strlen(value->valuestring) >= capacity) return false;
    memcpy(destination, value->valuestring, strlen(value->valuestring) + 1);
    return true;
}

static bool field_number(const cJSON *root, const char *key, uint32_t minimum, uint32_t maximum, uint32_t *destination) {
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(root, key);
    if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || value->valuedouble < minimum || value->valuedouble > maximum) return false;
    *destination = (uint32_t)value->valuedouble;
    return *destination == value->valuedouble;
}

static bool bounded_json(const char *body, size_t size) {
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (size_t i = 0; i < size; ++i) {
        char c = body[i];
        if (!c) return false;
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') {
            if (++depth > 8) return false;
        } else if (c == '}' || c == ']') {
            if (!depth) return false;
            --depth;
        }
    }
    return depth == 0 && !quoted;
}

static esp_err_t setup_post(httpd_req_t *request) {
    char token[sizeof(setup_token)], content_type[48];
    if (!valid_host(request) || httpd_req_get_hdr_value_str(request, "X-NexaPanel-Setup", token, sizeof(token)) != ESP_OK ||
        strcmp(token, setup_token) != 0) return json_response(request, "403 Forbidden", "{\"message\":\"Abra novamente a página de configuração.\"}");
    if (httpd_req_get_hdr_value_str(request, "Content-Type", content_type, sizeof(content_type)) != ESP_OK ||
        strcmp(content_type, "application/json") != 0 || request->content_len == 0 || request->content_len > 2048)
        return json_response(request, "400 Bad Request", "{\"message\":\"Formato de configuração inválido.\"}");
    char *body = calloc(1, request->content_len + 1);
    if (!body) return httpd_resp_send_err(request, HTTPD_500_INTERNAL_SERVER_ERROR, "Sem memoria");
    size_t received = 0;
    while (received < request->content_len) {
        int size = httpd_req_recv(request, body + received, request->content_len - received);
        if (size <= 0) {
            free(body);
            return httpd_resp_send_err(request, HTTPD_408_REQ_TIMEOUT, "Envio incompleto");
        }
        received += size;
    }
    cJSON *root = bounded_json(body, received) ? cJSON_ParseWithLengthOpts(body, received + 1, NULL, true) : NULL;
    memset(body, 0, received);
    free(body);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return json_response(request, "400 Bad Request", "{\"message\":\"JSON inválido.\"}");
    }
    panel_setup_submission_t submission = {0};
    submission.forget_network = strcmp(request->uri, "/api/reset-network") == 0;
    uint32_t brightness;
    bool valid = submission.forget_network || (
        field_string(root, "ssid", submission.network.ssid, sizeof(submission.network.ssid)) &&
        field_string(root, "password", submission.network.password, sizeof(submission.network.password)) &&
        field_string(root, "serverUrl", submission.network.server_url, sizeof(submission.network.server_url)) &&
        field_string(root, "name", submission.network.name, sizeof(submission.network.name)) &&
        field_string(root, "timezone", submission.network.timezone, sizeof(submission.network.timezone)) &&
        field_number(root, "brightness", 10, 100, &brightness) &&
        field_number(root, "intervalMs", 3000, 3600000, &submission.preferences.interval_ms) &&
        field_number(root, "idleMs", 0, 3600000, &submission.preferences.idle_ms));
    if (valid && !submission.forget_network) {
        submission.preferences.version = 1;
        submission.preferences.brightness = brightness;
        submission.preferences.autorotate = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "autorotate"));
        submission.network.allow_insecure = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "allowInsecure"));
        submission.reset_pairing = pairing_recovery_required ||
            cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(root, "resetPairing"));
        valid = panel_settings_validate_network(&submission.network) == ESP_OK;
    }
    cJSON_Delete(root);
    esp_err_t submitted = valid ? submit_callback(&submission) : ESP_ERR_INVALID_ARG;
    memset(&submission, 0, sizeof(submission));
    if (submitted == ESP_ERR_INVALID_ARG)
        return json_response(request, "400 Bad Request", "{\"message\":\"Confira os campos, a senha Wi-Fi e o endereço HTTPS do servidor.\"}");
    if (submitted != ESP_OK)
        return json_response(request, "503 Service Unavailable", "{\"message\":\"Configuração ocupada. Tente novamente.\"}");
    return json_response(request, "202 Accepted", "{\"message\":\"Solicitação recebida. Confira a confirmação na tela do painel.\"}");
}

esp_err_t panel_provisioning_start(panel_setup_submit_cb_t callback, bool pairing_recovery) {
    if (server || !callback) return ESP_ERR_INVALID_STATE;
    submit_callback = callback;
    pairing_recovery_required = pairing_recovery;
    panel_client_random_hex(setup_token, 16);
    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.stack_size = 6144;
    config.max_open_sockets = 3;
    config.max_uri_handlers = 3;
    config.lru_purge_enable = true;
    config.recv_wait_timeout = 3;
    config.send_wait_timeout = 3;
    esp_err_t err = httpd_start(&server, &config);
    if (err != ESP_OK) return err;
    const httpd_uri_t handlers[] = {
        {.uri = "/", .method = HTTP_GET, .handler = page_get},
        {.uri = "/api/setup", .method = HTTP_POST, .handler = setup_post},
        {.uri = "/api/reset-network", .method = HTTP_POST, .handler = setup_post},
    };
    for (size_t i = 0; i < sizeof(handlers) / sizeof(handlers[0]); ++i) {
        err = httpd_register_uri_handler(server, &handlers[i]);
        if (err != ESP_OK) {
            panel_provisioning_stop();
            break;
        }
    }
    return err;
}

void panel_provisioning_stop(void) {
    if (server) httpd_stop(server);
    server = NULL;
    memset(setup_token, 0, sizeof(setup_token));
}
