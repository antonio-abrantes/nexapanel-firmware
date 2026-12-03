#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "panel_appearance.h"

#define PANEL_SERVER_URL_SIZE 193
#define PANEL_NAME_SIZE 65
#define PANEL_ID_SIZE 65
#define PANEL_TOKEN_SIZE 257

typedef struct {
    uint32_t version;
    char ssid[33];
    char password[65];
    char server_url[PANEL_SERVER_URL_SIZE];
    char name[PANEL_NAME_SIZE];
    char timezone[65];
    bool allow_insecure;
} panel_network_config_t;

typedef struct {
    uint32_t version;
    uint32_t interval_ms;
    uint32_t idle_ms;
    uint8_t brightness;
    bool autorotate;
} panel_preferences_t;

typedef enum {
    PANEL_AUTH_ACTIVE,
    PANEL_AUTH_EXPIRED,
    PANEL_AUTH_REJECTED,
    PANEL_AUTH_REVOKED,
    PANEL_AUTH_EXCHANGE_LOST
} panel_auth_block_t;

typedef struct {
    uint32_t version;
    char server_url[PANEL_SERVER_URL_SIZE];
    char panel_id[PANEL_ID_SIZE];
    char token[PANEL_TOKEN_SIZE];
    char pairing_id[PANEL_ID_SIZE];
    char pairing_code[17];
    char request_secret[65];
    char request_id[33];
    uint32_t expires_in_seconds;
    panel_auth_block_t blocked;
    bool exchange_started;
} panel_identity_t;

typedef struct {
    char host[129];
    uint16_t port;
    bool tls;
} panel_server_origin_t;

esp_err_t panel_settings_load(panel_network_config_t *network, panel_preferences_t *preferences,
                              panel_identity_t *identity, bool *configured);
esp_err_t panel_settings_save_network(const panel_network_config_t *network);
esp_err_t panel_settings_save_preferences(const panel_preferences_t *preferences);
esp_err_t panel_settings_save_identity(const panel_identity_t *identity);
esp_err_t panel_settings_forget_network(void);
esp_err_t panel_settings_validate_network(panel_network_config_t *network);
bool panel_settings_validate_preferences(const panel_preferences_t *preferences);
bool panel_settings_parse_origin(const panel_network_config_t *network, panel_server_origin_t *origin);
void panel_settings_default_identity(panel_identity_t *identity, const char *server_url);
void panel_settings_load_themes(char local[PANEL_THEME_ID_SIZE], panel_managed_theme_t *managed);
esp_err_t panel_settings_save_local_theme(const char id[PANEL_THEME_ID_SIZE]);
esp_err_t panel_settings_save_managed_theme(const panel_managed_theme_t *managed);
