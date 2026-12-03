#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "panel_settings.h"
#include "panel_snapshot.h"

typedef enum {
    PANEL_CLIENT_OFFLINE,
    PANEL_CLIENT_CLOCK_WAIT,
    PANEL_CLIENT_PAIRING,
    PANEL_CLIENT_CONNECTING,
    PANEL_CLIENT_CONNECTED,
    PANEL_CLIENT_REVOKED,
    PANEL_CLIENT_EXPIRED,
    PANEL_CLIENT_REJECTED,
    PANEL_CLIENT_EXCHANGE_LOST,
    PANEL_CLIENT_STORAGE_ERROR,
    PANEL_CLIENT_PROTOCOL_ERROR
} panel_client_state_t;

typedef enum { PANEL_ACTION_ONCE, PANEL_ACTION_ON, PANEL_ACTION_OFF } panel_action_target_t;

typedef struct {
    panel_snapshot_reference_t reference;
    char request_id[33], action_id[PANEL_ID_SIZE], confirmation_id[PANEL_ID_SIZE];
    uint32_t generation;
    panel_action_target_t target;
} panel_action_request_t;

typedef struct {
    panel_snapshot_reference_t reference;
    char request_id[33], action_id[PANEL_ID_SIZE], confirmation_id[PANEL_ID_SIZE], status[40], code[40];
} panel_action_result_t;

typedef void (*panel_snapshot_available_cb_t)(const panel_snapshot_reference_t *reference);
typedef struct {
    char source_id[PANEL_ID_SIZE], computer_id[PANEL_ID_SIZE], request_id[33];
    int64_t expires_at;
    uint32_t session_epoch;
    panel_pc_command_t command;
    int value;
} panel_pc_request_t;

typedef struct {
    char request_id[33], status[16];
} panel_pc_result_t;

void panel_client_init(const panel_network_config_t *network, panel_identity_t *identity,
                       const char *device_id, panel_snapshot_available_cb_t callback);
void panel_client_close(void);
panel_client_state_t panel_client_step(bool wifi_ready, int64_t now_ms);
void panel_client_random_hex(char *destination, size_t bytes);
panel_snapshot_t *panel_client_snapshot_download(const panel_snapshot_reference_t *reference, bool automations,
                                                 char **downloaded_body, size_t *downloaded_size, const char **error);
bool panel_client_snapshot_report(const panel_snapshot_reference_t *reference, const char *error);
bool panel_client_send_action(const panel_action_request_t *request);
bool panel_client_take_action_result(panel_action_result_t *result);
bool panel_client_send_command(const panel_pc_request_t *request);
bool panel_client_take_command_result(panel_pc_result_t *result);
bool panel_client_take_theme_request(panel_theme_request_t *request);
bool panel_client_report_theme(const panel_theme_report_t *report);
