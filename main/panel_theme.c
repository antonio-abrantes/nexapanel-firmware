#include "panel_theme.h"

#include <string.h>
#include "panel_fonts.h"
#include "src/misc/lv_area_private.h"

#define TERMINAL_GREEN 0x2BC129

typedef struct {
    const char *id;
    const char *name;
    uint32_t colors[PANEL_COLOR_COUNT];
    uint32_t scanline_color;
    lv_opa_t scanline_opacity;
    uint8_t scanline_spacing;
    bool fixed_width;
    bool remap_custom_colors;
} panel_theme_t;

static const panel_theme_t themes[] = {
    {.id = "nexa-dark", .name = "Nexa Dark", .colors = {
        [PANEL_COLOR_BACKGROUND] = 0x080C14,
        [PANEL_COLOR_CHROME] = 0x101923,
        [PANEL_COLOR_SURFACE] = 0x192432,
        [PANEL_COLOR_PRESSED] = 0x293747,
        [PANEL_COLOR_BORDER] = 0x60748A,
        [PANEL_COLOR_TRACK] = 0x344971,
        [PANEL_COLOR_TEXT] = 0xF4F8FF,
        [PANEL_COLOR_MUTED] = 0xBCCBE6,
        [PANEL_COLOR_DISABLED] = 0x93A1BF,
        [PANEL_COLOR_INK] = 0x0B1729,
        [PANEL_COLOR_CYAN] = 0x78DAFF,
        [PANEL_COLOR_MINT] = 0x79E8B8,
        [PANEL_COLOR_CONNECTED] = 0x55F27B,
        [PANEL_COLOR_VIOLET] = 0xCCAAFF,
        [PANEL_COLOR_YELLOW] = 0xFFE36E,
        [PANEL_COLOR_GOLD] = 0xFFD277,
        [PANEL_COLOR_CORAL] = 0xFFAA98,
        [PANEL_COLOR_RED] = 0xFF8499,
        [PANEL_COLOR_TEAL] = 0x7CE5D4,
        [PANEL_COLOR_POWER] = 0xF6E183,
        [PANEL_COLOR_SHORTCUT] = 0x090F24,
        [PANEL_COLOR_SHORTCUT_TEXT] = 0xF4F8FF,
        [PANEL_COLOR_UTILIZATION_FILL] = 0x78DAFF,
        [PANEL_COLOR_OFFLINE_TEXT] = 0xBCCBE6,
        [PANEL_COLOR_METRIC_ALERT] = 0xFF8499,
    }},
    {.id = "terminal-crt", .name = "Terminal CRT", .colors = {
        [PANEL_COLOR_BACKGROUND] = 0x030B06,
        [PANEL_COLOR_CHROME] = 0x08170D,
        [PANEL_COLOR_SURFACE] = 0x0B2113,
        [PANEL_COLOR_PRESSED] = 0x164128,
        [PANEL_COLOR_BORDER] = 0x154714,
        [PANEL_COLOR_TRACK] = 0x1C422C,
        [PANEL_COLOR_TEXT] = TERMINAL_GREEN,
        [PANEL_COLOR_MUTED] = TERMINAL_GREEN,
        [PANEL_COLOR_DISABLED] = 0x62946D,
        [PANEL_COLOR_INK] = 0x06130B,
        [PANEL_COLOR_CYAN] = 0x7DE8A0,
        [PANEL_COLOR_MINT] = 0x8AF0A3,
        [PANEL_COLOR_CONNECTED] = TERMINAL_GREEN,
        [PANEL_COLOR_VIOLET] = 0x9ADCB3,
        [PANEL_COLOR_YELLOW] = TERMINAL_GREEN,
        [PANEL_COLOR_GOLD] = 0x9DE4A9,
        [PANEL_COLOR_CORAL] = 0xAAF4B7,
        [PANEL_COLOR_RED] = 0xF47770,
        [PANEL_COLOR_TEAL] = 0x83EDAE,
        [PANEL_COLOR_POWER] = 0x93CFA4,
        [PANEL_COLOR_SHORTCUT] = 0x07160D,
        [PANEL_COLOR_SHORTCUT_TEXT] = 0x209C21,
        [PANEL_COLOR_UTILIZATION_FILL] = 0x99F4AA,
        [PANEL_COLOR_OFFLINE_TEXT] = 0xF47770,
        [PANEL_COLOR_METRIC_ALERT] = 0xB9FFA6,
    }, .scanline_spacing = 4, .scanline_color = 0x214629, .scanline_opacity = LV_OPA_10,
        .fixed_width = true, .remap_custom_colors = true},
};

static const panel_theme_t *current = &themes[0];

size_t panel_theme_count(void) { return sizeof(themes) / sizeof(themes[0]); }
const char *panel_theme_id(size_t index) { return themes[index].id; }
const char *panel_theme_name(size_t index) { return themes[index].name; }
const char *panel_theme_current_id(void) { return current->id; }
const char *panel_theme_current_name(void) { return current->name; }

