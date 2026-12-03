#include "panel_connectivity.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include "bootloader_random.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "panel_provisioning.h"
#include "panel_snapshot_cache.h"
#include "sdkconfig.h"

#define WIFI_READY BIT0
#define WIFI_CONNECTING BIT1
#define WIFI_AP_READY BIT2

static const char *TAG = "nexapanel-net";

typedef enum {COMMAND_SETUP, COMMAND_CANCEL, COMMAND_MODE, COMMAND_SUBMIT} command_kind_t;
typedef struct {
    command_kind_t kind;
    bool autorotate;
    panel_setup_submission_t submission;
} command_t;

static panel_network_config_t network;
static panel_preferences_t preferences;
static panel_identity_t identity;
static panel_connectivity_status_t public_status;
static panel_snapshot_reference_t pending_snapshot;
static bool snapshot_pending;
static panel_snapshot_t *staged_snapshot;
static panel_snapshot_reference_t pending_automations, applied_automations;
static bool automations_pending;
static int64_t automations_retry_at;
static panel_snapshot_t *staged_automations;
static panel_snapshot_slot_t staged_slot;
static bool snapshot_busy;
static SemaphoreHandle_t snapshot_guard;
static uint32_t snapshot_generation = 1;
static panel_snapshot_reference_t applied_snapshot, report_reference;
static const char *report_error;
static bool report_pending;
static panel_action_request_t pending_action_request;
static panel_action_result_t pending_action_result;
static bool action_request_pending, action_result_pending;
static panel_pc_request_t pending_pc_request;
static panel_pc_result_t pending_pc_result;
static bool pc_request_pending, pc_result_pending;
static panel_theme_request_t staged_theme;
static panel_theme_report_t staged_theme_report;
static uint32_t theme_revision;
static portMUX_TYPE status_lock = portMUX_INITIALIZER_UNLOCKED;
static QueueHandle_t commands;
static EventGroupHandle_t wifi_events;
static bool configured;
static bool storage_blocked;
static bool wifi_running;
static bool setup_active;
static bool submission_pending;
static bool applying;
static panel_setup_submission_t pending_submission;
static char stable_device_id[32];
static char setup_ssid[33];
static char setup_password[17], boot_setup_password[17];
static char detail[80];
static int64_t setup_deadline;
static int64_t apply_at;
static int64_t wifi_retry_at;
static int64_t wifi_deadline;
static uint32_t wifi_retry_ms = 1000;
static bool wifi_attempt_pending;

static int64_t milliseconds(void) { return esp_timer_get_time() / 1000; }

