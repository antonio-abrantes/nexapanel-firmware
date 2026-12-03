#include "panel_client.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_transport.h"
#include "esp_transport_ssl.h"
#include "esp_transport_tcp.h"
#include "esp_transport_ws.h"
#include "panel_metrics.h"
#include "panel_snapshot_cache.h"
#include "panel_theme.h"

#define MAX_MESSAGE_BYTES 4096
#define MAX_HTTP_BYTES 4096
#define IO_TIMEOUT_MS 5000

static const panel_network_config_t *configuration;
static panel_identity_t *identity;
static const char *device_id;
static panel_snapshot_available_cb_t snapshot_callback;
static panel_server_origin_t origin;
static esp_transport_handle_t transport;
static esp_transport_handle_t websocket;
static char *message_buffer;
static size_t message_length;
static int frame_length;
static int frame_received;
static ws_transport_opcodes_t frame_opcode;
static bool frame_final;
static bool message_started;
static char control_buffer[125];
static bool welcomed;
static bool storage_error;
static panel_theme_request_t theme_request;
static char session_id[PANEL_ID_SIZE];
static uint32_t sent_sequence;
static uint32_t received_sequence;
static bool received_sequence_set;
static uint32_t heartbeat_ms = 15000;
static uint32_t offline_ms = 45000;
static uint32_t negotiated_message_bytes = MAX_MESSAGE_BYTES;
static uint32_t retry_ms = 1000;
static int64_t retry_at;
static int64_t pairing_deadline;
static int64_t last_received_at;
static int64_t last_sent_at;
static panel_client_state_t retry_state = PANEL_CLIENT_OFFLINE;
static panel_action_result_t last_action_result;
static bool action_result_pending;
static panel_pc_result_t last_pc_result;
static bool pc_result_pending;

typedef struct {
    char *data;
    size_t length;
    bool overflow;
} http_response_t;

void panel_client_random_hex(char *destination, size_t bytes) {
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < bytes; ++i) {
        uint8_t value = (uint8_t)esp_random();
        destination[i * 2] = hex[value >> 4];
        destination[i * 2 + 1] = hex[value & 15];
    }
    destination[bytes * 2] = '\0';
}

static bool json_string(const cJSON *object, const char *key, char *output, size_t capacity, bool identifier) {
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsString(value) || !value->valuestring) return false;
    size_t length = strlen(value->valuestring);
    if (!length || length >= capacity) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)value->valuestring[i];
        if (c < 33 || c > 126 || (identifier && !isalnum(c) && c != '-' && c != '_')) return false;
    }
    memcpy(output, value->valuestring, length + 1);
    return true;
}

static bool json_integer(const cJSON *object, const char *key, uint32_t minimum, uint32_t maximum, uint32_t *output) {
    const cJSON *value = cJSON_GetObjectItemCaseSensitive(object, key);
    if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || value->valuedouble < minimum || value->valuedouble > maximum) return false;
    uint32_t integer = (uint32_t)value->valuedouble;
    if ((double)integer != value->valuedouble) return false;
    *output = integer;
    return true;
}

static cJSON *parse_json(const char *text, size_t length) {
    unsigned depth = 0;
    bool quoted = false, escaped = false;
    for (size_t i = 0; i < length; ++i) {
        char c = text[i];
        if (c == '\0') return NULL;
        if (quoted) {
            if (escaped) escaped = false;
            else if (c == '\\') escaped = true;
            else if (c == '"') quoted = false;
        } else if (c == '"') quoted = true;
        else if (c == '{' || c == '[') {
            if (++depth > 16) return NULL;
        } else if (c == '}' || c == ']') {
            if (!depth) return NULL;
            --depth;
        }
    }
    if (depth || quoted) return NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(text, length + 1, NULL, true);
    if (root && !cJSON_IsObject(root)) {
        cJSON_Delete(root);
        root = NULL;
    }
    return root;
}

static bool save_identity(void) {
    if (panel_settings_save_identity(identity) != ESP_OK) {
        storage_error = true;
        return false;
    }
    return true;
}

static void block_identity(panel_auth_block_t reason) {
    identity->blocked = reason;
    panel_metrics_clear(true);
    save_identity();
}

void panel_client_close(void) {
    theme_request = (panel_theme_request_t){0};
    if (welcomed) panel_metrics_clear(false);
    if (websocket) {
        esp_transport_close(websocket);
        esp_transport_destroy(websocket);
        websocket = NULL;
    }
    if (transport) {
        esp_transport_destroy(transport);
        transport = NULL;
    }
    free(message_buffer);
    message_buffer = NULL;
    message_length = 0;
    frame_length = frame_received = 0;
    message_started = false;
    welcomed = false;
    action_result_pending = false;
    pc_result_pending = false;
    session_id[0] = '\0';
}

