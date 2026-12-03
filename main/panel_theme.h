#pragma once

#include "lvgl.h"

typedef enum {
    PANEL_COLOR_BACKGROUND,
    PANEL_COLOR_CHROME,
    PANEL_COLOR_SURFACE,
    PANEL_COLOR_PRESSED,
    PANEL_COLOR_BORDER,
    PANEL_COLOR_TRACK,
    PANEL_COLOR_TEXT,
    PANEL_COLOR_MUTED,
    PANEL_COLOR_DISABLED,
    PANEL_COLOR_INK,
    PANEL_COLOR_CYAN,
    PANEL_COLOR_MINT,
    PANEL_COLOR_CONNECTED,
    PANEL_COLOR_VIOLET,
    PANEL_COLOR_YELLOW,
    PANEL_COLOR_GOLD,
    PANEL_COLOR_CORAL,
    PANEL_COLOR_RED,
    PANEL_COLOR_TEAL,
    PANEL_COLOR_POWER,
    PANEL_COLOR_SHORTCUT,
    PANEL_COLOR_SHORTCUT_TEXT,
    PANEL_COLOR_UTILIZATION_FILL,
    PANEL_COLOR_OFFLINE_TEXT,
    PANEL_COLOR_METRIC_ALERT,
    PANEL_COLOR_COUNT
} panel_color_role_t;

size_t panel_theme_count(void);
const char *panel_theme_id(size_t index);
const char *panel_theme_name(size_t index);
const char *panel_theme_current_id(void);
const char *panel_theme_current_name(void);
bool panel_theme_select(const char *id);
void panel_theme_catalog(char *out, size_t size);
uint32_t panel_theme_color(panel_color_role_t role);
uint32_t panel_theme_offline_text(void);
uint32_t panel_theme_metric_alert(void);
bool panel_theme_is_terminal(void);
uint32_t panel_theme_custom_color(uint32_t rgb, panel_color_role_t role);
uint32_t panel_theme_progress_color(uint32_t rgb, bool utilization);
uint32_t panel_theme_foreground(uint32_t rgb);
const lv_font_t *panel_theme_font(uint8_t size);
void panel_theme_scanlines(lv_obj_t *object);

#define PANEL_THEME_BACKGROUND panel_theme_color(PANEL_COLOR_BACKGROUND)
#define PANEL_THEME_CHROME     panel_theme_color(PANEL_COLOR_CHROME)
#define PANEL_THEME_SURFACE    panel_theme_color(PANEL_COLOR_SURFACE)
#define PANEL_THEME_PRESSED    panel_theme_color(PANEL_COLOR_PRESSED)
#define PANEL_THEME_BORDER     panel_theme_color(PANEL_COLOR_BORDER)
#define PANEL_THEME_TRACK      panel_theme_color(PANEL_COLOR_TRACK)
#define PANEL_THEME_TEXT       panel_theme_color(PANEL_COLOR_TEXT)
#define PANEL_THEME_MUTED      panel_theme_color(PANEL_COLOR_MUTED)
#define PANEL_THEME_DISABLED   panel_theme_color(PANEL_COLOR_DISABLED)
#define PANEL_THEME_INK        panel_theme_color(PANEL_COLOR_INK)
#define PANEL_THEME_CYAN       panel_theme_color(PANEL_COLOR_CYAN)
#define PANEL_THEME_MINT       panel_theme_color(PANEL_COLOR_MINT)
#define PANEL_THEME_CONNECTED  panel_theme_color(PANEL_COLOR_CONNECTED)
#define PANEL_THEME_VIOLET     panel_theme_color(PANEL_COLOR_VIOLET)
#define PANEL_THEME_YELLOW     panel_theme_color(PANEL_COLOR_YELLOW)
#define PANEL_THEME_GOLD       panel_theme_color(PANEL_COLOR_GOLD)
#define PANEL_THEME_CORAL      panel_theme_color(PANEL_COLOR_CORAL)
#define PANEL_THEME_RED        panel_theme_color(PANEL_COLOR_RED)
#define PANEL_THEME_TEAL       panel_theme_color(PANEL_COLOR_TEAL)
#define PANEL_THEME_POWER      panel_theme_color(PANEL_COLOR_POWER)

static inline lv_color_t panel_theme_shortcut_tint(uint32_t accent, uint8_t strength) {
    return lv_color_mix(lv_color_hex(accent), lv_color_hex(panel_theme_color(PANEL_COLOR_SHORTCUT)), strength);
}

static inline void panel_theme_card(lv_obj_t *object, lv_color_t background, lv_color_t border) {
    lv_obj_set_style_radius(object, 8, 0);
    lv_obj_set_style_bg_color(object, background, 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(object, border, 0);
    lv_obj_set_style_border_width(object, 1, 0);
    lv_obj_set_style_border_post(object, true, 0);
    panel_theme_scanlines(object);
}