static esp_err_t network_failure(const char *stage, esp_err_t err) {
    snprintf(detail, sizeof(detail), "Wi-Fi %s: %s", stage, esp_err_to_name(err));
    ESP_LOGE(TAG, "Falha em %s: %s (%d); heap=%u maior_bloco=%u", stage,
             esp_err_to_name(err), (int)err,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    return err;
}

void panel_connectivity_get_status(panel_connectivity_status_t *status) {
    portENTER_CRITICAL(&status_lock);
    *status = public_status;
    portEXIT_CRITICAL(&status_lock);
}

static void invalidate_snapshots(void) {
    xSemaphoreTake(snapshot_guard, portMAX_DELAY);
    portENTER_CRITICAL(&status_lock);
    ++snapshot_generation;
    panel_snapshot_t *discarded = staged_snapshot;
    panel_snapshot_t *discarded_automations = staged_automations;
    staged_snapshot = NULL;
    staged_automations = NULL;
    automations_pending = false;
    applied_automations = (panel_snapshot_reference_t){0};
    snapshot_busy = false;
    snapshot_pending = report_pending = action_request_pending = action_result_pending = false;
    pc_request_pending = pc_result_pending = false;
    staged_theme.revision = staged_theme_report.revision = theme_revision = 0;
    applied_snapshot = (panel_snapshot_reference_t){0};
    portEXIT_CRITICAL(&status_lock);
    panel_snapshot_cache_select(NULL);
    xSemaphoreGive(snapshot_guard);
    panel_snapshot_free(discarded);
    panel_snapshot_free(discarded_automations);
}

static void publish(panel_network_state_t state) {
    if (state == PANEL_NETWORK_REVOKED && public_status.state != state) invalidate_snapshots();
    panel_connectivity_status_t status = {
        .state = state, .preferences = preferences, .configured = configured,
        .clock_ready = time(NULL) >= 1704067200, .setup_active = setup_active,
        .development = network.allow_insecure && strncasecmp(network.server_url, "http://", 7) == 0,
    };
    if (setup_active) {
        snprintf(status.setup_ssid, sizeof(status.setup_ssid), "%s", setup_ssid);
        snprintf(status.setup_password, sizeof(status.setup_password), "%s", setup_password);
        int64_t remaining = setup_deadline - milliseconds();
        status.setup_seconds_left = remaining > 0 ? (remaining + 999) / 1000 : 0;
    }
    snprintf(status.pairing_code, sizeof(status.pairing_code), "%s", identity.pairing_code);
    snprintf(status.detail, sizeof(status.detail), "%s", detail);
    portENTER_CRITICAL(&status_lock);
    public_status = status;
    if (state != PANEL_NETWORK_CONNECTED) {
        snapshot_pending = automations_pending = action_request_pending = pc_request_pending = false;
        staged_theme.revision = staged_theme_report.revision = theme_revision = 0;
    }
    portEXIT_CRITICAL(&status_lock);
}

bool panel_connectivity_take_theme_request(panel_theme_request_t *request, uint32_t *generation) {
    portENTER_CRITICAL(&status_lock);
    *generation = snapshot_generation;
    bool ready = staged_theme.revision != 0;
    if (ready) {
        *request = staged_theme;
        staged_theme.revision = 0;
    }
    portEXIT_CRITICAL(&status_lock);
    return ready;
}

void panel_connectivity_report_theme(const panel_theme_report_t *report, uint32_t generation) {
    portENTER_CRITICAL(&status_lock);
    if (generation == snapshot_generation && report->revision == theme_revision)
        staged_theme_report = *report;
    portEXIT_CRITICAL(&status_lock);
}

static void service_theme(void) {
    panel_theme_request_t request;
    panel_theme_report_t report;
    const bool received = panel_client_take_theme_request(&request);
    portENTER_CRITICAL(&status_lock);
    if (received) {
        staged_theme = request;
        theme_revision = request.revision;
        staged_theme_report.revision = 0;
    }
    report = staged_theme_report;
    staged_theme_report.revision = 0;
    const uint32_t generation = snapshot_generation;
    portEXIT_CRITICAL(&status_lock);
    if (report.revision && !panel_client_report_theme(&report)) {
        portENTER_CRITICAL(&status_lock);
        if (generation == snapshot_generation && !staged_theme_report.revision)
            staged_theme_report = report;
        portEXIT_CRITICAL(&status_lock);
    }
}

static void snapshot_available(const panel_snapshot_reference_t *reference) {
    portENTER_CRITICAL(&status_lock);
    const char prefix[] = "layout-automation-";
    if (strncmp(reference->profile_id, prefix, sizeof(prefix) - 1) == 0) {
        pending_automations = *reference;
        automations_pending = true;
        automations_retry_at = 0;
    } else {
        pending_snapshot = *reference;
        snapshot_pending = true;
    }
    portEXIT_CRITICAL(&status_lock);
}

panel_snapshot_t *panel_connectivity_take_snapshot(uint32_t *generation) {
    portENTER_CRITICAL(&status_lock);
    *generation = snapshot_generation;
    panel_snapshot_t *snapshot = staged_snapshot;
    staged_snapshot = NULL;
    portEXIT_CRITICAL(&status_lock);
    return snapshot;
}

panel_snapshot_t *panel_connectivity_take_automations(void) {
    portENTER_CRITICAL(&status_lock);
    panel_snapshot_t *snapshot = staged_automations;
    staged_automations = NULL;
    portEXIT_CRITICAL(&status_lock);
    return snapshot;
}

void panel_connectivity_apply_automations(const panel_snapshot_t *snapshot) {
    portENTER_CRITICAL(&status_lock);
    if (snapshot->generation == snapshot_generation) applied_automations = snapshot->reference;
    portEXIT_CRITICAL(&status_lock);
}

esp_err_t panel_connectivity_snapshot_commit(const panel_snapshot_t *snapshot) {
    xSemaphoreTake(snapshot_guard, portMAX_DELAY);
    portENTER_CRITICAL(&status_lock);
    bool can_commit = snapshot_busy && snapshot->generation == snapshot_generation;
    panel_snapshot_slot_t slot = staged_slot;
    portEXIT_CRITICAL(&status_lock);
    esp_err_t err = can_commit ? panel_snapshot_cache_commit(&slot) : ESP_ERR_INVALID_STATE;
    xSemaphoreGive(snapshot_guard);
    if (err != ESP_OK) ESP_LOGW(TAG, "Falha no commit do snapshot: %s", esp_err_to_name(err));
    return err;
}

void panel_connectivity_snapshot_result(const panel_snapshot_t *snapshot, const char *error) {
    portENTER_CRITICAL(&status_lock);
    if (snapshot->generation == snapshot_generation) {
        snapshot_busy = false;
        if (!error) applied_snapshot = snapshot->reference;
        report_reference = snapshot->reference;
        report_error = error;
        report_pending = true;
    }
    portEXIT_CRITICAL(&status_lock);
}

bool panel_connectivity_send_action(const panel_action_request_t *request) {
    portENTER_CRITICAL(&status_lock);
    bool accepted = public_status.state == PANEL_NETWORK_CONNECTED && request->generation == snapshot_generation &&
        !action_request_pending && (panel_snapshot_same(&applied_snapshot, &request->reference) ||
            panel_snapshot_same(&applied_automations, &request->reference));
    if (accepted) {
        pending_action_request = *request;
        action_request_pending = true;
    }
    portEXIT_CRITICAL(&status_lock);
    return accepted;
}

bool panel_connectivity_take_action_result(panel_action_result_t *result) {
    portENTER_CRITICAL(&status_lock);
    bool available = action_result_pending;
    if (available) *result = pending_action_result;
    action_result_pending = false;
    portEXIT_CRITICAL(&status_lock);
    return available;
}

bool panel_connectivity_send_command(const panel_pc_request_t *request) {
    portENTER_CRITICAL(&status_lock);
    bool accepted = public_status.state == PANEL_NETWORK_CONNECTED && !pc_request_pending;
    if (accepted) {
        pending_pc_request = *request;
        pc_request_pending = true;
    }
    portEXIT_CRITICAL(&status_lock);
    return accepted;
}

bool panel_connectivity_take_command_result(panel_pc_result_t *result) {
    portENTER_CRITICAL(&status_lock);
    bool available = pc_result_pending;
    if (available) *result = pending_pc_result;
    pc_result_pending = false;
    portEXIT_CRITICAL(&status_lock);
    return available;
}

static void service_panel(void) {
    panel_snapshot_reference_t announced, report, applied;
    panel_action_request_t action;
    panel_pc_request_t pc;
    const char *error;
    int64_t now = milliseconds();
    portENTER_CRITICAL(&status_lock);
    bool automations = !snapshot_pending && automations_pending && !staged_automations && now >= automations_retry_at;
    bool download = !snapshot_busy && (snapshot_pending || automations);
    bool notify = report_pending;
    bool send_action = action_request_pending;
    bool send_pc = pc_request_pending;
    announced = automations ? pending_automations : pending_snapshot;
    applied = automations ? applied_automations : applied_snapshot;
    report = report_reference;
    action = pending_action_request;
    pc = pending_pc_request;
    error = report_error;
    if (download) {
        if (automations) automations_pending = false;
        else snapshot_pending = false;
    }
    report_pending = action_request_pending = false;
    pc_request_pending = false;
    portEXIT_CRITICAL(&status_lock);
    if (notify && !panel_client_snapshot_report(&report, error)) {
        portENTER_CRITICAL(&status_lock);
        if (!report_pending) {
            report_reference = report;
            report_error = error;
            report_pending = true;
        }
        portEXIT_CRITICAL(&status_lock);
    }
    if (send_action) panel_client_send_action(&action);
    panel_pc_result_t pc_result;
    bool failed = send_pc && !panel_client_send_command(&pc);
    if (panel_client_take_command_result(&pc_result) || failed) {
        if (failed) {
            strcpy(pc_result.request_id, pc.request_id);
            strcpy(pc_result.status, "unavailable");
        }
        portENTER_CRITICAL(&status_lock);
        pending_pc_result = pc_result;
        pc_result_pending = true;
        portEXIT_CRITICAL(&status_lock);
    }
    panel_action_result_t action_result;
    if (panel_client_take_action_result(&action_result)) {
        portENTER_CRITICAL(&status_lock);
        pending_action_result = action_result;
        action_result_pending = true;
        portEXIT_CRITICAL(&status_lock);
    }
    if (!download) return;
    if (panel_snapshot_same(&announced, &applied)) {
        if (!automations) panel_client_snapshot_report(&announced, NULL);
        return;
    }
    uint8_t owner[PANEL_CACHE_OWNER_BYTES];
    if (strcmp(identity.server_url, network.server_url) || !panel_snapshot_cache_owner(&identity, owner)) return;
    size_t size;
    char *body;
    panel_snapshot_t *candidate = panel_client_snapshot_download(&announced, automations, &body, &size, &error);
    if (automations) {
        free(body);
        int64_t retry_at = milliseconds() + 5000;
        portENTER_CRITICAL(&status_lock);
        if (candidate) {
            candidate->generation = snapshot_generation;
            staged_automations = candidate;
        } else if (!automations_pending && strcmp(error, "revoked")) {
            automations_pending = true;
            automations_retry_at = retry_at;
        }
        portEXIT_CRITICAL(&status_lock);
        return;
    }
    if (!candidate) {
        ESP_LOGW(TAG, "Snapshot recusado (revisão %lu): %s", (unsigned long)announced.revision, error);
        panel_client_snapshot_report(&announced, error);
        return;
    }
    panel_snapshot_slot_t slot;
    esp_err_t err = panel_snapshot_cache_stage(owner, &candidate->reference, body, size, &slot);
    free(body);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Falha ao preparar cache da revisão %lu: %s", (unsigned long)announced.revision,
            esp_err_to_name(err));
        panel_snapshot_free(candidate);
        panel_client_snapshot_report(&announced, "unavailable");
        return;
    }
    portENTER_CRITICAL(&status_lock);
    candidate->generation = snapshot_generation;
    staged_snapshot = candidate;
    staged_slot = slot;
    snapshot_busy = true;
    portEXIT_CRITICAL(&status_lock);
}

