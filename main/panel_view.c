#include "panel_view.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_timer.h"
#include "panel_connectivity.h"
#include "panel_fonts.h"
#include "panel_metrics.h"
#include "panel_theme.h"

#define CLOCK_TIME_CHARS 8
#define LOAD_HIGH 75
#define LOAD_CRITICAL 90
#define CPU_THERMAL_WARNING_MARGIN 5
#define CPU_THERMAL_RECOVERY_MARGIN 8
#define MEDIA_MIN_WIDTH 180
#define MEDIA_MIN_HEIGHT 110
#define MEDIA_COMPACT_HEIGHT 126
#define MEDIA_MAX_EXPANSION 34

static const char media_idle_prefix[] = "Sem reprodução · ";

typedef struct {
    lv_obj_t *buttons[PANEL_PC_COMMAND_COUNT], *icons[PANEL_PC_COMMAND_COUNT];
    lv_obj_t *slider, *volume_label, *feedback_label;
    const char *source;
    uint8_t configured;
    bool dragging, mute_value;
    int preview, queued;
    char volume_text[10], feedback[64], request_id[33];
    panel_pc_command_t pending;
    panel_command_access_t sent_access, drag_access;
    int64_t sent_at, deadline, observe_until, feedback_until;
    int sent_value;
} media_view_t;

typedef struct {
    const panel_widget_t *model;
    lv_obj_t *primary, *secondary, *indicator;
    char primary_text[160], secondary_text[PANEL_TEXT_BYTES + sizeof(media_idle_prefix)];
    uint8_t cores[32], displayed_cores;
    uint32_t accent;
    int16_t level;
    bool cpu_temperature;
    bool utilization, home_shortcut, thermal_warning;
    media_view_t *media;
} widget_view_t;

typedef struct {
    lv_obj_t *time_chars[CLOCK_TIME_CHARS], *date, *location;
    lv_obj_t *days[7], *weekdays[7], *day_numbers[7];
    lv_obj_t *temperature, *range, *humidity, *sunset;
    char time_text[CLOCK_TIME_CHARS][2], location_text[PANEL_TEXT_BYTES + 1];
    char temperature_text[12], range_text[40], humidity_text[8], sunset_text[8];
    int date_key;
} clock_view_t;

typedef struct {
    lv_obj_t *layer;
    const panel_snapshot_t *snapshot;
    uint8_t count;
    widget_view_t items[PANEL_SNAPSHOT_PAGE_WIDGETS];
    panel_widget_click_t click;
    clock_view_t clock;
    bool built_in, home;
} page_view_t;

static page_view_t views[2];
static page_view_t *visible, *prepared;
static media_view_t *volume_drag, *pc_pending;

static int at_least_one(int value) { return value > 0 ? value : 1; }

static uint32_t color(uint32_t value, uint32_t fallback) {
    return value == PANEL_DEFAULT_PAINT ? fallback : panel_theme_custom_color(value, PANEL_COLOR_TEXT);
}

static const lv_font_t *font(uint8_t value) {
    return panel_theme_font(value);
}

static const char *symbol(uint8_t icon) {
    static const char *const symbols[] = {
        "", LV_SYMBOL_HOME, LV_SYMBOL_IMAGE, LV_SYMBOL_POWER, LV_SYMBOL_PLAY, LV_SYMBOL_PAUSE,
        LV_SYMBOL_NEXT, LV_SYMBOL_PREV, LV_SYMBOL_VOLUME_MAX, LV_SYMBOL_MUTE, LV_SYMBOL_SETTINGS,
        LV_SYMBOL_REFRESH, LV_SYMBOL_KEYBOARD, LV_SYMBOL_RIGHT
    };
    return icon < sizeof(symbols) / sizeof(symbols[0]) ? symbols[icon] : "";
}

static uint32_t widget_accent(const page_view_t *page, widget_view_t *item) {
    const panel_widget_t *w = item->model;
    const panel_snapshot_t *s = page->snapshot;
    if (w->kind == PANEL_WIDGET_BUTTON) {
        const char *target = panel_snapshot_text(s, w->target);
        if (!strcmp(target, "computer")) return PANEL_THEME_CYAN;
        if (!strcmp(target, "automation")) return PANEL_THEME_MINT;
        if (!strcmp(target, "media")) return PANEL_THEME_VIOLET;
        if (!strcmp(target, "clock")) return PANEL_THEME_GOLD;
        return PANEL_THEME_TEAL;
    }
    if (w->kind == PANEL_WIDGET_STATUS) return PANEL_THEME_MINT;
    if (w->kind == PANEL_WIDGET_MEDIA) return PANEL_THEME_VIOLET;
    if (w->kind == PANEL_WIDGET_CORE_STRIP) return PANEL_THEME_CYAN;
    if (w->kind != PANEL_WIDGET_METRIC && w->kind != PANEL_WIDGET_PROGRESS) return PANEL_THEME_CYAN;

    const char *metric = panel_snapshot_text(s, w->binding.metric);
    const char *id = page->built_in ? panel_snapshot_text(s, w->id) : "";
    static const struct { const char *metric, *id; panel_color_role_t accent; } usage[] = {
        {"cpu.total.percent", "cpu", PANEL_COLOR_CYAN},
        {"gpu.total.percent", "gpu", PANEL_COLOR_VIOLET},
        {"memory.used.percent", "mem", PANEL_COLOR_MINT},
    };
    for (size_t i = 0; i < sizeof(usage) / sizeof(usage[0]); ++i) {
        if (strcmp(metric, usage[i].metric) && strcmp(id, usage[i].id)) continue;
        item->utilization = w->kind == PANEL_WIDGET_PROGRESS;
        return panel_theme_color(usage[i].accent);
    }
    const char *unit = panel_snapshot_text(s, w->unit);
    if (!strcmp(unit, "°C") || strstr(metric, ".temperature.celsius")) return PANEL_THEME_CORAL;
    if (!strcmp(unit, "W") || strstr(metric, ".power.watts")) return PANEL_THEME_POWER;
    return PANEL_THEME_CYAN;
}

static uint32_t load_color(double percent, uint32_t accent) {
    if (percent >= LOAD_CRITICAL) return panel_theme_metric_alert();
    if (percent >= LOAD_HIGH) return PANEL_THEME_GOLD;
    return accent;
}

static lv_obj_t *label(lv_obj_t *parent, int x, int y, int width, bool center, uint32_t rgb, uint8_t size) {
    lv_obj_t *label = lv_label_create(parent);
    if (!label) return NULL;
    lv_label_set_text_static(label, "");
    lv_obj_set_pos(label, x, y);
    lv_obj_set_width(label, at_least_one(width));
    lv_label_set_long_mode(label, LV_LABEL_LONG_CLIP);
    lv_obj_set_style_text_color(label, lv_color_hex(panel_theme_foreground(rgb)), 0);
    lv_obj_set_style_text_font(label, font(size), 0);
    if (center) lv_obj_set_style_text_align(label, LV_TEXT_ALIGN_CENTER, 0);
    return label;
}

static void update_label(lv_obj_t *label, char *buffer, size_t size, const char *text) {
    if (!label || !strcmp(buffer, text)) return;
    snprintf(buffer, size, "%s", text);
    lv_label_set_text_static(label, buffer);
}

