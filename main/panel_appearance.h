#pragma once

#include <stdbool.h>
#include <stdint.h>

#define PANEL_THEME_ID_SIZE 24
#define PANEL_THEME_OWNER_SIZE 32

typedef struct {
    char theme_id[PANEL_THEME_ID_SIZE];
    uint8_t owner[PANEL_THEME_OWNER_SIZE];
} panel_managed_theme_t;

typedef struct {
    panel_managed_theme_t preference;
    uint32_t revision;
} panel_theme_request_t;

typedef struct {
    char active_id[PANEL_THEME_ID_SIZE];
    uint32_t revision;
    bool applied;
} panel_theme_report_t;