static esp_err_t queue_command(command_kind_t kind, bool mode) {
    if (!commands) return ESP_ERR_INVALID_STATE;
    command_t command = {.kind = kind, .autorotate = mode};
    return xQueueSend(commands, &command, 0) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
}

esp_err_t panel_connectivity_open_setup(void) { return queue_command(COMMAND_SETUP, false); }
esp_err_t panel_connectivity_cancel_setup(void) { return queue_command(COMMAND_CANCEL, false); }
esp_err_t panel_connectivity_set_autorotate(bool enabled) { return queue_command(COMMAND_MODE, enabled); }

static esp_err_t submit_setup(const panel_setup_submission_t *submission) {
    portENTER_CRITICAL(&status_lock);
    bool accepted = public_status.setup_active && !submission_pending;
    if (accepted) submission_pending = true;
    portEXIT_CRITICAL(&status_lock);
    if (!accepted) return ESP_ERR_INVALID_STATE;
    command_t command = {.kind = COMMAND_SUBMIT, .submission = *submission};
    if (xQueueSend(commands, &command, 0) == pdTRUE) return ESP_OK;
    portENTER_CRITICAL(&status_lock);
    submission_pending = false;
    portEXIT_CRITICAL(&status_lock);
    return ESP_ERR_TIMEOUT;
}

