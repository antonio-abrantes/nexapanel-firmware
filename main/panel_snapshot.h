#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define PANEL_SNAPSHOT_BYTES 32768
#define PANEL_SNAPSHOT_PAGES 16
#define PANEL_SNAPSHOT_WIDGETS 64
#define PANEL_SNAPSHOT_PAGE_WIDGETS 12
#define PANEL_SNAPSHOT_TOKENS 2048
#define PANEL_LOGICAL_PROCESSORS 256
#define PANEL_TEXT_BYTES 96
#define PANEL_VIEW_WIDTH 320
#define PANEL_VIEW_HEIGHT 240
#define PANEL_CONTENT_TOP 24
#define PANEL_CONTENT_END 200
#define PANEL_DEFAULT_PAINT UINT32_MAX

typedef struct {
    char profile_id[65];
    char hash[65];
    uint32_t revision;
} panel_snapshot_reference_t;

typedef enum {
    PANEL_WIDGET_TEXT, PANEL_WIDGET_METRIC, PANEL_WIDGET_PROGRESS, PANEL_WIDGET_BUTTON,
    PANEL_WIDGET_STATUS, PANEL_WIDGET_MEDIA, PANEL_WIDGET_CLOCK, PANEL_WIDGET_CORE_STRIP,
    PANEL_WIDGET_COUNT
} panel_widget_kind_t;

typedef enum { PANEL_NAV_MANUAL, PANEL_NAV_AUTOMATIC, PANEL_NAV_HYBRID } panel_nav_mode_t;
typedef enum { PANEL_LAYOUT_REPLACE, PANEL_LAYOUT_APPEND, PANEL_LAYOUT_FACTORY } panel_layout_mode_t;
typedef enum {
    PANEL_PC_PLAY_PAUSE, PANEL_PC_NEXT, PANEL_PC_PREVIOUS, PANEL_PC_VOLUME, PANEL_PC_MUTE, PANEL_PC_COMMAND_COUNT
} panel_pc_command_t;
typedef struct {
    uint16_t source, metric, hardware, sensor;
} panel_binding_t;

typedef struct {
    double minimum, maximum;
    uint32_t foreground, background;
    uint16_t id, text, unit, target, action, x, y, width, height;
    panel_binding_t binding;
    uint8_t kind, font, align, decimals, icon, offset, count, media_controls;
    bool arc, clock_12h, clock_date, action_switch;
} panel_widget_t;

typedef struct {
    uint16_t id, title;
    uint8_t first, count;
} panel_page_t;

typedef struct {
    panel_snapshot_reference_t reference;
    uint32_t generation, interval_ms, idle_ms;
    panel_nav_mode_t navigation;
    panel_layout_mode_t layout_mode;
    uint8_t page_count, widget_count, home;
    panel_page_t pages[PANEL_SNAPSHOT_PAGES];
    panel_widget_t widgets[PANEL_SNAPSHOT_WIDGETS];
    char *strings;
    size_t used, capacity;
} panel_snapshot_t;

extern const char *const panel_widget_names[PANEL_WIDGET_COUNT];
extern const char *const panel_pc_command_names[PANEL_PC_COMMAND_COUNT];

panel_snapshot_t *panel_snapshot_parse(const char *body, size_t size,
                                       const panel_snapshot_reference_t *reference, const char **error);
bool panel_snapshot_verify_hash(const char *body, size_t size, const char *hash);
bool panel_snapshot_digest_matches(const uint8_t digest[32], const char *hash);
panel_snapshot_t *panel_snapshot_default(void);
void panel_snapshot_free(panel_snapshot_t *snapshot);
const char *panel_snapshot_text(const panel_snapshot_t *snapshot, uint16_t offset);
int panel_snapshot_find_page(const panel_snapshot_t *snapshot, const char *id);
bool panel_snapshot_same(const panel_snapshot_reference_t *a, const panel_snapshot_reference_t *b);