void panel_client_init(const panel_network_config_t *network, panel_identity_t *saved_identity,
                       const char *stable_device_id, panel_snapshot_available_cb_t callback) {
    panel_client_close();
    panel_metrics_clear(true);
    configuration = network;
    identity = saved_identity;
    device_id = stable_device_id;
    snapshot_callback = callback;
    storage_error = false;
    retry_ms = 1000;
    retry_at = 0;
    retry_state = PANEL_CLIENT_OFFLINE;
    pairing_deadline = 0;
    if (!panel_settings_parse_origin(network, &origin)) storage_error = true;
    if (identity->exchange_started && !identity->token[0]) block_identity(PANEL_AUTH_EXCHANGE_LOST);
}

static void backoff(int64_t now) {
    panel_client_close();
    now = esp_timer_get_time() / 1000;
    retry_state = PANEL_CLIENT_OFFLINE;
    uint32_t jitter = esp_random() % (retry_ms / 4 + 1);
    uint32_t delay = retry_ms + jitter;
    if (delay > 30000) delay = 30000;
    retry_at = now + delay;
    retry_ms = retry_ms < 15000 ? retry_ms * 2 : 30000;
}

static esp_err_t http_event(esp_http_client_event_t *event) {
    http_response_t *response = event->user_data;
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
        if ((size_t)event->data_len > MAX_HTTP_BYTES - response->length) {
            response->overflow = true;
            return ESP_FAIL;
        }
        memcpy(response->data + response->length, event->data, event->data_len);
        response->length += event->data_len;
    }
    return ESP_OK;
}