static void release_submission(void) {
    portENTER_CRITICAL(&status_lock);
    submission_pending = false;
    portEXIT_CRITICAL(&status_lock);
}

static void wifi_event(void *argument, esp_event_base_t base, int32_t id, void *data) {
    if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        xEventGroupClearBits(wifi_events, WIFI_CONNECTING);
        xEventGroupSetBits(wifi_events, WIFI_READY);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        xEventGroupClearBits(wifi_events, WIFI_READY | WIFI_CONNECTING);
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_START) {
        xEventGroupSetBits(wifi_events, WIFI_AP_READY);
        ESP_LOGI(TAG, "AP_START: ponto de acesso iniciado");
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_AP_STOP) {
        xEventGroupClearBits(wifi_events, WIFI_AP_READY);
        ESP_LOGI(TAG, "AP_STOP: ponto de acesso encerrado");
    }
}

static void stop_wifi(void) {
    panel_client_close();
    if (wifi_running) esp_wifi_stop();
    wifi_running = false;
    wifi_attempt_pending = false;
    xEventGroupClearBits(wifi_events, WIFI_READY | WIFI_CONNECTING | WIFI_AP_READY);
}

static esp_err_t start_station(void) {
    stop_wifi();
    wifi_config_t wifi = {0};
    memcpy(wifi.sta.ssid, network.ssid, strlen(network.ssid));
    memcpy(wifi.sta.password, network.password, strlen(network.password));
    wifi.sta.threshold.authmode = network.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    wifi.sta.pmf_cfg.capable = true;
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    if (err == ESP_OK) err = esp_wifi_set_config(WIFI_IF_STA, &wifi);
    if (err == ESP_OK) err = esp_wifi_start();
    memset(&wifi, 0, sizeof(wifi));
    if (err != ESP_OK) return err;
    wifi_running = true;
    wifi_retry_ms = 1000;
    wifi_retry_at = milliseconds();
    wifi_deadline = 0;
    wifi_attempt_pending = false;
    setenv("TZ", network.timezone, 1);
    tzset();
    if (strcmp(identity.server_url, network.server_url) != 0) {
        panel_settings_default_identity(&identity, network.server_url);
        err = panel_settings_save_identity(&identity);
        if (err != ESP_OK) return err;
    }
    panel_client_init(&network, &identity, stable_device_id, snapshot_available);
    return ESP_OK;
}