static void paint_label(lv_obj_t *label, uint32_t rgb) {
    lv_color_t tint = lv_color_hex(panel_theme_foreground(rgb));
    if (!lv_color_eq(lv_obj_get_style_text_color(label, 0), tint))
        lv_obj_set_style_text_color(label, tint, 0);
}

static void media_feedback(media_view_t *media, const char *message, int64_t now) {
    media->feedback_until = now + 3500;
    update_label(media->feedback_label, media->feedback, sizeof(media->feedback), message);
}

static bool same_command_target(panel_command_access_t a, panel_command_access_t b) {
    return a.epoch == b.epoch && strcmp(a.computer_id, b.computer_id) == 0;
}

bool panel_view_volume_dragging(void) { return volume_drag != NULL; }

void panel_view_cancel_volume_drag(void) {
    if (!volume_drag) return;
    volume_drag->dragging = false;
    volume_drag = NULL;
}

static void send_media_command(media_view_t *media, panel_pc_command_t command, int value, int64_t now) {
    const panel_command_access_t access = panel_metrics_command_access(media->source);
    if (!(access.commands & media->configured & (1u << command))) {
        media_feedback(media, "Indisponível", now);
        return;
    }
    if (pc_pending) {
        if (pc_pending == media && media->pending == PANEL_PC_VOLUME && command == PANEL_PC_VOLUME &&
            same_command_target(media->sent_access, access))
            media->queued = value;
        return;
    }
    panel_pc_request_t request = {.command = command, .value = value, .session_epoch = access.epoch,
        .expires_at = now + 1500};
    snprintf(request.source_id, sizeof(request.source_id), "%s", media->source);
    snprintf(request.computer_id, sizeof(request.computer_id), "%s", access.computer_id);
    panel_client_random_hex(request.request_id, 16);
    if (!panel_connectivity_send_command(&request)) {
        media_feedback(media, "Indisponível", now);
        return;
    }
    pc_pending = media;
    media->sent_access = access;
    media->sent_at = now;
    media->sent_value = value;
    media->observe_until = 0;
    media->pending = command;
    media->deadline = now + 8000;
    memcpy(media->request_id, request.request_id, sizeof(media->request_id));
    media_feedback(media, "Aguardando resposta…", now);
}

static void media_deleted(lv_event_t *event) {
    media_view_t *media = lv_event_get_user_data(event);
    if (volume_drag == media) volume_drag = NULL;
    if (pc_pending == media) pc_pending = NULL;
    free(media);
}

static void media_button(lv_event_t *event) {
    media_view_t *media = lv_event_get_user_data(event);
    lv_obj_t *button = lv_event_get_target_obj(event);
    for (unsigned command = 0; command < PANEL_PC_COMMAND_COUNT; ++command) {
        if (media->buttons[command] != button) continue;
        send_media_command(media, command, command == PANEL_PC_MUTE && media->mute_value,
            esp_timer_get_time() / 1000);
        return;
    }
}

static void media_slider(lv_event_t *event) {
    media_view_t *media = lv_event_get_user_data(event);
    lv_obj_t *slider = lv_event_get_target_obj(event);
    switch (lv_event_get_code(event)) {
        case LV_EVENT_PRESSED:
            volume_drag = media;
            media->dragging = true;
            media->preview = lv_slider_get_value(slider);
            media->drag_access = panel_metrics_command_access(media->source);
            break;
        case LV_EVENT_VALUE_CHANGED:
            if (media->dragging) media->preview = lv_slider_get_value(slider);
            break;
        case LV_EVENT_RELEASED:
            if (!media->dragging) break;
            panel_view_cancel_volume_drag();
            if (same_command_target(media->drag_access, panel_metrics_command_access(media->source)))
                send_media_command(media, PANEL_PC_VOLUME, lv_slider_get_value(slider), esp_timer_get_time() / 1000);
            break;
        case LV_EVENT_PRESS_LOST:
            if (volume_drag == media) panel_view_cancel_volume_drag();
            break;
        default:
            break;
    }
}

static void draw_cores(lv_event_t *event) {
    const widget_view_t *item = lv_event_get_user_data(event);
    lv_obj_t *object = lv_event_get_target_obj(event);
    lv_area_t strip;
    lv_obj_get_coords(object, &strip);
    const int width = lv_area_get_width(&strip);
    const int count = item->displayed_cores;
    lv_draw_rect_dsc_t block;
    lv_draw_rect_dsc_init(&block);
    block.radius = 2;
    block.bg_opa = LV_OPA_COVER;
    for (int i = 0; i < count; ++i) {
        int x1 = strip.x1 + (i * width) / count;
        int x2 = strip.x1 + ((i + 1) * width) / count - 1;
        if (x2 < x1) continue;
        if (x2 > x1 + 2) --x2;
        const uint8_t load = item->cores[i];
        block.bg_color = lv_color_hex(load == UINT8_MAX ? PANEL_THEME_TRACK : PANEL_THEME_CYAN);
        lv_area_t area = {.x1 = x1, .y1 = strip.y1, .x2 = x2, .y2 = strip.y2};
        lv_draw_rect(lv_event_get_layer(event), &block, &area);
        if (load == UINT8_MAX || load == 0) continue;
        if (x2 - x1 >= 3) { ++area.x1; --area.x2; }
        const int height = lv_area_get_height(&strip) - 2;
        if (height <= 0) continue;
        --area.y2;
        area.y1 = area.y2 + 1 - (height * load + 99) / 100;
        block.bg_color = lv_color_hex(PANEL_THEME_YELLOW);
        lv_draw_rect(lv_event_get_layer(event), &block, &area);
    }
}

static void clicked(lv_event_t *event) {
    const panel_widget_t *widget = lv_event_get_user_data(event);
    if (visible && visible->click) visible->click(widget);
}