static cJSON *request(esp_http_client_method_t method, const char *path, const char *authorization,
                      const cJSON *body, bool idempotent, int *status) {
    *status = 0;
    char url[PANEL_SERVER_URL_SIZE + 160];
    if (snprintf(url, sizeof(url), "%s%s", configuration->server_url, path) >= sizeof(url)) return NULL;
    http_response_t response = {.data = calloc(1, MAX_HTTP_BYTES + 1)};
    if (!response.data) return NULL;
    char *serialized = body ? cJSON_PrintUnformatted(body) : NULL;
    if (body && !serialized) {
        free(response.data);
        return NULL;
    }
    esp_http_client_config_t config = {
        .url = url, .method = method, .timeout_ms = IO_TIMEOUT_MS,
        .disable_auto_redirect = true, .max_authorization_retries = -1,
        .event_handler = http_event, .user_data = &response,
        .buffer_size = 1024, .buffer_size_tx = 1024,
        .crt_bundle_attach = origin.tls ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    cJSON *result = NULL;
    if (client) {
        char header[PANEL_TOKEN_SIZE + 8];
        esp_err_t err = esp_http_client_set_header(client, "Accept", "application/json");
        if (err == ESP_OK && authorization) {
            snprintf(header, sizeof(header), "Bearer %s", authorization);
            err = esp_http_client_set_header(client, "Authorization", header);
        }
        if (err == ESP_OK && idempotent) err = esp_http_client_set_header(client, "Idempotency-Key", identity->request_id);
        if (err == ESP_OK && serialized) {
            err = esp_http_client_set_header(client, "Content-Type", "application/json");
            if (err == ESP_OK) err = esp_http_client_set_post_field(client, serialized, strlen(serialized));
        }
        if (err == ESP_OK) err = esp_http_client_perform(client);
        if (err == ESP_OK && !response.overflow) {
            *status = esp_http_client_get_status_code(client);
            response.data[response.length] = '\0';
            result = parse_json(response.data, response.length);
        }
        esp_http_client_cleanup(client);
    }
    free(serialized);
    free(response.data);
    return result;
}

static panel_client_state_t pairing_step(int64_t now) {
    if (!identity->request_secret[0]) {
        panel_client_random_hex(identity->request_secret, 32);
        panel_client_random_hex(identity->request_id, 16);
        if (!save_identity()) return PANEL_CLIENT_STORAGE_ERROR;
    }
    int status;
    if (!identity->pairing_id[0]) {
        cJSON *body = cJSON_CreateObject();
        if (!body) {
            backoff(now);
            return PANEL_CLIENT_OFFLINE;
        }
        cJSON_AddStringToObject(body, "kind", "panel");
        cJSON_AddStringToObject(body, "deviceId", device_id);
        cJSON_AddStringToObject(body, "name", configuration->name);
        cJSON_AddStringToObject(body, "requestSecret", identity->request_secret);
        cJSON_AddNumberToObject(body, "protocolVersion", 1);
        cJSON *response = request(HTTP_METHOD_POST, "/api/v1/pairings", NULL, body, true, &status);
        cJSON_Delete(body);
        bool valid = status >= 200 && status < 300 && response &&
            json_string(response, "id", identity->pairing_id, sizeof(identity->pairing_id), true) &&
            json_string(response, "code", identity->pairing_code, sizeof(identity->pairing_code), true) &&
            json_integer(response, "expiresInSeconds", 1, 600, &identity->expires_in_seconds);
        cJSON_Delete(response);
        if (!valid) {
            identity->pairing_id[0] = identity->pairing_code[0] = '\0';
            if (status == 409 || status == 410) block_identity(PANEL_AUTH_EXPIRED);
            backoff(now);
            if (status == 404 || (status >= 200 && status < 300)) retry_state = PANEL_CLIENT_PROTOCOL_ERROR;
            return retry_state;
        }
        if (!save_identity()) return PANEL_CLIENT_STORAGE_ERROR;
        pairing_deadline = esp_timer_get_time() / 1000 + (int64_t)identity->expires_in_seconds * 1000;
        retry_at = esp_timer_get_time() / 1000 + 3000;
        retry_state = PANEL_CLIENT_PAIRING;
        return PANEL_CLIENT_PAIRING;
    }
    if (!pairing_deadline) pairing_deadline = now + (int64_t)identity->expires_in_seconds * 1000;
    if (now >= pairing_deadline) {
        block_identity(PANEL_AUTH_EXPIRED);
        return PANEL_CLIENT_EXPIRED;
    }
    char path[160];
    snprintf(path, sizeof(path), "/api/v1/pairings/%s/status", identity->pairing_id);
    cJSON *response = request(HTTP_METHOD_GET, path, identity->request_secret, NULL, false, &status);
    char state[24] = {0};
    bool valid = status == 200 && response && json_string(response, "status", state, sizeof(state), true);
    cJSON_Delete(response);
    if (status == 410 || status == 404) block_identity(PANEL_AUTH_EXPIRED);
    if (status == 401 || status == 403) block_identity(PANEL_AUTH_REJECTED);
    if (!valid) {
        backoff(now);
        return PANEL_CLIENT_OFFLINE;
    }
    if (strcmp(state, "expired") == 0) {
        block_identity(PANEL_AUTH_EXPIRED);
        return PANEL_CLIENT_EXPIRED;
    }
    if (strcmp(state, "rejected") == 0 || strcmp(state, "revoked") == 0) {
        block_identity(PANEL_AUTH_REJECTED);
        return PANEL_CLIENT_REJECTED;
    }
    if (strcmp(state, "pending") == 0) {
        retry_ms = 1000;
        retry_at = esp_timer_get_time() / 1000 + 3000;
        retry_state = PANEL_CLIENT_PAIRING;
        return PANEL_CLIENT_PAIRING;
    }
    if (strcmp(state, "approved") != 0) {
        backoff(now);
        retry_state = PANEL_CLIENT_PROTOCOL_ERROR;
        return PANEL_CLIENT_PROTOCOL_ERROR;
    }
    identity->exchange_started = true;
    if (!save_identity()) return PANEL_CLIENT_STORAGE_ERROR;
    snprintf(path, sizeof(path), "/api/v1/pairings/%s/exchange", identity->pairing_id);
    cJSON *body = cJSON_CreateObject();
    if (!body) {
        block_identity(PANEL_AUTH_EXCHANGE_LOST);
        return PANEL_CLIENT_EXCHANGE_LOST;
    }
    response = request(HTTP_METHOD_POST, path, identity->request_secret, body, false, &status);
    cJSON_Delete(body);
    char token[PANEL_TOKEN_SIZE] = {0}, panel_id[PANEL_ID_SIZE] = {0};
    valid = status == 200 && response && json_string(response, "credential", token, sizeof(token), false) &&
        json_string(response, "panelId", panel_id, sizeof(panel_id), true);
    cJSON_Delete(response);
    if (!valid) {
        block_identity(PANEL_AUTH_EXCHANGE_LOST);
        return PANEL_CLIENT_EXCHANGE_LOST;
    }
    panel_settings_default_identity(identity, configuration->server_url);
    memcpy(identity->token, token, sizeof(token));
    memcpy(identity->panel_id, panel_id, sizeof(panel_id));
    memset(token, 0, sizeof(token));
    if (!save_identity()) return PANEL_CLIENT_STORAGE_ERROR;
    retry_ms = 1000;
    retry_at = 0;
    return PANEL_CLIENT_CONNECTING;
}

static bool send_message(const char *type, cJSON *payload) {
    if (!payload || sent_sequence == UINT32_MAX) {
        cJSON_Delete(payload);
        return false;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        cJSON_Delete(payload);
        return false;
    }
    char id[33];
    panel_client_random_hex(id, 16);
    cJSON_AddNumberToObject(root, "protocolVersion", 1);
    cJSON_AddStringToObject(root, "type", type);
    cJSON_AddStringToObject(root, "messageId", id);
    cJSON_AddNumberToObject(root, "sequence", ++sent_sequence);
    if (welcomed) cJSON_AddStringToObject(root, "sessionId", session_id);
    cJSON_AddItemToObject(root, "payload", payload);
    char *text = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!text) return false;
    size_t length = strlen(text);
    int sent = length <= negotiated_message_bytes
        ? esp_transport_ws_send_raw(websocket, WS_TRANSPORT_OPCODES_TEXT | WS_TRANSPORT_OPCODES_FIN,
                                    text, length, IO_TIMEOUT_MS) : -1;
    free(text);
    if (sent != length) return false;
    last_sent_at = esp_timer_get_time() / 1000;
    return true;
}

