#pragma once

#include "panel_settings.h"

typedef struct {
    panel_network_config_t network;
    panel_preferences_t preferences;
    bool reset_pairing;
    bool forget_network;
} panel_setup_submission_t;

typedef esp_err_t (*panel_setup_submit_cb_t)(const panel_setup_submission_t *submission);

esp_err_t panel_provisioning_start(panel_setup_submit_cb_t callback, bool pairing_recovery);
void panel_provisioning_stop(void);
