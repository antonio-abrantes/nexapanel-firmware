#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "panel_settings.h"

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

typedef struct {
    char profile_id[PANEL_ID_SIZE];
    char hash[65];
    uint32_t revision;
} panel_snapshot_reference_t;

typedef void (*panel_snapshot_available_cb_t)(const panel_snapshot_reference_t *reference);

void panel_client_init(const panel_network_config_t *network, panel_identity_t *identity,
                       const char *device_id, panel_snapshot_available_cb_t callback);
void panel_client_close(void);
panel_client_state_t panel_client_step(bool wifi_ready, int64_t now_ms);
void panel_client_random_hex(char *destination, size_t bytes);