static bool send_hello(void) {
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return false;
    cJSON_AddStringToObject(payload, "appVersion", esp_app_get_description()->version);
    cJSON_AddStringToObject(payload, "deviceId", device_id);
    cJSON_AddStringToObject(payload, "board", "esp32-2432s028r");
    cJSON *capabilities = cJSON_AddObjectToObject(payload, "capabilities");
    cJSON_AddBoolToObject(capabilities, "display", true);
    cJSON_AddBoolToObject(capabilities, "touch", true);
    cJSON_AddBoolToObject(capabilities, "snapshots", true);
    cJSON_AddBoolToObject(capabilities, "layoutModes", true);
    cJSON_AddBoolToObject(capabilities, "computerMonitor", true);
    cJSON_AddBoolToObject(capabilities, "computerTemperatures", true);
    cJSON_AddBoolToObject(capabilities, "computerAverageTemperature", true);
    cJSON_AddBoolToObject(capabilities, "computerThermalHeadroom", true);
    cJSON_AddBoolToObject(capabilities, "computerTjMax", true);
    cJSON_AddBoolToObject(capabilities, "computerControls", true);
    cJSON_AddBoolToObject(capabilities, "actionSwitches", true);
    cJSON_AddBoolToObject(capabilities, "progressArc", true);
    cJSON_AddBoolToObject(capabilities, "logicalCpu", true);
    cJSON *schema_versions = cJSON_AddArrayToObject(capabilities, "schemaVersions");
    cJSON *catalog_versions = cJSON_AddArrayToObject(capabilities, "catalogVersions");
    cJSON *widgets = cJSON_AddArrayToObject(capabilities, "widgets");
    cJSON_AddItemToArray(schema_versions, cJSON_CreateNumber(1));
    cJSON_AddItemToArray(catalog_versions, cJSON_CreateNumber(1));
    for (unsigned i = 0; i < PANEL_WIDGET_COUNT; ++i)
        cJSON_AddItemToArray(widgets, cJSON_CreateString(panel_widget_names[i]));
    cJSON *limits = cJSON_AddObjectToObject(payload, "limits");
    cJSON_AddNumberToObject(limits, "maxMessageBytes", MAX_MESSAGE_BYTES);
    cJSON_AddNumberToObject(limits, "width", PANEL_VIEW_WIDTH);
    cJSON_AddNumberToObject(limits, "height", PANEL_VIEW_HEIGHT);
    cJSON_AddNumberToObject(limits, "maxSnapshotBytes", PANEL_SNAPSHOT_BYTES);
    cJSON_AddNumberToObject(limits, "maxPages", PANEL_SNAPSHOT_PAGES);
    cJSON_AddNumberToObject(limits, "maxWidgets", PANEL_SNAPSHOT_WIDGETS);
    cJSON_AddNumberToObject(limits, "maxWidgetsPerPage", PANEL_SNAPSHOT_PAGE_WIDGETS);
    cJSON_AddNumberToObject(limits, "maxStructuralTokens", PANEL_SNAPSHOT_TOKENS);
    cJSON_AddNumberToObject(limits, "maxLogicalProcessors", PANEL_LOGICAL_PROCESSORS);
    return send_message("hello", payload);
}

bool panel_client_take_theme_request(panel_theme_request_t *request) {
    if (!theme_request.revision) return false;
    *request = theme_request;
    theme_request.revision = 0;
    return true;
}

bool panel_client_report_theme(const panel_theme_report_t *report) {
    if (!welcomed) return false;
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return false;
    if (!cJSON_AddNumberToObject(payload, "revision", report->revision) ||
        !cJSON_AddStringToObject(payload, "activeThemeId", report->active_id) ||
        !cJSON_AddBoolToObject(payload, "applied", report->applied)) {
        cJSON_Delete(payload);
        return false;
    }
    return send_message("appearance.report", payload);
}