static void stop_setup(void) {
    panel_provisioning_stop();
    setup_active = false;
    applying = false;
    memset(setup_password, 0, sizeof(setup_password));
    memset(&pending_submission, 0, sizeof(pending_submission));
    release_submission();
    stop_wifi();
    if (configured && !storage_blocked && start_station() != ESP_OK) {
        storage_blocked = true;
        snprintf(detail, sizeof(detail), "Falha ao recuperar a configuracao.");
    }
}

static void open_setup(void) {
    if (setup_active && (xEventGroupGetBits(wifi_events) & WIFI_AP_READY)) return;
    if (setup_active) stop_setup();
    stop_wifi();
    ESP_LOGI(TAG, "Abrindo setup Wi-Fi");
    const char *password = CONFIG_NEXAPANEL_SETUP_PASSWORD[0] ?
        CONFIG_NEXAPANEL_SETUP_PASSWORD : boot_setup_password;
    size_t password_length = strlen(password);
    if (password_length < 8 || password_length >= sizeof(setup_password)) {
        network_failure("senha setup", ESP_ERR_INVALID_ARG);
        stop_setup();
        return;
    }
    memcpy(setup_password, password, password_length + 1);
    wifi_config_t wifi = {0};
    size_t ssid_length = strnlen(setup_ssid, sizeof(setup_ssid));
    if (ssid_length == 0 || ssid_length > sizeof(wifi.ap.ssid)) {
        network_failure("nome setup", ESP_ERR_INVALID_ARG);
        stop_setup();
        return;
    }
    memcpy(wifi.ap.ssid, setup_ssid, ssid_length);
    memcpy(wifi.ap.password, setup_password, strlen(setup_password));
    wifi.ap.ssid_len = ssid_length;
    wifi.ap.channel = 1;
    wifi.ap.ssid_hidden = 0;
    wifi.ap.beacon_interval = 100;
    wifi.ap.max_connection = 2;
    wifi.ap.authmode = WIFI_AUTH_WPA2_PSK;
    wifi.ap.pmf_cfg.capable = true;
    const char *stage = "modo AP";
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_AP);
    if (err == ESP_OK) {
        stage = "configurar AP";
        err = esp_wifi_set_config(WIFI_IF_AP, &wifi);
    }
    if (err == ESP_OK) {
        stage = "iniciar AP";
        err = esp_wifi_start();
    }
    if (err == ESP_OK) {
        wifi_running = true;
        stage = "evento AP";
        if (!(xEventGroupWaitBits(wifi_events, WIFI_AP_READY, pdFALSE, pdTRUE, pdMS_TO_TICKS(3000)) & WIFI_AP_READY))
            err = ESP_ERR_TIMEOUT;
    }
    if (err == ESP_OK) {
        stage = "consultar AP";
        err = esp_wifi_get_config(WIFI_IF_AP, &wifi);
        if (err == ESP_OK) ESP_LOGI(TAG, "AP confirmado: canal=%u oculto=%u ssid_bytes=%u",
                                   (unsigned)wifi.ap.channel, (unsigned)wifi.ap.ssid_hidden, (unsigned)wifi.ap.ssid_len);
    }
    memset(&wifi, 0, sizeof(wifi));
    if (err == ESP_OK) {
        stage = "portal HTTP";
        err = panel_provisioning_start(submit_setup, identity.blocked != PANEL_AUTH_ACTIVE);
    }
    if (err != ESP_OK) {
        network_failure(stage, err);
        stop_setup();
        return;
    }
    setup_active = true;
    setup_deadline = milliseconds() + (int64_t)CONFIG_NEXAPANEL_SETUP_TIMEOUT_SECONDS * 1000;
    detail[0] = '\0';
    ESP_LOGI(TAG, "Setup pronto em http://192.168.4.1; prazo=%u segundos",
             (unsigned)CONFIG_NEXAPANEL_SETUP_TIMEOUT_SECONDS);
    publish(PANEL_NETWORK_SETUP);
}