bool panel_theme_select(const char *id) {
    for (size_t i = 0; i < panel_theme_count(); ++i) {
        if (strcmp(id, themes[i].id)) continue;
        current = &themes[i];
        return true;
    }
    return false;
}

void panel_theme_catalog(char *out, size_t size) {
    if (!size) return;
    size_t used = 0;
    out[0] = 0;
    for (size_t i = 0; i < panel_theme_count(); ++i) {
        const char *id = themes[i].id;
        size_t length = strlen(id);
        if (used + (i != 0) + length >= size) break;
        if (i) out[used++] = ',';
        memcpy(out + used, id, length + 1);
        used += length;
    }
}

uint32_t panel_theme_color(panel_color_role_t role) { return current->colors[role]; }
uint32_t panel_theme_offline_text(void) { return panel_theme_color(PANEL_COLOR_OFFLINE_TEXT); }
uint32_t panel_theme_metric_alert(void) { return panel_theme_color(PANEL_COLOR_METRIC_ALERT); }
bool panel_theme_is_terminal(void) { return current->fixed_width; }
uint32_t panel_theme_custom_color(uint32_t rgb, panel_color_role_t role) {
    return current->remap_custom_colors ? panel_theme_color(role) : rgb;
}

uint32_t panel_theme_progress_color(uint32_t rgb, bool utilization) {
    return panel_theme_custom_color(rgb, utilization ? PANEL_COLOR_UTILIZATION_FILL : PANEL_COLOR_TEXT);
}

uint32_t panel_theme_foreground(uint32_t rgb) {
    if (!current->remap_custom_colors ||
        rgb == PANEL_THEME_INK || rgb == PANEL_THEME_DISABLED || rgb == PANEL_THEME_RED ||
        rgb == panel_theme_metric_alert() || rgb == panel_theme_color(PANEL_COLOR_SHORTCUT_TEXT)) return rgb;
    return PANEL_THEME_TEXT;
}

static const lv_font_t *const base_fonts[] = {
    &panel_font_14,
#if LV_FONT_MONTSERRAT_12
    &panel_font_12,
#else
    NULL,
#endif
#if LV_FONT_MONTSERRAT_20
    &panel_font_20,
#else
    NULL,
#endif
#if LV_FONT_MONTSERRAT_44
    &lv_font_montserrat_44,
#endif
};
static lv_font_t terminal_fonts[sizeof(base_fonts) / sizeof(base_fonts[0])];

static bool terminal_glyph(const lv_font_t *font, lv_font_glyph_dsc_t *glyph,
                           uint32_t letter, uint32_t next) {
    if (!lv_font_get_glyph_dsc_fmt_txt(font, glyph, letter, 0)) return false;
    if (letter < 32 || letter >= 0xE000 || !glyph->adv_w) return true;
    static const uint8_t widths[] = {9, 7, 13, 29};
    const uint8_t width = widths[font - terminal_fonts];
    glyph->adv_w = width;
    glyph->ofs_x = ((int)width - glyph->box_w) / 2;
    return true;
}

const lv_font_t *panel_theme_font(uint8_t size) {
    if (size >= sizeof(base_fonts) / sizeof(base_fonts[0]) || !base_fonts[size]) size = 0;
    if (!current->fixed_width) return base_fonts[size];
    lv_font_t *font = &terminal_fonts[size];
    if (!font->get_glyph_dsc) {
        *font = *base_fonts[size];
        font->get_glyph_dsc = terminal_glyph;
        font->kerning = LV_FONT_KERNING_NONE;
    }
    return font;
}

static void draw_scanlines(lv_event_t *event) {
    lv_obj_t *object = lv_event_get_target_obj(event);
    lv_layer_t *layer = lv_event_get_layer(event);
    const int spacing = current->scanline_spacing;
    if (!spacing) return;
    lv_area_t bounds;
    lv_obj_get_coords(object, &bounds);
    if (lv_obj_get_style_radius(object, 0)) lv_area_increase(&bounds, -3, -3);
    lv_area_t clip;
    if (!lv_area_intersect(&clip, &bounds, &layer->_clip_area)) return;
    lv_draw_rect_dsc_t line;
    lv_draw_rect_dsc_init(&line);
    line.bg_color = lv_color_hex(current->scanline_color);
    line.bg_opa = current->scanline_opacity;
    for (int y = clip.y1 + (spacing - clip.y1 % spacing) % spacing; y <= clip.y2; y += spacing) {
        const lv_area_t area = { .x1 = clip.x1, .x2 = clip.x2, .y1 = y, .y2 = y };
        lv_draw_rect(layer, &line, &area);
    }
}

void panel_theme_scanlines(lv_obj_t *object) {
    if (current->scanline_spacing) lv_obj_add_event_cb(object, draw_scanlines, LV_EVENT_DRAW_MAIN_END, NULL);
}
