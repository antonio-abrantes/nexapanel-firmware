#include "panel_settings.h"
#include "panel_snapshot_cache.h"

#include <ctype.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include "http_parser.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "nvs.h"
#include "sdkconfig.h"

#define SETTINGS_VERSION 1

static esp_err_t read_blob(const char *space, void *value, size_t expected) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(space, NVS_READONLY, &handle);
    if (err != ESP_OK) return err;
    size_t size = expected;
    err = nvs_get_blob(handle, "settings", value, &size);
    nvs_close(handle);
    if (err == ESP_OK && size != expected) return ESP_ERR_INVALID_SIZE;
    return err;
}

static esp_err_t write_blob(const char *space, const void *value, size_t size) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open(space, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, "settings", value, size);
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

void panel_settings_load_themes(char local[PANEL_THEME_ID_SIZE], panel_managed_theme_t *managed) {
    _Static_assert(PANEL_THEME_OWNER_SIZE == PANEL_CACHE_OWNER_BYTES, "theme owner hash size");
    if (read_blob("nexa_theme", local, PANEL_THEME_ID_SIZE) != ESP_OK ||
        !memchr(local, 0, PANEL_THEME_ID_SIZE)) memset(local, 0, PANEL_THEME_ID_SIZE);
    *managed = (panel_managed_theme_t){0};
    panel_managed_theme_t saved;
    if (read_blob("nexa_theme_host", &saved, sizeof(saved)) != ESP_OK ||
        !memchr(saved.theme_id, 0, sizeof(saved.theme_id)) || !saved.theme_id[0]) return;
    panel_network_config_t network;
    panel_preferences_t preferences;
    panel_identity_t identity;
    bool configured;
    uint8_t owner[PANEL_THEME_OWNER_SIZE];
    if (panel_settings_load(&network, &preferences, &identity, &configured) == ESP_OK && configured &&
        !strcmp(identity.server_url, network.server_url) && panel_snapshot_cache_owner(&identity, owner) &&
        !memcmp(owner, saved.owner, sizeof(owner))) *managed = saved;
}

esp_err_t panel_settings_save_local_theme(const char id[PANEL_THEME_ID_SIZE]) {
    return write_blob("nexa_theme", id, PANEL_THEME_ID_SIZE);
}

esp_err_t panel_settings_save_managed_theme(const panel_managed_theme_t *managed) {
    return write_blob("nexa_theme_host", managed, sizeof(*managed));
}

void panel_settings_default_identity(panel_identity_t *identity, const char *server_url) {
    memset(identity, 0, sizeof(*identity));
    identity->version = SETTINGS_VERSION;
    identity->expires_in_seconds = 600;
    snprintf(identity->server_url, sizeof(identity->server_url), "%s", server_url);
}

bool panel_settings_parse_origin(const panel_network_config_t *network, panel_server_origin_t *origin) {
    size_t length = strnlen(network->server_url, sizeof(network->server_url));
    if (length == 0 || length >= sizeof(network->server_url)) return false;
    for (size_t i = 0; i < length; ++i) {
        unsigned char c = (unsigned char)network->server_url[i];
        if (c <= 32 || c >= 127 || c == '\\') return false;
    }
    struct http_parser_url parsed;
    http_parser_url_init(&parsed);
    if (http_parser_parse_url(network->server_url, length, 0, &parsed) != 0) return false;
    if (!(parsed.field_set & (1 << UF_SCHEMA)) || !(parsed.field_set & (1 << UF_HOST))) return false;
    if (parsed.field_set & ((1 << UF_USERINFO) | (1 << UF_QUERY) | (1 << UF_FRAGMENT))) return false;
    if ((parsed.field_set & (1 << UF_PATH)) &&
        (parsed.field_data[UF_PATH].len != 1 || network->server_url[parsed.field_data[UF_PATH].off] != '/')) return false;
    const char *scheme = network->server_url + parsed.field_data[UF_SCHEMA].off;
    bool tls = parsed.field_data[UF_SCHEMA].len == 5 && strncasecmp(scheme, "https", 5) == 0;
    bool http = parsed.field_data[UF_SCHEMA].len == 4 && strncasecmp(scheme, "http", 4) == 0;
    if (!tls && !http) return false;
    size_t host_length = parsed.field_data[UF_HOST].len;
    if (host_length == 0 || host_length >= sizeof(origin->host)) return false;
    memcpy(origin->host, network->server_url + parsed.field_data[UF_HOST].off, host_length);
    origin->host[host_length] = '\0';
    origin->tls = tls;
    origin->port = parsed.field_set & (1 << UF_PORT) ? parsed.port : (tls ? 443 : 80);
    if (origin->port == 0) return false;
    if (!tls) {
#ifndef CONFIG_NEXAPANEL_ALLOW_INSECURE_DEVELOPMENT
        return false;
#else
        struct in_addr address;
        if (!network->allow_insecure || inet_pton(AF_INET, origin->host, &address) != 1) return false;
        uint32_t ip = ntohl(address.s_addr);
        if ((ip >> 24) != 10 && (ip >> 20) != 0xAC1 && (ip >> 16) != 0xC0A8) return false;
#endif
    }
    return true;
}