static lv_obj_t *box(lv_obj_t *parent, int x, int y, int width, int height) {
    lv_obj_t *object = lv_obj_create(parent);
    if (!object) return NULL;
    lv_obj_remove_style_all(object);
    lv_obj_remove_flag(object, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(object, x, y);
    lv_obj_set_size(object, at_least_one(width), at_least_one(height));
    return object;
}

static lv_obj_t *clock_card(lv_obj_t *parent, int x, int y, int width, int height) {
    lv_obj_t *object = box(parent, x, y, width, height);
    if (!object) return NULL;
    panel_theme_card(object, lv_color_hex(PANEL_THEME_SURFACE), lv_color_hex(PANEL_THEME_BORDER));
    return object;
}

static bool render_clock_time(lv_obj_t *layer, clock_view_t *clock) {
#if LV_FONT_MONTSERRAT_44
    const lv_font_t *time_font = font(3);
#else
    const lv_font_t *time_font = font(2);
#endif
    int digit_width = lv_font_get_glyph_width(time_font, '-', 0);
    for (char digit = '0'; digit <= '9'; ++digit)
        digit_width = LV_MAX(digit_width, lv_font_get_glyph_width(time_font, digit, 0));
    const int colon_width = lv_font_get_glyph_width(time_font, ':', 0);
    int x = (PANEL_VIEW_WIDTH - (6 * digit_width + 2 * colon_width)) / 2;
    for (int i = 0; i < CLOCK_TIME_CHARS; ++i) {
        const int width = i == 2 || i == 5 ? colon_width : digit_width;
        lv_obj_t *character = label(layer, x, 6, width, true, PANEL_THEME_TEXT, 2);
        if (!character) return false;
        lv_obj_set_style_text_font(character, time_font, 0);
        clock->time_chars[i] = character;
        x += width;
    }
    return true;
}

static bool render_clock(lv_obj_t *layer, clock_view_t *clock) {
    static const char *const weekdays[] = {"SEG", "TER", "QUA", "QUI", "SEX", "SÁB", "DOM"};
    clock->date_key = -1;
    if (!render_clock_time(layer, clock)) return false;
    clock->date = label(layer, 0, 57, PANEL_VIEW_WIDTH, true, PANEL_THEME_TEXT, 0);
    clock->location = label(layer, 8, 109, 304, true, PANEL_THEME_MUTED, 1);
    if (!clock->date || !clock->location) return false;
    lv_label_set_long_mode(clock->location, LV_LABEL_LONG_DOT);
    for (int i = 0; i < 7; ++i) {
        lv_obj_t *day = clock_card(layer, 8 + 44 * i, 77, 40, 31);
        if (!day) return false;
        lv_obj_set_style_radius(day, 9, 0);
        lv_obj_set_style_bg_color(day, lv_color_hex(PANEL_THEME_TEAL), LV_STATE_CHECKED);
        lv_obj_set_style_border_opa(day, LV_OPA_TRANSP, LV_STATE_CHECKED);
        clock->days[i] = day;
        clock->weekdays[i] = label(day, 0, 0, 40, true, PANEL_THEME_MUTED, 1);
        clock->day_numbers[i] = label(day, 0, 13, 40, true, PANEL_THEME_TEXT, 0);
        if (!clock->weekdays[i] || !clock->day_numbers[i]) return false;
        lv_label_set_text_static(clock->weekdays[i], weekdays[i]);
    }
    lv_obj_t *temperature = clock_card(layer, 8, 125, 120, 47);
    lv_obj_t *humidity = clock_card(layer, 136, 125, 84, 47);
    lv_obj_t *sunset = clock_card(layer, 228, 125, 84, 47);
    if (!temperature || !humidity || !sunset) return false;
    lv_obj_t *temp_title = label(temperature, 0, 1, 120, true, PANEL_THEME_TEXT, 1);
    lv_obj_t *humidity_title = label(humidity, 0, 1, 84, true, PANEL_THEME_TEXT, 1);
    lv_obj_t *sunset_title = label(sunset, 0, 1, 84, true, PANEL_THEME_TEXT, 1);
    if (!temp_title || !humidity_title || !sunset_title) return false;
    lv_label_set_text_static(temp_title, "Temperatura");
    lv_label_set_text_static(humidity_title, "Umidade");
    lv_label_set_text_static(sunset_title, "Pôr do sol");
    clock->temperature = label(temperature, 0, 12, 120, true, PANEL_THEME_YELLOW, 2);
    clock->range = label(temperature, 0, 31, 120, true, PANEL_THEME_MUTED, 1);
    clock->humidity = label(humidity, 0, 17, 84, true, PANEL_THEME_CYAN, 2);
    clock->sunset = label(sunset, 0, 17, 84, true, PANEL_THEME_GOLD, 2);
    return clock->temperature && clock->range && clock->humidity && clock->sunset;
}

static int days_in_month(int year, int month) {
    static const int month_days[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    if (month == -1) return 31;
    return month_days[month] + (month == 1 && year % 4 == 0 && (year % 100 != 0 || year % 400 == 0));
}

static void refresh_clock_date(clock_view_t *clock, const struct tm *date) {
    static const char *const weekdays[] = {
        "Domingo", "Segunda-feira", "Terça-feira", "Quarta-feira", "Quinta-feira", "Sexta-feira", "Sábado"
    };
    static const char *const months[] = {
        "janeiro", "fevereiro", "março", "abril", "maio", "junho",
        "julho", "agosto", "setembro", "outubro", "novembro", "dezembro"
    };
    int year = date ? date->tm_year + 1900 : 0;
    int key = date ? year * 366 + date->tm_yday : 0;
    if (key == clock->date_key) return;
    clock->date_key = key;
    if (date) lv_label_set_text_fmt(clock->date, "%s, %d de %s", weekdays[date->tm_wday],
                                    date->tm_mday, months[date->tm_mon]);
    else lv_label_set_text_static(clock->date, "Aguardando hora");
    int today = date ? (date->tm_wday + 6) % 7 : -1;
    for (int i = 0; i < 7; ++i) {
        bool active = i == today;
        if (active) lv_obj_add_state(clock->days[i], LV_STATE_CHECKED);
        else lv_obj_remove_state(clock->days[i], LV_STATE_CHECKED);
        paint_label(clock->weekdays[i], active ? PANEL_THEME_INK : PANEL_THEME_MUTED);
        paint_label(clock->day_numbers[i], active ? PANEL_THEME_INK : PANEL_THEME_TEXT);
        if (!date) {
            lv_label_set_text_static(clock->day_numbers[i], "–");
            continue;
        }
        int number = date->tm_mday - today + i;
        if (number < 1) number += days_in_month(year, date->tm_mon - 1);
        else if (number > days_in_month(year, date->tm_mon)) number -= days_in_month(year, date->tm_mon);
        lv_label_set_text_fmt(clock->day_numbers[i], "%d", number);
    }
}

static bool clock_local_time(time_t current, int64_t now, struct tm *date) {
    panel_value_t sample;
    panel_metrics_lookup("clock", "clock.utc_offset", now, &sample);
    if (sample.quality != PANEL_DATA_MISSING && sample.kind == PANEL_VALUE_TEXT) {
        char *end;
        long minutes = strtol(sample.value.text, &end, 10);
        if (end != sample.value.text && !*end && minutes >= -840 && minutes <= 840) {
            current += minutes * 60;
            return gmtime_r(&current, date) != NULL;
        }
    }
    return localtime_r(&current, date) != NULL;
}

static void clock_number(char *text, size_t size, const char *metric, const char *unit,
                         int64_t now, bool valid, int minimum, int maximum) {
    panel_value_t sample;
    panel_metrics_lookup("clock", metric, now, &sample);
    if (valid && sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_NUMBER &&
        sample.value.number >= minimum && sample.value.number <= maximum) {
        snprintf(text, size, "%.0f%s", sample.value.number, unit);
    } else snprintf(text, size, "–");
}

static void refresh_clock(clock_view_t *clock, int64_t now, bool clock_ready) {
    struct tm date;
    const bool ready = clock_ready && clock_local_time(time(NULL), now, &date);
    char time_text[CLOCK_TIME_CHARS + 1] = "--:--:--", date_text[11] = "";
    if (ready) {
        strftime(time_text, sizeof(time_text), "%H:%M:%S", &date);
        strftime(date_text, sizeof(date_text), "%Y-%m-%d", &date);
    }
    for (int i = 0; i < CLOCK_TIME_CHARS; ++i) {
        const char character[] = {time_text[i], '\0'};
        update_label(clock->time_chars[i], clock->time_text[i], sizeof(clock->time_text[i]), character);
    }
    refresh_clock_date(clock, ready ? &date : NULL);
    panel_value_t sample;
    panel_metrics_lookup("clock", "clock.location", now, &sample);
    const char *location = sample.quality != PANEL_DATA_MISSING && sample.kind == PANEL_VALUE_TEXT ?
        sample.value.text : "Configure a localização no servidor";
    if (strcmp(clock->location_text, location)) {
        snprintf(clock->location_text, sizeof(clock->location_text), "%s", location);
        lv_label_set_text(clock->location, clock->location_text);
    }
    panel_metrics_lookup("clock", "weather.date", now, &sample);
    const bool today = ready && sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_TEXT &&
        !strcmp(date_text, sample.value.text);
    char temperature[12], humidity[8], low[8], high[8], range[40];
    clock_number(temperature, sizeof(temperature), "weather.temperature", " °C", now, true, -100, 100);
    clock_number(humidity, sizeof(humidity), "weather.humidity", "%", now, true, 0, 100);
    clock_number(low, sizeof(low), "weather.minimum", "°", now, today, -100, 100);
    clock_number(high, sizeof(high), "weather.maximum", "°", now, today, -100, 100);
    snprintf(range, sizeof(range), "%s mín. · %s máx.", low, high);
    update_label(clock->temperature, clock->temperature_text, sizeof(clock->temperature_text), temperature);
    update_label(clock->humidity, clock->humidity_text, sizeof(clock->humidity_text), humidity);
    update_label(clock->range, clock->range_text, sizeof(clock->range_text), range);
    panel_metrics_lookup("clock", "weather.sunset", now, &sample);
    update_label(clock->sunset, clock->sunset_text, sizeof(clock->sunset_text),
                 today && sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_TEXT &&
                 strlen(sample.value.text) == 5 ? sample.value.text : "–");
}

static bool render_home_shortcut(lv_obj_t *card, widget_view_t *item, const char *target,
                                 const char *caption, uint32_t foreground) {
    const panel_widget_t *w = item->model;
    const bool terminal = panel_theme_is_terminal();
    const uint32_t icon_color = terminal ? PANEL_THEME_TEXT : PANEL_THEME_INK;
    lv_obj_t *badge = box(card, (w->width - 36) / 2, 10, 36, 30);
    if (!badge) return false;
    if (!terminal) {
        lv_obj_set_style_bg_color(badge, lv_color_hex(item->accent), 0);
        lv_obj_set_style_bg_opa(badge, LV_OPA_COVER, 0);
        lv_obj_set_style_radius(badge, 9, 0);
    }
    if (!strcmp(target, "clock")) {
        lv_obj_t *dial = box(badge, 9, 6, 18, 18);
        if (!dial) return false;
        lv_obj_set_style_radius(dial, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dial, 2, 0);
        lv_obj_set_style_border_post(dial, true, 0);
        lv_obj_set_style_border_color(dial, lv_color_hex(icon_color), 0);
        static const lv_point_precise_t points[] = {{0, 0}, {0, 5}, {3, 7}};
        lv_obj_t *hands = lv_line_create(dial);
        if (!hands) return false;
        lv_obj_remove_flag(hands, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
        lv_line_set_points(hands, points, 3);
        lv_obj_set_pos(hands, 8, 4);
        lv_obj_set_style_line_width(hands, 2, 0);
        lv_obj_set_style_line_rounded(hands, true, 0);
        lv_obj_set_style_line_color(hands, lv_color_hex(icon_color), 0);
    } else {
        lv_obj_t *icon = label(badge, 0, 0, 36, true, icon_color, 2);
        if (!icon) return false;
        lv_label_set_text_static(icon, symbol(w->icon));
        lv_obj_center(icon);
    }
    const uint32_t caption_color = terminal ? panel_theme_color(PANEL_COLOR_SHORTCUT_TEXT) : foreground;
    item->primary = label(card, 4, 47, w->width - 8, true, caption_color, 0);
    if (!item->primary) return false;
    update_label(item->primary, item->primary_text, sizeof(item->primary_text), caption);
    return true;
}

static bool render_progress(lv_obj_t *card, widget_view_t *item, uint32_t foreground) {
    const panel_widget_t *w = item->model;
    const lv_color_t fill = lv_color_hex(panel_theme_progress_color(item->accent, item->utilization));
    if (w->arc) {
        lv_obj_t *gauge = lv_arc_create(card);
        if (!gauge) return false;
        int size = at_least_one(LV_MIN(w->width, w->height) - 4);
        lv_obj_set_size(gauge, size, size);
        lv_obj_align(gauge, LV_ALIGN_TOP_MID, 0, 2);
        lv_obj_remove_flag(gauge, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_style(gauge, NULL, LV_PART_KNOB);
        lv_arc_set_bg_angles(gauge, 135, 45);
        lv_arc_set_range(gauge, 0, 1000);
        lv_obj_set_style_arc_width(gauge, 6, LV_PART_MAIN);
        lv_obj_set_style_arc_width(gauge, 6, LV_PART_INDICATOR);
        lv_obj_set_style_arc_rounded(gauge, true, LV_PART_MAIN);
        lv_obj_set_style_arc_rounded(gauge, true, LV_PART_INDICATOR);
        lv_obj_set_style_arc_color(gauge, lv_color_hex(PANEL_THEME_TRACK), LV_PART_MAIN);
        lv_obj_set_style_arc_color(gauge, fill, LV_PART_INDICATOR);
        item->indicator = gauge;
        item->primary = label(card, 2, w->height / 3, w->width - 4, true, foreground, w->font);
        item->secondary = label(card, 2, (w->height * 3) / 4, w->width - 4, true, item->accent, 1);
    } else {
        lv_obj_t *bar = lv_bar_create(card);
        if (!bar) return false;
        lv_obj_set_pos(bar, 5, w->height > 13 ? w->height - 12 : 0);
        lv_obj_set_size(bar, at_least_one(w->width - 10), 6);
        lv_obj_set_style_bg_color(bar, lv_color_hex(PANEL_THEME_TRACK), LV_PART_MAIN);
        lv_obj_set_style_bg_color(bar, fill, LV_PART_INDICATOR);
        lv_bar_set_range(bar, 0, 1000);
        item->indicator = bar;
        item->primary = label(card, 5, 17, w->width - 10, false, foreground, w->font);
        item->secondary = label(card, 5, 1, w->width - 10, false, item->accent, 1);
    }
    return item->primary && item->secondary;
}

static bool render_media(lv_obj_t *card, page_view_t *page, widget_view_t *item) {
    const panel_widget_t *w = item->model;
    media_view_t *media = calloc(1, sizeof(*media));
    if (!media) return false;
    item->media = media;
    media->source = panel_snapshot_text(page->snapshot, w->binding.source);
    media->queued = -1;
    lv_obj_add_event_cb(card, media_deleted, LV_EVENT_DELETE, media);
    const int title_y = 20;
    item->secondary = label(card, 6, 3, w->width - 12, false, PANEL_THEME_VIOLET, 1);
    item->primary = label(card, 6, title_y, w->width - 12, false, PANEL_THEME_TEXT, w->font);
    if (!item->primary || !item->secondary) return false;
    if (page->built_in) {
        const int title_height = 2 * lv_font_get_line_height(font(w->font));
        lv_obj_set_style_text_line_space(item->primary, 0, LV_PART_MAIN);
        lv_obj_set_height(item->primary, title_height);
        lv_label_set_long_mode(item->primary, LV_LABEL_LONG_MODE_DOTS);
    }
    if (w->width < MEDIA_MIN_WIDTH || w->height < MEDIA_MIN_HEIGHT || !w->media_controls) return true;
    media->configured = w->media_controls;
    const panel_pc_command_t positions[] = {PANEL_PC_PREVIOUS, PANEL_PC_PLAY_PAUSE, PANEL_PC_NEXT, PANEL_PC_MUTE};
    const char *icons[] = {LV_SYMBOL_PREV, LV_SYMBOL_PLAY, LV_SYMBOL_NEXT, LV_SYMBOL_MUTE};
    const int button_width = (w->width - 12) / 4;
    const int extra_height = LV_CLAMP(0, w->height - MEDIA_COMPACT_HEIGHT, MEDIA_MAX_EXPANSION);
    const int button_height = 27 + extra_height / 2;
    const int slider_height = 11;
    const int knob_padding = 5;
    int button_y = 42;
    int volume_y = 81 + extra_height * 3 / 4;
    int feedback_y = 94 + extra_height;
    if (page->built_in) {
        const int bottom_margin = 12;
        const int content_bottom = w->height - lv_obj_get_style_space_top(card, LV_PART_MAIN);
        volume_y = content_bottom - bottom_margin - slider_height - knob_padding;
        button_y = volume_y - 12 - button_height;
        feedback_y = button_y - lv_font_get_line_height(font(1));
    }
    for (unsigned i = 0; i < 4; ++i) {
        const panel_pc_command_t command = positions[i];
        if (!(media->configured & (1u << command))) continue;
        lv_obj_t *button = box(card, 6 + i * button_width, button_y, button_width - 4, button_height);
        if (!button) return false;
        media->buttons[command] = button;
        panel_theme_card(button, lv_color_hex(PANEL_THEME_CHROME), lv_color_hex(PANEL_THEME_BORDER));
        lv_obj_add_flag(button, LV_OBJ_FLAG_CLICKABLE | LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(button, media_button, LV_EVENT_CLICKED, media);
        media->icons[command] = label(button, 0, 0, button_width - 6, true, PANEL_THEME_VIOLET, 0);
        if (!media->icons[command]) return false;
        lv_obj_center(media->icons[command]);
        lv_label_set_text_static(media->icons[command], icons[i]);
    }
    if (media->configured & (1u << PANEL_PC_VOLUME)) {
        media->slider = lv_slider_create(card);
        if (!media->slider) return false;
        lv_obj_set_pos(media->slider, 13, volume_y);
        lv_obj_set_size(media->slider, w->width - 70, slider_height);
        if (page->built_in) lv_obj_set_style_pad_ver(media->slider, knob_padding, LV_PART_KNOB);
        lv_obj_set_ext_click_area(media->slider, 7);
        lv_slider_set_range(media->slider, 0, 100);
        lv_obj_set_style_bg_color(media->slider, lv_color_hex(PANEL_THEME_TRACK), LV_PART_MAIN);
        const lv_color_t volume_tint = lv_color_hex(panel_theme_progress_color(PANEL_THEME_VIOLET, false));
        lv_obj_set_style_bg_color(media->slider, volume_tint, LV_PART_INDICATOR);
        lv_obj_set_style_bg_color(media->slider, volume_tint, LV_PART_KNOB);
        lv_obj_add_flag(media->slider, LV_OBJ_FLAG_HIDDEN);
        lv_obj_add_event_cb(media->slider, media_slider, LV_EVENT_ALL, media);
        media->volume_label = label(card, w->width - 48, volume_y - 4, 44, true, PANEL_THEME_VIOLET, 1);
        if (!media->volume_label) return false;
        lv_obj_add_flag(media->volume_label, LV_OBJ_FLAG_HIDDEN);
    }
    media->feedback_label = label(card, 6, feedback_y, w->width - 12, false, PANEL_THEME_MUTED, 1);
    return media->feedback_label != NULL;
}

static bool render_widget(page_view_t *page, widget_view_t *item) {
    const panel_widget_t *w = item->model;
    const uint32_t foreground = color(w->foreground, PANEL_THEME_TEXT);
    item->accent = widget_accent(page, item);
    item->home_shortcut = page->built_in && page->home && w->kind == PANEL_WIDGET_BUTTON && w->target;
    const bool terminal_shortcut = item->home_shortcut && panel_theme_is_terminal();
    const bool tinted_shortcut = item->home_shortcut && !terminal_shortcut;
    item->cpu_temperature = page->built_in && w->kind == PANEL_WIDGET_METRIC &&
        !strcmp(panel_snapshot_text(page->snapshot, w->binding.metric), "cpu.package.temperature.celsius");
    lv_obj_t *card = box(page->layer, w->x, w->y - PANEL_CONTENT_TOP, w->width, w->height);
    if (!card) return false;
    if (w->kind != PANEL_WIDGET_TEXT || w->background != PANEL_DEFAULT_PAINT) {
        lv_color_t background = lv_color_hex(terminal_shortcut ? panel_theme_color(PANEL_COLOR_SHORTCUT) : PANEL_THEME_SURFACE);
        if (tinted_shortcut) background = panel_theme_shortcut_tint(item->accent, 42);
        if (w->background != PANEL_DEFAULT_PAINT)
            background = lv_color_hex(panel_theme_custom_color(w->background, PANEL_COLOR_SURFACE));
        const lv_color_t border = tinted_shortcut ? panel_theme_shortcut_tint(item->accent, 122) : lv_color_hex(PANEL_THEME_BORDER);
        panel_theme_card(card, background, border);
    }
    const char *caption = panel_snapshot_text(page->snapshot, w->text);
    if (w->kind == PANEL_WIDGET_PROGRESS) {
        if (!render_progress(card, item, foreground)) return false;
        update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), caption);
    } else if (w->kind == PANEL_WIDGET_CORE_STRIP) {
        item->primary = label(card, 5, 0, w->width - 10, false, color(w->foreground, item->accent), 1);
        item->indicator = box(card, 5, w->height / 2, w->width - 10, w->height / 2 - 3);
        if (!item->primary || !item->indicator) return false;
        memset(item->cores, UINT8_MAX, sizeof(item->cores));
        item->displayed_cores = page->built_in && w->count > 8 ? 8 : w->count;
        lv_obj_add_event_cb(item->indicator, draw_cores, LV_EVENT_DRAW_MAIN, item);
    } else if (w->kind == PANEL_WIDGET_BUTTON) {
        lv_obj_add_flag(card, LV_OBJ_FLAG_CLICKABLE);
        lv_color_t pressed = lv_color_hex(PANEL_THEME_PRESSED);
        if (tinted_shortcut) pressed = panel_theme_shortcut_tint(item->accent, 70);
        else if (terminal_shortcut) pressed = lv_color_mix(pressed, lv_color_hex(panel_theme_color(PANEL_COLOR_SHORTCUT)), LV_OPA_30);
        lv_obj_set_style_bg_color(card, pressed, LV_STATE_PRESSED);
        if (item->home_shortcut) {
            lv_obj_set_style_border_color(card, lv_color_hex(terminal_shortcut ? PANEL_THEME_TEXT : item->accent), LV_STATE_PRESSED);
        }
        lv_obj_add_event_cb(card, clicked, LV_EVENT_CLICKED, (void *)w);
        if (item->home_shortcut) {
            return render_home_shortcut(card, item, panel_snapshot_text(page->snapshot, w->target), caption, foreground);
        }
        item->primary = label(card, 4, 0, w->width - 8, true, foreground, w->font);
        if (!item->primary) return false;
        if (w->action) {
            const int title_height = font(w->font)->line_height;
            const int state_height = font(1)->line_height;
            const int rows_height = title_height + 3 + state_height;
            const char *icon = symbol(w->icon);
            lv_obj_set_height(item->primary, title_height);
            lv_label_set_long_mode(item->primary, LV_LABEL_LONG_DOT);
            lv_label_set_text_fmt(item->primary, "%s%s%s", icon, *icon ? " " : "", caption);
            if (w->action_switch && w->height >= rows_height + 4) {
                const int top = (w->height - rows_height) / 2;
                lv_obj_set_y(item->primary, top);
                item->secondary = label(card, 4, top + title_height + 3, w->width - 8, true, PANEL_THEME_MUTED, 1);
                if (!item->secondary) return false;
            } else lv_obj_center(item->primary);
            return true;
        }
        lv_label_set_long_mode(item->primary, LV_LABEL_LONG_WRAP);
        lv_obj_center(item->primary);
    } else if (w->kind == PANEL_WIDGET_MEDIA) {
        return render_media(card, page, item);
    } else if (w->kind == PANEL_WIDGET_TEXT || w->kind == PANEL_WIDGET_CLOCK) {
        item->primary = label(card, 0, 0, w->width, w->kind == PANEL_WIDGET_CLOCK, foreground, w->font);
        if (!item->primary) return false;
        if (w->kind == PANEL_WIDGET_CLOCK) lv_obj_center(item->primary);
        else {
            static const lv_text_align_t align[] = {LV_TEXT_ALIGN_LEFT, LV_TEXT_ALIGN_CENTER, LV_TEXT_ALIGN_RIGHT};
            lv_obj_set_style_text_align(item->primary, align[w->align], 0);
            lv_obj_set_height(item->primary, w->height);
            lv_label_set_long_mode(item->primary, LV_LABEL_LONG_WRAP);
            update_label(item->primary, item->primary_text, sizeof(item->primary_text), caption);
        }
    } else {
        const uint32_t caption_color = w->kind == PANEL_WIDGET_METRIC ? color(w->foreground, item->accent) : item->accent;
        item->secondary = label(card, 6, 3, w->width - 12, false, caption_color, 1);
        item->primary = label(card, 6, w->height >= 40 ? 20 : 16, w->width - 12, false, foreground, w->font);
        if (!item->primary || !item->secondary) return false;
        update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), caption);
    }
    item->level = -2;
    return true;
}

void panel_view_clear(void) {
    panel_view_discard();
    if (!visible) return;
    lv_obj_delete(visible->layer);
    visible = NULL;
}

void panel_view_discard(void) {
    if (!prepared) return;
    lv_obj_delete(prepared->layer);
    prepared = NULL;
}

bool panel_view_prepare(lv_obj_t *screen, const panel_snapshot_t *snapshot, uint8_t index,
                        bool built_in, panel_widget_click_t click) {
    panel_view_discard();
    if (index >= snapshot->page_count) return false;
    const panel_page_t *page = &snapshot->pages[index];
    const bool clock_page = built_in && !strcmp(panel_snapshot_text(snapshot, page->id), "clock");
    lv_mem_monitor_t memory = {0};
    lv_mem_monitor(&memory);
    if (memory.total_size && memory.free_size < (clock_page ? 12288 : 2048 + 1600 * page->count)) return false;
    page_view_t *candidate = visible == &views[0] ? &views[1] : &views[0];
    memset(candidate, 0, sizeof(*candidate));
    candidate->snapshot = snapshot;
    candidate->built_in = built_in;
    candidate->home = index == snapshot->home;
    candidate->click = click;
    candidate->layer = box(screen, 0, PANEL_CONTENT_TOP, PANEL_VIEW_WIDTH, PANEL_CONTENT_END - PANEL_CONTENT_TOP);
    if (!candidate->layer) return false;
    lv_obj_add_flag(candidate->layer, LV_OBJ_FLAG_HIDDEN);
    if (clock_page && !render_clock(candidate->layer, &candidate->clock)) {
        lv_obj_delete(candidate->layer);
        return false;
    }
    for (uint8_t i = 0; !clock_page && i < page->count; ++i) {
        widget_view_t *item = &candidate->items[i];
        item->model = &snapshot->widgets[page->first + i];
        if (!render_widget(candidate, item)) {
            lv_obj_delete(candidate->layer);
            candidate->layer = NULL;
            return false;
        }
        ++candidate->count;
    }
    prepared = candidate;
    return true;
}

void panel_view_activate(void) {
    if (!prepared) return;
    if (visible) lv_obj_delete(visible->layer);
    visible = prepared;
    prepared = NULL;
    lv_obj_move_background(visible->layer);
    lv_obj_remove_flag(visible->layer, LV_OBJ_FLAG_HIDDEN);
}

bool panel_view_show(lv_obj_t *screen, const panel_snapshot_t *snapshot, uint8_t index,
                     bool built_in, panel_widget_click_t click) {
    if (!panel_view_prepare(screen, snapshot, index, built_in, click)) return false;
    panel_view_activate();
    return true;
}

static void metric_text(char *text, size_t capacity, const panel_value_t *sample, unsigned decimals, const char *unit) {
    if (sample->quality == PANEL_DATA_STALE) snprintf(text, capacity, "Desatualizado");
    else if (sample->quality != PANEL_DATA_FRESH) snprintf(text, capacity, "%s%s", unit[0] ? "-- " : "Indisponível", unit);
    else if (sample->kind == PANEL_VALUE_NUMBER) {
        double magnitude = sample->value.number;
        if (magnitude > 1e12 || magnitude < -1e12) snprintf(text, capacity, "%.3g %s", magnitude, unit);
        else snprintf(text, capacity, "%.*f%s%s", (int)decimals, magnitude, unit[0] ? " " : "", unit);
    } else if (sample->kind == PANEL_VALUE_TEXT) snprintf(text, capacity, "%s", sample->value.text);
    else if (sample->kind == PANEL_VALUE_FLAG) snprintf(text, capacity, "%s", sample->value.flag ? "Ativo" : "Inativo");
    else snprintf(text, capacity, "Indisponível");
}

static void update_progress(widget_view_t *item, const panel_snapshot_t *snapshot,
                            const panel_value_t *sample, const char *caption) {
    const panel_widget_t *w = item->model;
    int level = -1;
    const bool valid = sample->quality == PANEL_DATA_FRESH && sample->kind == PANEL_VALUE_NUMBER;
    if (valid) {
        double fraction = (sample->value.number - w->minimum) / (w->maximum - w->minimum);
        level = fraction <= 0 ? 0 : fraction >= 1 ? 1000 : (int)(fraction * 1000 + 0.5);
    }
    uint32_t rgb = item->accent;
    if (item->utilization) {
        const char *state = "";
        if (valid) {
            const double load = sample->value.number;
            rgb = load_color(load, rgb);
            if (load >= LOAD_CRITICAL) state = " · Crítica";
            else if (load >= LOAD_HIGH) state = " · Alta";
        } else if (sample->quality == PANEL_DATA_STALE) {
            state = " · Vencido";
            rgb = PANEL_THEME_GOLD;
        }
        if (strcmp(panel_snapshot_text(snapshot, w->binding.metric), "memory.used.percent")) {
            char text[sizeof(item->secondary_text)];
            snprintf(text, sizeof(text), "%s%s", caption, state);
            update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), text);
        }
        paint_label(item->secondary, rgb);
    }
    paint_label(item->primary, color(w->foreground, valid ? rgb :
        sample->quality == PANEL_DATA_STALE ? PANEL_THEME_GOLD : PANEL_THEME_DISABLED));
    lv_color_t tint = lv_color_hex(panel_theme_progress_color(rgb, item->utilization));
    if (w->arc) {
        if (!lv_color_eq(lv_obj_get_style_arc_color(item->indicator, LV_PART_INDICATOR), tint))
            lv_obj_set_style_arc_color(item->indicator, tint, LV_PART_INDICATOR);
        if (level != item->level) {
            lv_arc_set_value(item->indicator, level < 0 ? 0 : level);
            lv_obj_set_style_arc_opa(item->indicator, valid ? LV_OPA_COVER : LV_OPA_TRANSP, LV_PART_INDICATOR);
        }
    } else {
        if (!lv_color_eq(lv_obj_get_style_bg_color(item->indicator, LV_PART_INDICATOR), tint))
            lv_obj_set_style_bg_color(item->indicator, tint, LV_PART_INDICATOR);
        if (level != item->level)
            lv_bar_set_value(item->indicator, level < 0 ? 0 : level, LV_ANIM_OFF);
    }
    item->level = level;
}