static void apply_submission(void) {
    panel_setup_submission_t *submission = &pending_submission;
    esp_err_t err;
    if (submission->forget_network) {
        err = panel_settings_forget_network();
        if (err == ESP_OK) {
            configured = false;
            memset(network.ssid, 0, sizeof(network.ssid));
            memset(network.password, 0, sizeof(network.password));
            snprintf(detail, sizeof(detail), "Rede removida. Preferencias e identidade preservadas.");
        }
        if (err != ESP_OK) snprintf(detail, sizeof(detail), "Falha ao remover a rede. Dados preservados.");
        applying = false;
        memset(submission, 0, sizeof(*submission));
        release_submission();
        return;
    }
    err = panel_settings_save_network(&submission->network);
    if (err == ESP_OK) {
        network = submission->network;
        configured = true;
        if (preferences.autorotate != submission->preferences.autorotate ||
            preferences.brightness != submission->preferences.brightness ||
            preferences.interval_ms != submission->preferences.interval_ms ||
            preferences.idle_ms != submission->preferences.idle_ms) {
            err = panel_settings_save_preferences(&submission->preferences);
            if (err == ESP_OK) preferences = submission->preferences;
        }
    }
    if (err == ESP_OK && (submission->reset_pairing || strcmp(identity.server_url, network.server_url) != 0)) {
        panel_settings_default_identity(&identity, network.server_url);
        err = panel_settings_save_identity(&identity);
        if (err == ESP_OK) invalidate_snapshots();
        if (err == ESP_OK && submission->reset_pairing) ESP_LOGI(TAG, "Novo pareamento solicitado pelo setup");
    }
    if (err != ESP_OK) {
        storage_blocked = true;
        snprintf(detail, sizeof(detail), "Falha ao salvar. Setup mantido; confira os dados.");
        applying = false;
        memset(submission, 0, sizeof(*submission));
        release_submission();
        return;
    }
    storage_blocked = false;
    detail[0] = '\0';
    stop_setup();
}

static panel_network_state_t client_state(panel_client_state_t state) {
    switch (state) {
        case PANEL_CLIENT_CLOCK_WAIT: return PANEL_NETWORK_CLOCK_WAIT;
        case PANEL_CLIENT_PAIRING: return PANEL_NETWORK_PAIRING;
        case PANEL_CLIENT_CONNECTING: return PANEL_NETWORK_SERVER_CONNECTING;
        case PANEL_CLIENT_CONNECTED: return PANEL_NETWORK_CONNECTED;
        case PANEL_CLIENT_REVOKED: return PANEL_NETWORK_REVOKED;
        case PANEL_CLIENT_EXPIRED: return PANEL_NETWORK_PAIRING_EXPIRED;
        case PANEL_CLIENT_REJECTED: return PANEL_NETWORK_PAIRING_REJECTED;
        case PANEL_CLIENT_EXCHANGE_LOST: return PANEL_NETWORK_EXCHANGE_LOST;
        case PANEL_CLIENT_STORAGE_ERROR: return PANEL_NETWORK_STORAGE_ERROR;
        case PANEL_CLIENT_PROTOCOL_ERROR: return PANEL_NETWORK_PROTOCOL_ERROR;
        default: return PANEL_NETWORK_OFFLINE;
    }
}