static bool snapshot_reference(const cJSON *payload, panel_snapshot_reference_t *reference) {
    if (!json_string(payload, "profileId", reference->profile_id, sizeof(reference->profile_id), true) ||
        !json_string(payload, "snapshotHash", reference->hash, sizeof(reference->hash), false) ||
        strlen(reference->hash) != 64 || !json_integer(payload, "revision", 1, INT32_MAX, &reference->revision))
        return false;
    for (size_t i = 0; i < 64; ++i) if (!isxdigit((unsigned char)reference->hash[i])) return false;
    return true;
}

static void add_snapshot_reference(cJSON *payload, const panel_snapshot_reference_t *reference) {
    cJSON_AddStringToObject(payload, "profileId", reference->profile_id);
    cJSON_AddNumberToObject(payload, "revision", reference->revision);
    cJSON_AddStringToObject(payload, "snapshotHash", reference->hash);
}

bool panel_client_snapshot_report(const panel_snapshot_reference_t *reference, const char *error) {
    if (!welcomed) return false;
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return false;
    add_snapshot_reference(payload, reference);
    if (error) cJSON_AddStringToObject(payload, "code", error);
    return send_message(error ? "snapshot.rejected" : "snapshot.applied", payload);
}

bool panel_client_send_action(const panel_action_request_t *action) {
    if (!welcomed) return false;
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return false;
    add_snapshot_reference(payload, &action->reference);
    cJSON_AddStringToObject(payload, "requestId", action->request_id);
    cJSON_AddStringToObject(payload, "actionId", action->action_id);
    if (action->target != PANEL_ACTION_ONCE)
        cJSON_AddStringToObject(payload, "targetState", action->target == PANEL_ACTION_ON ? "on" : "off");
    if (action->confirmation_id[0]) {
        cJSON_AddStringToObject(payload, "confirmationId", action->confirmation_id);
        return send_message("action.confirm", payload);
    }
    return send_message("action.request", payload);
}

bool panel_client_take_action_result(panel_action_result_t *result) {
    if (!action_result_pending) return false;
    *result = last_action_result;
    action_result_pending = false;
    return true;
}

bool panel_client_send_command(const panel_pc_request_t *request) {
    if (!welcomed || request->command >= PANEL_PC_COMMAND_COUNT ||
        request->expires_at <= esp_timer_get_time() / 1000) return false;
    const panel_command_access_t access = panel_metrics_command_access(request->source_id);
    if (access.epoch != request->session_epoch || strcmp(access.computer_id, request->computer_id) ||
        !(access.commands & (1u << request->command))) return false;
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return false;
    cJSON *params = cJSON_AddObjectToObject(payload, "params");
    if (!params) {
        cJSON_Delete(payload);
        return false;
    }
    cJSON_AddStringToObject(payload, "sourceId", request->source_id);
    cJSON_AddStringToObject(payload, "computerId", request->computer_id);
    cJSON_AddStringToObject(payload, "requestId", request->request_id);
    cJSON_AddStringToObject(payload, "command", panel_pc_command_names[request->command]);
    if (request->command == PANEL_PC_VOLUME) cJSON_AddNumberToObject(params, "percent", request->value);
    if (request->command == PANEL_PC_MUTE) cJSON_AddBoolToObject(params, "mute", request->value != 0);
    return send_message("command.request", payload);
}

bool panel_client_take_command_result(panel_pc_result_t *result) {
    if (!pc_result_pending) return false;
    *result = last_pc_result;
    pc_result_pending = false;
    return true;
}

static bool command_access(const cJSON *payload) {
    char source[PANEL_ID_SIZE], computer[PANEL_ID_SIZE] = "";
    const cJSON *target = cJSON_GetObjectItemCaseSensitive(payload, "computerId");
    const cJSON *commands = cJSON_GetObjectItemCaseSensitive(payload, "commands");
    if (!json_string(payload, "sourceId", source, sizeof(source), true) || !cJSON_IsArray(commands) ||
        (!cJSON_IsNull(target) && !json_string(payload, "computerId", computer, sizeof(computer), true))) return false;
    uint8_t mask = 0;
    const cJSON *item;
    cJSON_ArrayForEach(item, commands) {
        if (!cJSON_IsString(item)) return false;
        unsigned index = 0;
        while (index < PANEL_PC_COMMAND_COUNT && strcmp(panel_pc_command_names[index], item->valuestring)) ++index;
        if (index == PANEL_PC_COMMAND_COUNT || (mask & (1u << index))) return false;
        mask |= 1u << index;
    }
    if (mask && !computer[0]) return false;
    panel_metrics_set_command_access(source, computer, mask);
    return true;
}