static void finish_media_command(media_view_t *media, const char *status, int64_t now) {
    pc_pending = NULL;
    const int queued = media->queued;
    media->queued = -1;
    if (strcmp(status, "accepted") == 0) {
        if (queued >= 0 && !media->dragging &&
            same_command_target(media->sent_access, panel_metrics_command_access(media->source))) {
            send_media_command(media, PANEL_PC_VOLUME, queued, now);
            return;
        }
        if (media->pending == PANEL_PC_VOLUME) {
            media->observe_until = now + 8000;
            media_feedback(media, "Aceito · aguardando leitura", now);
        } else media_feedback(media, "Aceito pelo Windows", now);
    } else {
        media_feedback(media, strcmp(status, "uncertain") == 0 ? "Resultado incerto" :
            strcmp(status, "expired") == 0 ? "Comando expirado" :
            strcmp(status, "failed") == 0 ? "Comando recusado" : "Indisponível", now);
    }
}

static void refresh_media(page_view_t *page, widget_view_t *item, int64_t now, bool online) {
    media_view_t *media = item->media;
    panel_value_t player, title, playing, volume, mute;
    panel_metrics_lookup(media->source, "media.player", now, &player);
    panel_metrics_lookup(media->source, "media.playing", now, &playing);
    panel_metrics_lookup(media->source, "audio.volume.percent", now, &volume);
    panel_metrics_lookup(media->source, "audio.mute", now, &mute);
    panel_metrics_read(page->snapshot, item->model, now, &title);
    const bool has_playing = playing.quality == PANEL_DATA_FRESH && playing.kind == PANEL_VALUE_FLAG;
    const bool has_volume = volume.quality == PANEL_DATA_FRESH && volume.kind == PANEL_VALUE_NUMBER &&
        volume.value.number >= 0 && volume.value.number <= 100;
    const bool has_mute = mute.quality == PANEL_DATA_FRESH && mute.kind == PANEL_VALUE_FLAG;
    const char *name = player.quality == PANEL_DATA_FRESH && player.kind == PANEL_VALUE_TEXT ?
        player.value.text : panel_snapshot_text(page->snapshot, item->model->text);
    char heading[sizeof(item->secondary_text)];
    snprintf(heading, sizeof(heading), "%s%.*s", has_playing ?
        (playing.value.flag ? "Tocando · " : media_idle_prefix) : "", PANEL_TEXT_BYTES, name);
    update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), heading);
    const char *title_text = title.quality == PANEL_DATA_FRESH && title.kind == PANEL_VALUE_TEXT ?
        title.value.text : "Sem mídia";
    if (page->built_in) {
        if (strcmp(item->primary_text, title_text)) {
            snprintf(item->primary_text, sizeof(item->primary_text), "%s", title_text);
            lv_label_set_text(item->primary, item->primary_text);
        }
    } else {
        update_label(item->primary, item->primary_text, sizeof(item->primary_text), title_text);
    }

    const panel_command_access_t access = panel_metrics_command_access(media->source);
    uint8_t eligible = online ? access.commands & media->configured : 0;
    if (!has_mute) eligible &= ~(1u << PANEL_PC_MUTE);
    if (!has_volume) eligible &= ~(1u << PANEL_PC_VOLUME);
    if (media->dragging && (!(eligible & (1u << PANEL_PC_VOLUME)) ||
        !same_command_target(media->drag_access, access))) panel_view_cancel_volume_drag();
    if (pc_pending == media) {
        if (!online || !same_command_target(media->sent_access, access) || media->deadline <= now)
            finish_media_command(media, "uncertain", now);
    }
    if (media->observe_until) {
        if (!online || !(eligible & (1u << PANEL_PC_VOLUME)) || !same_command_target(media->sent_access, access)) {
            media->observe_until = 0;
            media_feedback(media, "Leitura indisponível", now);
        } else if (volume.received_at > media->sent_at && abs((int)(volume.value.number + 0.5) - media->sent_value) <= 1) {
            media->observe_until = 0;
            media_feedback(media, "Volume confirmado", now);
        } else if (media->observe_until <= now) {
            media->observe_until = 0;
            media_feedback(media, "Volume sem confirmação", now);
        }
    }
    if (pc_pending != media && !media->observe_until && media->feedback_until <= now)
        update_label(media->feedback_label, media->feedback, sizeof(media->feedback), "");

    for (unsigned command = 0; command < PANEL_PC_COMMAND_COUNT; ++command) {
        if (!media->buttons[command]) continue;
        lv_obj_set_flag(media->buttons[command], LV_OBJ_FLAG_HIDDEN, !(eligible & (1u << command)));
        if (pc_pending) lv_obj_add_state(media->buttons[command], LV_STATE_DISABLED);
        else lv_obj_remove_state(media->buttons[command], LV_STATE_DISABLED);
    }
    const char *play_icon = has_playing && playing.value.flag ? LV_SYMBOL_PAUSE : LV_SYMBOL_PLAY;
    const char *mute_icon = has_mute && mute.value.flag ? LV_SYMBOL_VOLUME_MAX : LV_SYMBOL_MUTE;
    if (media->icons[PANEL_PC_PLAY_PAUSE] && strcmp(lv_label_get_text(media->icons[PANEL_PC_PLAY_PAUSE]), play_icon))
        lv_label_set_text_static(media->icons[PANEL_PC_PLAY_PAUSE], play_icon);
    if (media->icons[PANEL_PC_MUTE] && strcmp(lv_label_get_text(media->icons[PANEL_PC_MUTE]), mute_icon))
        lv_label_set_text_static(media->icons[PANEL_PC_MUTE], mute_icon);
    media->mute_value = has_mute && !mute.value.flag;
    if (!media->slider) return;
    const bool can_set_volume = (eligible & (1u << PANEL_PC_VOLUME)) != 0;
    lv_obj_set_flag(media->slider, LV_OBJ_FLAG_HIDDEN, !can_set_volume);
    lv_obj_set_flag(media->volume_label, LV_OBJ_FLAG_HIDDEN, !can_set_volume);
    if (!can_set_volume) return;
    if (pc_pending && (pc_pending != media || media->pending != PANEL_PC_VOLUME))
        lv_obj_add_state(media->slider, LV_STATE_DISABLED);
    else lv_obj_remove_state(media->slider, LV_STATE_DISABLED);
    const bool setting_volume = pc_pending == media && media->pending == PANEL_PC_VOLUME;
    const int level = media->dragging ? media->preview : media->queued >= 0 ? media->queued :
        setting_volume || media->observe_until ? media->sent_value : (int)(volume.value.number + 0.5);
    if (!media->dragging && lv_slider_get_value(media->slider) != level)
        lv_slider_set_value(media->slider, level, LV_ANIM_OFF);
    char level_text[10];
    snprintf(level_text, sizeof(level_text), "%d%%", level);
    update_label(media->volume_label, media->volume_text, sizeof(media->volume_text), level_text);
}