static void schedule_wifi_retry(int64_t now) {
    uint32_t delay = wifi_retry_ms + esp_random() % (wifi_retry_ms / 4 + 1);
    wifi_retry_at = now + (delay > 30000 ? 30000 : delay);
    wifi_retry_ms = wifi_retry_ms < 15000 ? wifi_retry_ms * 2 : 30000;
    wifi_attempt_pending = false;
}

static void connectivity_task(void *argument) {
    if (!configured && !storage_blocked) open_setup();
    else if (!storage_blocked && start_station() != ESP_OK) storage_blocked = true;
    bool was_ready = false;
    while (true) {
        command_t command;
        if (xQueueReceive(commands, &command, pdMS_TO_TICKS(100)) == pdTRUE) {
            if (command.kind == COMMAND_SETUP) {
                ESP_LOGI(TAG, "Pedido de setup recebido pelo botao WI-FI");
                open_setup();
            }
            else if (command.kind == COMMAND_CANCEL && setup_active && !applying) stop_setup();
            else if (command.kind == COMMAND_MODE && preferences.autorotate != command.autorotate) {
                panel_preferences_t candidate = preferences;
                candidate.autorotate = command.autorotate;
                if (panel_settings_save_preferences(&candidate) == ESP_OK) {
                    preferences = candidate;
                    detail[0] = '\0';
                } else snprintf(detail, sizeof(detail), "Falha ao salvar modo; preferencia anterior mantida.");
            } else if (command.kind == COMMAND_SUBMIT && setup_active && !applying) {
                pending_submission = command.submission;
                applying = true;
                apply_at = milliseconds() + 1000;
                snprintf(detail, sizeof(detail), "Salvando configuracao...");
            }
            memset(&command, 0, sizeof(command));
        }
        int64_t now = milliseconds();
        if (setup_active) {
            was_ready = false;
            if (applying && now >= apply_at) apply_submission();
            if (setup_active && now >= setup_deadline) {
                ESP_LOGI(TAG, "Setup encerrado por tempo limite");
                snprintf(detail, sizeof(detail), "Setup encerrado. Toque WI-FI para reabrir.");
                stop_setup();
            }
            if (setup_active) {
                publish(PANEL_NETWORK_SETUP);
                continue;
            }
        }
        if (storage_blocked) {
            publish(PANEL_NETWORK_STORAGE_ERROR);
            continue;
        }
        if (!configured) {
            publish(PANEL_NETWORK_UNCONFIGURED);
            continue;
        }
        EventBits_t bits = xEventGroupGetBits(wifi_events);
        bool ready = (bits & WIFI_READY) != 0;
        if (ready && !was_ready) {
            esp_netif_sntp_start();
            wifi_retry_ms = 1000;
            wifi_attempt_pending = false;
            detail[0] = '\0';
        }
        if (!ready) {
            panel_client_step(false, now);
            if ((bits & WIFI_CONNECTING) && now >= wifi_deadline) {
                esp_wifi_disconnect();
                xEventGroupClearBits(wifi_events, WIFI_CONNECTING);
                bits &= ~WIFI_CONNECTING;
            }
            if (was_ready || (wifi_attempt_pending && !(bits & WIFI_CONNECTING))) schedule_wifi_retry(now);
            if (!(bits & WIFI_CONNECTING) && now >= wifi_retry_at) {
                esp_err_t err = esp_wifi_connect();
                if (err == ESP_OK) {
                    xEventGroupSetBits(wifi_events, WIFI_CONNECTING);
                    wifi_deadline = now + 20000;
                    wifi_attempt_pending = true;
                } else schedule_wifi_retry(now);
            }
            publish((xEventGroupGetBits(wifi_events) & WIFI_CONNECTING) ? PANEL_NETWORK_WIFI_CONNECTING : PANEL_NETWORK_WIFI_OFFLINE);
        } else {
            panel_network_state_t state = client_state(panel_client_step(true, now));
            publish(state);
            if (state == PANEL_NETWORK_CONNECTED) {
                service_theme();
                service_panel();
            }
        }
        was_ready = ready;
    }
}