panel_snapshot_t *panel_client_snapshot_download(const panel_snapshot_reference_t *reference, bool automations,
                                                 char **downloaded_body, size_t *downloaded_size, const char **error) {
    *downloaded_body = NULL;
    *downloaded_size = 0;
    *error = "unavailable";
    if (!welcomed || !identity->panel_id[0] || !identity->token[0]) return NULL;
    char url[PANEL_SERVER_URL_SIZE + PANEL_ID_SIZE + 48];
    int length = snprintf(url, sizeof(url), "%s/api/v1/panels/%s/snapshot%s", configuration->server_url,
                          identity->panel_id, automations ? "?view=automations" : "");
    if (length < 0 || (size_t)length >= sizeof(url)) return NULL;
    const esp_http_client_config_t config = {
        .url = url, .method = HTTP_METHOD_GET, .timeout_ms = IO_TIMEOUT_MS,
        .disable_auto_redirect = true, .max_authorization_retries = -1,
        .buffer_size = 1024, .buffer_size_tx = 1024,
        .crt_bundle_attach = origin.tls ? esp_crt_bundle_attach : NULL,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) return NULL;
    char *body = NULL;
    panel_snapshot_t *snapshot = NULL;
    char authorization[PANEL_TOKEN_SIZE + 8];
    snprintf(authorization, sizeof(authorization), "Bearer %s", identity->token);
    const int64_t deadline = esp_timer_get_time() / 1000 + 15000;
    if (esp_http_client_set_header(client, "Authorization", authorization) != ESP_OK ||
        esp_http_client_set_header(client, "Accept", "application/json") != ESP_OK ||
        esp_http_client_open(client, 0) != ESP_OK) goto done;
    const int64_t content_length = esp_http_client_fetch_headers(client);
    int status = esp_http_client_get_status_code(client);
    if (status == 401) {
        block_identity(PANEL_AUTH_REVOKED);
        *error = "revoked";
        goto done;
    }
    if (status != 200 || content_length < 0) goto done;
    if (content_length > PANEL_SNAPSHOT_BYTES) { *error = "capacity_exceeded"; goto done; }
    const bool chunked = esp_http_client_is_chunked_response(client);
    size_t capacity = content_length > 0 ? content_length : PANEL_SNAPSHOT_BYTES;
    body = malloc(capacity + 1);
    if (!body) goto done;
    size_t size = 0;
    while (!esp_http_client_is_complete_data_received(client) || size == 0) {
        if (esp_timer_get_time() / 1000 >= deadline) goto done;
        int received = esp_http_client_read(client, body + size, capacity + (chunked ? 1 : 0) - size);
        if (received <= 0) break;
        size += received;
        if (size > capacity) { *error = "capacity_exceeded"; goto done; }
        if (!chunked && size == capacity) break;
    }
    if (!size || !esp_http_client_is_complete_data_received(client) ||
        (!chunked && content_length != (int64_t)size)) goto done;
    esp_http_client_cleanup(client);
    client = NULL;
    if (!panel_snapshot_verify_hash(body, size, reference->hash)) {
        *error = "hash_mismatch";
        goto done;
    }
    snapshot = panel_snapshot_parse(body, size, reference, error);
    if (snapshot) {
        *downloaded_body = body;
        *downloaded_size = size;
        body = NULL;
    }
done:
    if (client) esp_http_client_cleanup(client);
    free(body);
    return snapshot;
}

static bool connect_websocket(int64_t now) {
    negotiated_message_bytes = MAX_MESSAGE_BYTES;
    sent_sequence = received_sequence = 0;
    received_sequence_set = false;
    heartbeat_ms = 15000;
    offline_ms = 45000;
    transport = origin.tls ? esp_transport_ssl_init() : esp_transport_tcp_init();
    if (!transport) return false;
    if (origin.tls) esp_transport_ssl_crt_bundle_attach(transport, esp_crt_bundle_attach);
    websocket = esp_transport_ws_init(transport);
    message_buffer = malloc(MAX_MESSAGE_BYTES + 1);
    if (!websocket || !message_buffer) return false;
    char authorization[PANEL_TOKEN_SIZE + 8];
    snprintf(authorization, sizeof(authorization), "Bearer %s", identity->token);
    char catalog[193];
    char headers[256];
    panel_theme_catalog(catalog, sizeof(catalog));
    snprintf(headers, sizeof(headers), "X-NexaPanel-Factory-Automations: 1\r\nX-NexaPanel-Themes: %s\r\n", catalog);
    esp_transport_ws_config_t ws_config = {
        .ws_path = "/ws/v1/panels", .auth = authorization,
        .headers = headers,
        .user_agent = "NexaPanel", .propagate_control_frames = true,
    };
    if (esp_transport_ws_set_config(websocket, &ws_config) != ESP_OK) return false;
    if (esp_transport_connect(websocket, origin.host, origin.port, IO_TIMEOUT_MS) != 0) {
        int status = esp_transport_ws_get_upgrade_request_status(websocket);
        if (status == 401) block_identity(PANEL_AUTH_REVOKED);
        return false;
    }
    last_received_at = esp_timer_get_time() / 1000;
    return send_hello();
}