static void refresh_item(page_view_t *page, widget_view_t *item, int64_t now, bool clock_ready, bool online) {
    const panel_snapshot_t *s = page->snapshot;
    const panel_widget_t *w = item->model;
    if (w->kind == PANEL_WIDGET_TEXT || item->home_shortcut) return;
    if (item->media) {
        refresh_media(page, item, now, online);
        return;
    }
    if (w->kind == PANEL_WIDGET_BUTTON && w->action) {
        if (item->secondary) {
            panel_value_t sample;
            panel_metrics_read(s, w, now, &sample);
            const char *state = online && sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_FLAG ?
                (sample.value.flag ? "Ligado" : "Desligado") : "";
            update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), state);
        }
        return;
    }
    char text[sizeof(item->primary_text)];
    const char *caption = panel_snapshot_text(s, w->text);
    if (w->kind == PANEL_WIDGET_BUTTON) {
        const char *icon = symbol(w->icon);
        const char *observed = "";
        if (w->binding.source) {
            panel_value_t sample;
            panel_metrics_read(s, w, now, &sample);
            if (sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_FLAG)
                observed = sample.value.flag ? "Ativo" : "Inativo";
            else if (sample.quality == PANEL_DATA_STALE) observed = "Desatualizado";
            else observed = "Sem estado";
        }
        snprintf(text, sizeof(text), "%s%s%s%s%s%s", icon, *icon ? " " : "", caption,
            *observed ? "\n" : "", observed, w->target ? "" : "\nIndisponível");
    } else if (w->kind == PANEL_WIDGET_CLOCK) {
        time_t current = time(NULL);
        struct tm local;
        if (!clock_ready || !clock_local_time(current, now, &local)) snprintf(text, sizeof(text), "--:--\nAguardando hora");
        else strftime(text, sizeof(text), w->clock_12h ? (w->clock_date ? "%I:%M:%S %p\n%d/%m/%Y" : "%I:%M:%S %p") :
            (w->clock_date ? "%H:%M:%S\n%d/%m/%Y" : "%H:%M:%S"), &local);
    } else {
        panel_value_t sample;
        panel_metrics_read(s, w, now, &sample);
        bool thermal_warning = false;
        if (item->cpu_temperature) {
            double tj_max = 0;
            if (sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_NUMBER) {
                panel_value_t limit;
                panel_metrics_lookup("pc-monitor", "cpu.package.tjmax.celsius", now, &limit);
                if (limit.quality == PANEL_DATA_FRESH && limit.kind == PANEL_VALUE_NUMBER &&
                    limit.value.number >= 1 && limit.value.number <= 150)
                    tj_max = limit.value.number;
            }
            if (sample.quality != PANEL_DATA_FRESH) {
                panel_value_t average;
                panel_metrics_lookup("pc-monitor", "cpu.cores.average.temperature.celsius", now, &average);
                if (average.quality == PANEL_DATA_FRESH && average.kind == PANEL_VALUE_NUMBER) {
                    sample = average;
                    caption = "Temp. média CPU";
                }
            }
            panel_value_t headroom;
            panel_metrics_lookup("pc-monitor", "cpu.thermal.headroom.celsius", now, &headroom);
            const bool has_headroom = headroom.quality == PANEL_DATA_FRESH && headroom.kind == PANEL_VALUE_NUMBER;
            if (sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_NUMBER &&
                (has_headroom || tj_max > 0)) {
                double margin = has_headroom ? headroom.value.number : tj_max - sample.value.number;
                if (tj_max > 0) margin = LV_MIN(margin, tj_max - sample.value.number);
                thermal_warning = margin <= CPU_THERMAL_WARNING_MARGIN ||
                    (item->thermal_warning && margin < CPU_THERMAL_RECOVERY_MARGIN);
            }
            item->thermal_warning = thermal_warning;
            update_label(item->secondary, item->secondary_text, sizeof(item->secondary_text), caption);
        }
        if (w->kind == PANEL_WIDGET_CORE_STRIP) {
            uint8_t values[32];
            memset(values, UINT8_MAX, sizeof(values));
            if (sample.quality == PANEL_DATA_FRESH && sample.kind == PANEL_VALUE_LOGICAL)
                memcpy(values, sample.value.logical, sizeof(values));
            unsigned count = w->count;
            if (page->built_in) {
                count = item->displayed_cores;
                if (sample.quality == PANEL_DATA_FRESH && sample.logical_total)
                    count = LV_MIN(sample.logical_total, w->count);
            }
            if (count != item->displayed_cores || memcmp(item->cores, values, sizeof(values))) {
                memcpy(item->cores, values, sizeof(values));
                item->displayed_cores = count;
                lv_obj_invalidate(item->indicator);
            }
            unsigned available = 0;
            for (unsigned i = 0; i < count; ++i) available += values[i] != UINT8_MAX;
            const char *state = sample.quality == PANEL_DATA_STALE ? "  ·  Desatualizado" :
                !available ? "  ·  Indisponível" : available < count ? "  ·  Parcial" : "";
            snprintf(text, sizeof(text), "%s  %u–%u%s", caption, (unsigned)w->offset + 1,
                (unsigned)w->offset + count, state);
        } else {
            if (w->kind == PANEL_WIDGET_PROGRESS && sample.quality == PANEL_DATA_FRESH && sample.kind != PANEL_VALUE_NUMBER)
                sample.quality = PANEL_DATA_MISSING;
            const char *unit = w->unit ? panel_snapshot_text(s, w->unit) : sample.unit;
            if (item->utilization && sample.quality != PANEL_DATA_FRESH) snprintf(text, sizeof(text), "–");
            else metric_text(text, sizeof(text), &sample, w->decimals, unit);
            if (w->kind == PANEL_WIDGET_PROGRESS) update_progress(item, s, &sample, caption);
            else {
                const uint32_t rgb = sample.quality == PANEL_DATA_FRESH ? item->accent :
                    sample.quality == PANEL_DATA_STALE ? PANEL_THEME_GOLD : PANEL_THEME_DISABLED;
        paint_label(item->primary, thermal_warning ? panel_theme_metric_alert() : color(w->foreground, rgb));
            }
        }
    }
    update_label(item->primary, item->primary_text, sizeof(item->primary_text), text);
}

void panel_view_refresh(int64_t now, bool clock_ready, bool online) {
    panel_pc_result_t result;
    if (panel_connectivity_take_command_result(&result) && pc_pending && !strcmp(pc_pending->request_id, result.request_id))
        finish_media_command(pc_pending, result.status, now);
    if (!visible) return;
    if (visible->clock.time_chars[0]) refresh_clock(&visible->clock, now, clock_ready);
    for (uint8_t i = 0; i < visible->count; ++i) refresh_item(visible, &visible->items[i], now, clock_ready, online);
}
