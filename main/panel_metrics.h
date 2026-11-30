#pragma once

#include "cJSON.h"
#include "panel_snapshot.h"

typedef enum { PANEL_DATA_MISSING, PANEL_DATA_STALE, PANEL_DATA_FRESH } panel_quality_t;
typedef enum { PANEL_VALUE_NUMBER, PANEL_VALUE_FLAG, PANEL_VALUE_TEXT, PANEL_VALUE_LOGICAL } panel_value_kind_t;

typedef struct {
    panel_quality_t quality;
    panel_value_kind_t kind;
    uint16_t logical_total;
    int64_t received_at;
    char unit[25];
    union {
        double number;
        bool flag;
        char text[PANEL_TEXT_BYTES + 1];
        uint8_t logical[32];
    } value;
} panel_value_t;

typedef struct {
    char computer_id[65];
    uint32_t epoch;
    uint8_t commands;
} panel_command_access_t;

bool panel_metrics_receive(const cJSON *payload, int64_t now);
void panel_metrics_clear(bool include_clock);
void panel_metrics_lookup(const char *source, const char *key, int64_t now, panel_value_t *value);
void panel_metrics_read(const panel_snapshot_t *snapshot, const panel_widget_t *widget,
                        int64_t now, panel_value_t *value);
void panel_metrics_set_command_access(const char *source, const char *computer, uint8_t commands);
panel_command_access_t panel_metrics_command_access(const char *source);
