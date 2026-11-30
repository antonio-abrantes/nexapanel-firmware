#pragma once

#include "lvgl.h"

#define PANEL_THEME_BACKGROUND 0x080C14
#define PANEL_THEME_CHROME     0x101923
#define PANEL_THEME_SURFACE    0x192432
#define PANEL_THEME_PRESSED    0x293747
#define PANEL_THEME_BORDER     0x60748A
#define PANEL_THEME_TRACK      0x344971
#define PANEL_THEME_TEXT       0xF4F8FF
#define PANEL_THEME_MUTED      0xBCCBE6
#define PANEL_THEME_DISABLED   0x93A1BF
#define PANEL_THEME_INK        0x0B1729
#define PANEL_THEME_CYAN       0x78DAFF
#define PANEL_THEME_MINT       0x79E8B8
#define PANEL_THEME_CONNECTED  0x55F27B
#define PANEL_THEME_VIOLET     0xCCAAFF
#define PANEL_THEME_YELLOW     0xFFE36E
#define PANEL_THEME_GOLD       0xFFD277
#define PANEL_THEME_CORAL      0xFFAA98
#define PANEL_THEME_RED        0xFF8499
#define PANEL_THEME_TEAL       0x7CE5D4
#define PANEL_THEME_POWER      0xF6E183

static inline lv_color_t panel_theme_shortcut_tint(uint32_t accent, uint8_t strength) {
    return lv_color_mix(lv_color_hex(accent), lv_color_hex(0x090F24), strength);
}

static inline void panel_theme_card(lv_obj_t *object, lv_color_t background, lv_color_t border) {
    lv_obj_set_style_radius(object, 8, 0);
    lv_obj_set_style_bg_color(object, background, 0);
    lv_obj_set_style_bg_opa(object, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(object, border, 0);
    lv_obj_set_style_border_width(object, 1, 0);
    lv_obj_set_style_border_post(object, true, 0);
}