static void restore_cached_snapshot(panel_snapshot_restore_t restore) {
    uint8_t owner[PANEL_CACHE_OWNER_BYTES];
    if (!restore || (configured && strcmp(identity.server_url, network.server_url)) ||
        !panel_snapshot_cache_owner(&identity, owner)) return;
    uint32_t before = 0;
    panel_snapshot_slot_t slot;
    panel_snapshot_t *snapshot;
    while ((snapshot = panel_snapshot_cache_load(owner, before, &slot))) {
        snapshot->generation = snapshot_generation;
        if (restore(snapshot)) {
            panel_snapshot_cache_select(&slot);
            applied_snapshot = snapshot->reference;
            ESP_LOGI(TAG, "Cache recuperado: slot=%u geração=%lu revisão=%lu", slot.slot,
                (unsigned long)slot.generation, (unsigned long)snapshot->reference.revision);
            return;
        }
        panel_snapshot_free(snapshot);
        before = slot.generation;
        ESP_LOGW(TAG, "Slot %u ignorado: falha ao montar a página", slot.slot);
    }
}

esp_err_t panel_connectivity_start(panel_snapshot_restore_t restore) {
    if (commands) return ESP_ERR_INVALID_STATE;
    esp_err_t loaded = panel_settings_load(&network, &preferences, &identity, &configured);
    storage_blocked = loaded != ESP_OK;
    if (storage_blocked) network_failure("carregar NVS", loaded);
    esp_err_t cache_error = panel_snapshot_cache_init();
    if (cache_error != ESP_OK) ESP_LOGW(TAG, "Cache de snapshots indisponível: %s", esp_err_to_name(cache_error));
    else if (!storage_blocked) restore_cached_snapshot(restore);
    uint8_t mac[6];
    esp_err_t err = esp_read_mac(mac, ESP_MAC_WIFI_STA);
    if (err != ESP_OK) return network_failure("ler MAC", err);
    snprintf(stable_device_id, sizeof(stable_device_id), "panel-%02x%02x%02x%02x%02x%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    snprintf(setup_ssid, sizeof(setup_ssid), "NexaPanel-%02X%02X%02X", mac[3], mac[4], mac[5]);
    commands = xQueueCreate(4, sizeof(command_t));
    wifi_events = xEventGroupCreate();
    snapshot_guard = xSemaphoreCreateMutex();
    if (!commands || !wifi_events || !snapshot_guard) return network_failure("fila/eventos", ESP_ERR_NO_MEM);
    err = esp_netif_init();
    if (err != ESP_OK) return network_failure("netif", err);
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) return network_failure("event loop", err);
    if (!esp_netif_create_default_wifi_sta() || !esp_netif_create_default_wifi_ap()) return network_failure("interfaces", ESP_ERR_NO_MEM);
    if (!CONFIG_NEXAPANEL_SETUP_PASSWORD[0]) {
        bootloader_random_enable();
        panel_client_random_hex(boot_setup_password, (sizeof(boot_setup_password) - 1) / 2);
        bootloader_random_disable();
    }
    wifi_init_config_t wifi_config = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&wifi_config);
    if (err != ESP_OK) return network_failure("driver", err);
    err = esp_wifi_set_storage(WIFI_STORAGE_RAM);
    if (err != ESP_OK) return network_failure("storage RAM", err);
    err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL);
    if (err != ESP_OK) return network_failure("eventos Wi-Fi", err);
    err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, wifi_event, NULL);
    if (err != ESP_OK) return network_failure("eventos IP", err);
    esp_log_level_set("wifi", ESP_LOG_NONE);
    esp_log_level_set("HTTP_CLIENT", ESP_LOG_NONE);
    esp_log_level_set("TRANSPORT_WS", ESP_LOG_NONE);
    esp_log_level_set("esp-tls", ESP_LOG_NONE);
    esp_sntp_config_t time_config = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    time_config.start = false;
    err = esp_netif_sntp_init(&time_config);
    if (err != ESP_OK) return network_failure("SNTP", err);
    publish(storage_blocked ? PANEL_NETWORK_STORAGE_ERROR : PANEL_NETWORK_UNCONFIGURED);
    if (xTaskCreate(connectivity_task, "panel_network", 12288, NULL, 3, NULL) != pdPASS)
        return network_failure("task", ESP_ERR_NO_MEM);
    ESP_LOGI(TAG, "Task de rede criada; configurado=%u", (unsigned)configured);
    return ESP_OK;
}