static bool handle_message(int64_t now) {
    message_buffer[message_length] = '\0';
    cJSON *root = parse_json(message_buffer, message_length);
    if (!root) return false;
    char type[40], incoming_session[PANEL_ID_SIZE], message_id[PANEL_ID_SIZE];
    uint32_t version, sequence;
    const cJSON *payload = cJSON_GetObjectItemCaseSensitive(root, "payload");
    bool valid = json_integer(root, "protocolVersion", 1, 1, &version) &&
        json_string(root, "type", type, sizeof(type), false) &&
        json_string(root, "messageId", message_id, sizeof(message_id), true) &&
        json_integer(root, "sequence", 0, UINT32_MAX, &sequence) && cJSON_IsObject(payload);
    if (valid && !welcomed && strcmp(type, "welcome") == 0) {
        valid = json_string(root, "sessionId", session_id, sizeof(session_id), true) &&
            json_integer(payload, "heartbeatIntervalMs", 1000, 30000, &heartbeat_ms) &&
            json_integer(payload, "offlineTimeoutMs", heartbeat_ms * 2, 90000, &offline_ms) &&
            json_integer(payload, "maxMessageBytes", 1024, MAX_MESSAGE_BYTES, &negotiated_message_bytes);
        if (valid) {
            welcomed = true;
            retry_ms = 1000;
        }
    } else if (valid && strcmp(type, "error") == 0 && !welcomed) {
        char code[40];
        valid = json_string(payload, "code", code, sizeof(code), true);
        if (valid && (strcmp(code, "revoked") == 0 || strcmp(code, "unauthorized") == 0)) block_identity(PANEL_AUTH_REVOKED);
        valid = false;
    } else if (valid && welcomed) {
        valid = json_string(root, "sessionId", incoming_session, sizeof(incoming_session), true) &&
            strcmp(incoming_session, session_id) == 0 &&
            (!received_sequence_set || sequence > received_sequence);
        if (valid && strcmp(type, "heartbeat") == 0) {
            valid = send_message("heartbeat.ack", cJSON_CreateObject());
        } else if (valid && strcmp(type, "heartbeat.ack") == 0) {
        } else if (valid && strcmp(type, "snapshot.available") == 0) {
            panel_snapshot_reference_t reference = {0};
            valid = snapshot_reference(payload, &reference);
            if (valid && snapshot_callback) snapshot_callback(&reference);
        } else if (valid && strcmp(type, "appearance.set") == 0) {
            panel_theme_request_t request = {0};
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(payload, "themeId");
            valid = json_integer(payload, "revision", 1, UINT32_MAX, &request.revision) &&
                (cJSON_IsNull(id) || json_string(payload, "themeId", request.preference.theme_id,
                                                sizeof(request.preference.theme_id), false)) &&
                panel_snapshot_cache_owner(identity, request.preference.owner);
            if (valid) theme_request = request;
        } else if (valid && strcmp(type, "metrics.update") == 0) {
            if (message_length <= 4096) panel_metrics_receive(payload, now);
        } else if (valid && strcmp(type, "command.access") == 0) {
            valid = message_length <= 2048 && command_access(payload);
        } else if (valid && strcmp(type, "command.result") == 0) {
            if (message_length <= 2048 &&
                json_string(payload, "requestId", last_pc_result.request_id, sizeof(last_pc_result.request_id), true) &&
                json_string(payload, "status", last_pc_result.status, sizeof(last_pc_result.status), true))
                pc_result_pending = true;
        } else if (valid && strcmp(type, "action.result") == 0) {
            panel_action_result_t result = {0};
            const cJSON *execution = cJSON_GetObjectItemCaseSensitive(payload, "execution");
            if (snapshot_reference(payload, &result.reference) &&
                json_string(payload, "requestId", result.request_id, sizeof(result.request_id), true) &&
                json_string(payload, "actionId", result.action_id, sizeof(result.action_id), true) &&
                json_string(execution, "status", result.status, sizeof(result.status), true) &&
                (strcmp(result.status, "confirmation_required") ||
                 json_string(payload, "confirmationId", result.confirmation_id, sizeof(result.confirmation_id), true))) {
                json_string(execution, "code", result.code, sizeof(result.code), true);
                last_action_result = result;
                action_result_pending = true;
            }
        } else if (valid && strcmp(type, "error") == 0) {
            char code[40];
            valid = json_string(payload, "code", code, sizeof(code), true);
            if (valid && (strcmp(code, "revoked") == 0 || strcmp(code, "unauthorized") == 0)) {
                block_identity(PANEL_AUTH_REVOKED);
                valid = false;
            }
        } else valid = false;
    } else valid = false;
    if (valid) {
        received_sequence = sequence;
        received_sequence_set = true;
        last_received_at = now;
    }
    cJSON_Delete(root);
    return valid;
}

