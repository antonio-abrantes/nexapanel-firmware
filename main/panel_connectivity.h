#pragma once

#include "panel_client.h"

typedef enum {
    PANEL_NETWORK_UNCONFIGURED,
    PANEL_NETWORK_SETUP,
    PANEL_NETWORK_WIFI_CONNECTING,
    PANEL_NETWORK_WIFI_OFFLINE,
    PANEL_NETWORK_OFFLINE,
    PANEL_NETWORK_CLOCK_WAIT,
    PANEL_NETWORK_PAIRING,
    PANEL_NETWORK_SERVER_CONNECTING,
    PANEL_NETWORK_CONNECTED,
    PANEL_NETWORK_REVOKED,
    PANEL_NETWORK_PAIRING_EXPIRED,
    PANEL_NETWORK_PAIRING_REJECTED,
    PANEL_NETWORK_EXCHANGE_LOST,
    PANEL_NETWORK_STORAGE_ERROR,
    PANEL_NETWORK_PROTOCOL_ERROR
} panel_network_state_t;

typedef struct {
    panel_network_state_t state;
    panel_preferences_t preferences;
    bool configured;
    bool clock_ready;
    bool setup_active;
    bool development;
    char setup_ssid[33];
    char setup_password[17];
    char pairing_code[17];
    char detail[80];
    uint32_t setup_seconds_left;
} panel_connectivity_status_t;

typedef bool (*panel_snapshot_restore_t)(panel_snapshot_t *snapshot);

esp_err_t panel_connectivity_start(panel_snapshot_restore_t restore);
void panel_connectivity_get_status(panel_connectivity_status_t *status);
esp_err_t panel_connectivity_open_setup(void);
esp_err_t panel_connectivity_cancel_setup(void);
esp_err_t panel_connectivity_set_autorotate(bool enabled);
panel_snapshot_t *panel_connectivity_take_snapshot(uint32_t *generation);
panel_snapshot_t *panel_connectivity_take_automations(void);
void panel_connectivity_apply_automations(const panel_snapshot_t *snapshot);
esp_err_t panel_connectivity_snapshot_commit(const panel_snapshot_t *snapshot);
void panel_connectivity_snapshot_result(const panel_snapshot_t *snapshot, const char *error);
bool panel_connectivity_send_action(const panel_action_request_t *request);
bool panel_connectivity_take_action_result(panel_action_result_t *result);
bool panel_connectivity_send_command(const panel_pc_request_t *request);
bool panel_connectivity_take_command_result(panel_pc_result_t *result);
bool panel_connectivity_take_theme_request(panel_theme_request_t *request, uint32_t *generation);
void panel_connectivity_report_theme(const panel_theme_report_t *report, uint32_t generation);