esp_err_t panel_settings_validate_network(panel_network_config_t *network) {
    if (strnlen(network->ssid, sizeof(network->ssid)) == 0 ||
        strnlen(network->ssid, sizeof(network->ssid)) >= sizeof(network->ssid) ||
        strnlen(network->password, sizeof(network->password)) >= sizeof(network->password) ||
        strnlen(network->name, sizeof(network->name)) == 0 ||
        strnlen(network->name, sizeof(network->name)) >= sizeof(network->name) ||
        strnlen(network->timezone, sizeof(network->timezone)) == 0 ||
        strnlen(network->timezone, sizeof(network->timezone)) >= sizeof(network->timezone)) return ESP_ERR_INVALID_ARG;
    size_t password_length = strlen(network->password);
    if (password_length && password_length < 8) return ESP_ERR_INVALID_ARG;
    if (password_length == 64) {
        for (size_t i = 0; i < password_length; ++i) {
            if (!isxdigit((unsigned char)network->password[i])) return ESP_ERR_INVALID_ARG;
        }
    }
    for (const char *p = network->timezone; *p; ++p) {
        if (!isalnum((unsigned char)*p) && !strchr("+-,:<>", *p)) return ESP_ERR_INVALID_ARG;
    }
    panel_server_origin_t origin;
    if (!panel_settings_parse_origin(network, &origin)) return ESP_ERR_INVALID_ARG;
    size_t url_length = strlen(network->server_url);
    if (network->server_url[url_length - 1] == '/') network->server_url[url_length - 1] = '\0';
    network->version = SETTINGS_VERSION;
    return ESP_OK;
}

bool panel_settings_validate_preferences(const panel_preferences_t *preferences) {
    return preferences->interval_ms >= 3000 && preferences->interval_ms <= 3600000 &&
           preferences->idle_ms <= 3600000 && preferences->brightness >= 10 && preferences->brightness <= 100;
}

esp_err_t panel_settings_load(panel_network_config_t *network, panel_preferences_t *preferences,
                              panel_identity_t *identity, bool *configured) {
    memset(network, 0, sizeof(*network));
    network->version = SETTINGS_VERSION;
    snprintf(network->name, sizeof(network->name), "NexaPanel");
    snprintf(network->timezone, sizeof(network->timezone), "UTC0");
    *preferences = (panel_preferences_t){.version = SETTINGS_VERSION, .interval_ms = 10000,
                                        .idle_ms = 30000, .brightness = 100};
    panel_settings_default_identity(identity, "");
    *configured = false;
    esp_err_t err = read_blob("nexa_net", network, sizeof(*network));
    if (err == ESP_OK) {
        if (network->version != SETTINGS_VERSION) return ESP_ERR_NOT_SUPPORTED;
        if (panel_settings_validate_network(network) != ESP_OK) return ESP_ERR_INVALID_ARG;
        *configured = true;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    err = read_blob("nexa_prefs", preferences, sizeof(*preferences));
    if (err == ESP_OK) {
        if (preferences->version != SETTINGS_VERSION || !panel_settings_validate_preferences(preferences)) return ESP_ERR_INVALID_STATE;
    } else if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_handle_t legacy;
        if (nvs_open("panel", NVS_READONLY, &legacy) == ESP_OK) {
            uint8_t mode;
            if (nvs_get_u8(legacy, "autorotate", &mode) == ESP_OK) preferences->autorotate = mode != 0;
            nvs_close(legacy);
        }
    } else return err;
    err = read_blob("nexa_identity", identity, sizeof(*identity));
    if (err == ESP_OK) {
        if (identity->version != SETTINGS_VERSION ||
            !memchr(identity->server_url, 0, sizeof(identity->server_url)) ||
            !memchr(identity->panel_id, 0, sizeof(identity->panel_id)) ||
            !memchr(identity->token, 0, sizeof(identity->token)) ||
            !memchr(identity->pairing_id, 0, sizeof(identity->pairing_id)) ||
            !memchr(identity->pairing_code, 0, sizeof(identity->pairing_code)) ||
            !memchr(identity->request_secret, 0, sizeof(identity->request_secret)) ||
            !memchr(identity->request_id, 0, sizeof(identity->request_id)) ||
            identity->blocked < PANEL_AUTH_ACTIVE || identity->blocked > PANEL_AUTH_EXCHANGE_LOST ||
            identity->expires_in_seconds < 1 || identity->expires_in_seconds > 600) return ESP_ERR_INVALID_STATE;
    } else if (err != ESP_ERR_NVS_NOT_FOUND) return err;
    return ESP_OK;
}

esp_err_t panel_settings_save_network(const panel_network_config_t *network) {
    return write_blob("nexa_net", network, sizeof(*network));
}

esp_err_t panel_settings_save_preferences(const panel_preferences_t *preferences) {
    return panel_settings_validate_preferences(preferences)
        ? write_blob("nexa_prefs", preferences, sizeof(*preferences)) : ESP_ERR_INVALID_ARG;
}

esp_err_t panel_settings_save_identity(const panel_identity_t *identity) {
    return write_blob("nexa_identity", identity, sizeof(*identity));
}

esp_err_t panel_settings_forget_network(void) {
    nvs_handle_t handle;
    esp_err_t err = nvs_open("nexa_net", NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_erase_key(handle, "settings");
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}