static bool receive_frame(int64_t now) {
    char chunk[512];
    int received = esp_transport_read(websocket, chunk, sizeof(chunk), 100);
    if (received < 0) return false;
    ws_transport_opcodes_t opcode = esp_transport_ws_get_read_opcode(websocket);
    if (received == 0 && opcode == WS_TRANSPORT_OPCODES_NONE) return frame_length == 0;
    if (received == 0 && frame_length > 0) return false;
    if (!frame_length) {
        frame_opcode = opcode;
        frame_final = esp_transport_ws_get_fin_flag(websocket);
        frame_length = esp_transport_ws_get_read_payload_len(websocket);
        frame_received = 0;
        if (frame_length < 0) return false;
        if (opcode & 8) {
            if (!frame_final || frame_length > sizeof(control_buffer)) return false;
        } else {
            if (opcode == WS_TRANSPORT_OPCODES_TEXT) {
                if (message_started) return false;
                message_started = true;
                message_length = 0;
            } else if (opcode != WS_TRANSPORT_OPCODES_CONT || !message_started) return false;
            if ((size_t)frame_length > negotiated_message_bytes - message_length) return false;
        }
    }
    if (frame_received + received > frame_length) return false;
    if (frame_opcode & 8) {
        if (received) memcpy(control_buffer + frame_received, chunk, received);
    } else {
        if (received) memcpy(message_buffer + message_length, chunk, received);
        message_length += received;
    }
    frame_received += received;
    if (frame_received != frame_length) return true;
    frame_length = 0;
    if (frame_opcode == WS_TRANSPORT_OPCODES_CLOSE) return false;
    if (frame_opcode == WS_TRANSPORT_OPCODES_PING) {
        return esp_transport_ws_send_raw(websocket, WS_TRANSPORT_OPCODES_PONG | WS_TRANSPORT_OPCODES_FIN,
                                         control_buffer, frame_received, IO_TIMEOUT_MS) == frame_received;
    }
    if (frame_opcode == WS_TRANSPORT_OPCODES_PONG) return true;
    if (frame_opcode & 8) return false;
    if (frame_final) {
        message_started = false;
        return handle_message(now);
    }
    return true;
}

panel_client_state_t panel_client_step(bool wifi_ready, int64_t now) {
    if (storage_error) {
        panel_client_close();
        return PANEL_CLIENT_STORAGE_ERROR;
    }
    if (!wifi_ready) {
        panel_client_close();
        return PANEL_CLIENT_OFFLINE;
    }
    if (identity->blocked != PANEL_AUTH_ACTIVE) {
        panel_client_close();
        switch (identity->blocked) {
            case PANEL_AUTH_EXPIRED: return PANEL_CLIENT_EXPIRED;
            case PANEL_AUTH_REJECTED: return PANEL_CLIENT_REJECTED;
            case PANEL_AUTH_REVOKED: return PANEL_CLIENT_REVOKED;
            default: return PANEL_CLIENT_EXCHANGE_LOST;
        }
    }
    if (origin.tls && time(NULL) < 1704067200) return PANEL_CLIENT_CLOCK_WAIT;
    if (now < retry_at) return retry_state;
    if (!identity->token[0]) return pairing_step(now);
    if (!websocket) {
        if (!connect_websocket(now)) {
            backoff(now);
            return PANEL_CLIENT_OFFLINE;
        }
        return PANEL_CLIENT_CONNECTING;
    }
    if (!receive_frame(now)) {
        backoff(now);
        return PANEL_CLIENT_OFFLINE;
    }
    if (now - last_received_at > (welcomed ? offline_ms : 10000)) {
        backoff(now);
        return PANEL_CLIENT_OFFLINE;
    }
    if (welcomed && now - last_sent_at >= heartbeat_ms) {
        if (!send_message("heartbeat", cJSON_CreateObject())) {
            backoff(now);
            return PANEL_CLIENT_OFFLINE;
        }
    }
    return welcomed ? PANEL_CLIENT_CONNECTED : PANEL_CLIENT_CONNECTING;
}
