/* CYD ESP32-2432S028R (ILI9341 + XPT2046) - firmware demonstrador ESP-IDF 5.4.x */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lvgl.h"
#include "sdkconfig.h"
#include "board_config.h"
#include "board_display.h"
#include "board_touch.h"
#include "driver/ledc.h"
#include "panel_connectivity.h"
#include "panel_fonts.h"
#include "panel_theme.h"
#include "panel_view.h"

#define AUTO_INTERVAL_MS 10000
#define IDLE_AFTER_TOUCH_MS 30000
#define ACTION_ERROR_NOTICE_MS 3000

static const char *TAG = "cyd-panel";
static lv_display_t *display;
static lv_indev_t *pointer;
typedef struct {
    lv_obj_t *title_label, *mode_button_label, *mode_button;
    lv_obj_t *network_label, *network_icon, *network_slash;
    lv_obj_t *action_notice, *action_notice_label;
} panel_chrome_t;

static panel_chrome_t chrome;
static bool autorotate = false;
static uint8_t page_index = 0;
static int64_t last_interaction_ms = 0;
static int64_t last_auto_ms = 0;
static int8_t pending_swipe = 0;
static bool touch_prev = false;
static int16_t touch_start_x = 0;
static int16_t touch_start_y = 0;
static int16_t last_x = 0;
static int16_t last_y = 0;
static bool touch_swiping = false;
static bool touch_cancelled = false;
static bool network_started;
static esp_err_t network_start_error;
static lv_obj_t *setup_overlay;
static lv_obj_t *setup_details;
static lv_obj_t *setup_message;
static lv_obj_t *settings_overlay;
static bool settings_requested;
static char local_theme[PANEL_THEME_ID_SIZE];
static const char *requested_local_theme;
static panel_managed_theme_t managed_theme;
static panel_theme_request_t requested_theme;
static uint32_t appearance_generation = 1, appearance_revision;
static bool appearance_binding_changed;
static panel_connectivity_status_t network_status;
static int64_t last_network_update_ms;
static int64_t mode_pending_until;
static uint8_t applied_brightness = 100;
static bool backlight_pwm;
static uint32_t auto_interval_ms = AUTO_INTERVAL_MS;
static uint32_t idle_resume_ms = IDLE_AFTER_TOUCH_MS;
static panel_snapshot_t *local_snapshot, *current_snapshot;
static panel_snapshot_t *automation_snapshot;
static int factory_automation_page = -1;
static int pending_page = -1;
static int64_t last_view_refresh_ms, action_deadline;
static int64_t action_notice_until;
static bool action_notice_error;
static panel_action_request_t current_action;
static bool action_on_page;
static bool action_confirmation_pending;
static lv_obj_t *action_overlay;
static char action_label[PANEL_TEXT_BYTES + 1];
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
static lv_obj_t *diagnostic_coordinates;
static lv_obj_t *diagnostic_event;
static unsigned diagnostic_clicks;
static board_touch_point_t diagnostic_point;
#endif
static int64_t now_ms(void) { return esp_timer_get_time() / 1000; }

static void save_mode(void) {
    if (network_started) {
        if (panel_connectivity_set_autorotate(autorotate) != ESP_OK) {
            ESP_LOGW(TAG, "Nao foi possivel solicitar a gravacao do modo");
            mode_pending_until = 0;
        } else mode_pending_until = now_ms() + 15000;
        return;
    }
    nvs_handle_t nvs;
    if (nvs_open("panel", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "autorotate", autorotate ? 1 : 0);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void load_mode(void) {
    nvs_handle_t nvs;
    if (nvs_open("panel", NVS_READONLY, &nvs) == ESP_OK) {
        uint8_t value = 0;
        if (nvs_get_u8(nvs, "autorotate", &value) == ESP_OK) autorotate = value != 0;
        nvs_close(nvs);
    }
}

static void flush_cb(lv_display_t *disp, const lv_area_t *area, uint8_t *px_map) {
    const lv_draw_buf_t *draw_buffer = lv_display_get_buf_active(disp);
    const size_t width = area->x2 - area->x1 + 1;
    const size_t height = area->y2 - area->y1 + 1;
    ESP_ERROR_CHECK(draw_buffer && lv_display_get_color_format(disp) == LV_COLOR_FORMAT_RGB565
                    ? ESP_OK : ESP_ERR_INVALID_STATE);
    const size_t stride = draw_buffer->header.stride;
    ESP_ERROR_CHECK(width * 2 <= stride &&
                    (height - 1) * stride + width * 2 <= draw_buffer->data_size
                    ? ESP_OK : ESP_ERR_INVALID_SIZE);
    /* Copies into persistent DMA storage and waits for the actual SPI completion.
     * On any error, abort before granting LVGL permission to reuse the buffer.
     */
    ESP_ERROR_CHECK(board_display_write_rgb565(area->x1, area->y1,
                                             area->x2 + 1, area->y2 + 1,
                                             px_map, stride));
    lv_display_flush_ready(disp);
}

static void touch_cb(lv_indev_t *dev, lv_indev_data_t *data) {
    board_touch_point_t point;
    board_touch_state_t state = board_touch_read(&point);
    if (state == BOARD_TOUCH_INVALID) {
        settings_requested = false;
        panel_view_cancel_volume_drag();
        /* Cancela o contato inteiro; ruido nao deve virar clique ou novo toque. */
        if (!touch_cancelled) lv_indev_wait_release(dev);
        touch_cancelled = true;
    }
    bool pressed = state == BOARD_TOUCH_PRESSED && !touch_cancelled;
    if (pressed) {
        last_x = point.x;
        last_y = point.y;
        if (!touch_prev) {
            touch_start_x = last_x;
            touch_start_y = last_y;
            touch_swiping = false;
        }
        int dx = (int)last_x - touch_start_x;
        int dy = (int)last_y - touch_start_y;
        const bool dragging_volume = panel_view_volume_dragging();
        if (!touch_swiping && ((dragging_volume && abs(dy) > 24) ||
            (!dragging_volume && abs(dx) > 55 && abs(dx) > abs(dy) * 2))) {
            touch_swiping = true;
            settings_requested = false;
            panel_view_cancel_volume_drag();
            /* Impede que o mesmo contato ative um botao e troque a pagina. */
            lv_indev_wait_release(dev);
        }
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = last_x;
        data->point.y = last_y;
        last_interaction_ms = now_ms();
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
        data->point.x = last_x;
        data->point.y = last_y;
        if (touch_prev && !touch_cancelled && !panel_view_volume_dragging()) {
            const int dx = (int)last_x - touch_start_x;
            const int dy = (int)last_y - touch_start_y;
            if (abs(dx) > 55 && abs(dx) > abs(dy) * 2) pending_swipe = dx < 0 ? 1 : -1;
        }
    }
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
    if (pressed) diagnostic_point = point;
    if (diagnostic_coordinates) {
        lv_label_set_text_fmt(diagnostic_coordinates, "X=%d Y=%d  %s\nraw X=%u Y=%u",
            last_x, last_y,
            touch_cancelled ? "INVALIDO" : (pressed ? "PRESSIONADO" : "SOLTO"),
            (unsigned)diagnostic_point.raw_x, (unsigned)diagnostic_point.raw_y);
    }
#endif
    /* A leitura fisica solta encerra o bloqueio, depois de suprimir seus eventos. */
    if (state == BOARD_TOUCH_RELEASED) touch_cancelled = false;
    touch_prev = pressed;
}

static bool uses_local_navigation(const panel_snapshot_t *snapshot) {
    return snapshot == local_snapshot || snapshot->layout_mode != PANEL_LAYOUT_REPLACE;
}

static int built_in_count(const panel_snapshot_t *snapshot) {
    return local_snapshot && snapshot->layout_mode != PANEL_LAYOUT_REPLACE ? local_snapshot->page_count : 0;
}

static int layout_home(const panel_snapshot_t *snapshot) {
    return built_in_count(snapshot) ? local_snapshot->home : snapshot->home;
}

static int layout_page_count(const panel_snapshot_t *snapshot) {
    return built_in_count(snapshot) + (snapshot->layout_mode == PANEL_LAYOUT_FACTORY ? 0 : snapshot->page_count);
}

static bool is_factory_automation_page(const panel_snapshot_t *snapshot, int index) {
    return snapshot && index == factory_automation_page &&
        (snapshot == local_snapshot || index < built_in_count(snapshot));
}

static panel_snapshot_t *page_source(panel_snapshot_t *snapshot, int *index) {
    if (*index < 0 || *index >= layout_page_count(snapshot)) return NULL;
    if (automation_snapshot && automation_snapshot->widget_count && is_factory_automation_page(snapshot, *index)) {
        *index = 0;
        return automation_snapshot;
    }
    const int count = built_in_count(snapshot);
    if (*index < count) return local_snapshot;
    *index -= count;
    return snapshot;
}

static void open_action_dialog(bool confirm);
static void close_settings(void);
static void network_button_cb(lv_event_t *event);

static void hide_action_notice(void) {
    if (chrome.action_notice) lv_obj_add_flag(chrome.action_notice, LV_OBJ_FLAG_HIDDEN);
    action_notice_until = 0;
}

static void show_action_notice(const char *message, bool error) {
    if (!chrome.action_notice) return;
    lv_obj_set_style_border_color(chrome.action_notice, lv_color_hex(error ? PANEL_THEME_RED : PANEL_THEME_BORDER), 0);
    lv_obj_set_style_text_color(chrome.action_notice_label, lv_color_hex(error ? PANEL_THEME_RED : PANEL_THEME_TEXT), 0);
    lv_label_set_text(chrome.action_notice_label, message);
    lv_obj_remove_flag(chrome.action_notice, LV_OBJ_FLAG_HIDDEN);
    action_notice_error = error;
    action_notice_until = error ? now_ms() + ACTION_ERROR_NOTICE_MS : 0;
}

static void close_action_dialog(void) {
    if (action_overlay) lv_obj_delete(action_overlay);
    action_overlay = NULL;
    action_confirmation_pending = false;
}

static void send_current_action(void) {
    close_action_dialog();
    if (panel_connectivity_send_action(&current_action)) {
        action_deadline = now_ms() + 35000;
        show_action_notice("Executando ação…", false);
    } else {
        action_deadline = 0;
        show_action_notice("Ação indisponível", true);
    }
}

static void widget_clicked(const panel_widget_t *widget) {
    if (!current_snapshot || touch_swiping || touch_cancelled || setup_overlay || action_overlay) return;
    int index = page_index;
    const panel_snapshot_t *snapshot = page_source(current_snapshot, &index);
    if (!snapshot) return;
    last_interaction_ms = now_ms();
    if (widget->target) {
        const int target = panel_snapshot_find_page(snapshot, panel_snapshot_text(snapshot, widget->target));
        if (target >= 0) pending_page = target + (snapshot == local_snapshot ? 0 : built_in_count(current_snapshot));
        return;
    }
    if (!widget->action || action_deadline) return;
    if (snapshot == local_snapshot || network_status.state != PANEL_NETWORK_CONNECTED) {
        show_action_notice("Servidor desconectado", true);
        return;
    }
    current_action = (panel_action_request_t){
        .reference = snapshot->reference,
        .generation = snapshot->generation,
    };
    panel_client_random_hex(current_action.request_id, 16);
    snprintf(current_action.action_id, sizeof(current_action.action_id), "%s", panel_snapshot_text(snapshot, widget->action));
    snprintf(action_label, sizeof(action_label), "%s", panel_snapshot_text(snapshot, widget->text));
    action_on_page = true;
    if (widget->action_switch) {
        hide_action_notice();
        action_deadline = last_interaction_ms + 15000;
        open_action_dialog(false);
    } else {
        send_current_action();
    }
}

static void show_mode(void) {
    if (current_snapshot && !uses_local_navigation(current_snapshot)) {
        const panel_nav_mode_t mode = current_snapshot->navigation;
        lv_label_set_text(chrome.mode_button_label, mode == PANEL_NAV_AUTOMATIC ? "AUTO" :
            mode == PANEL_NAV_HYBRID ? "HÍBR." : "MANUAL");
        lv_obj_add_state(chrome.mode_button, LV_STATE_DISABLED);
    } else {
        lv_obj_remove_state(chrome.mode_button, LV_STATE_DISABLED);
        lv_label_set_text(chrome.mode_button_label, autorotate ? "AUTO" : "MANUAL");
    }
}

static void update_page_state(panel_snapshot_t *snapshot, uint8_t index) {
    if (action_overlay) action_deadline = 0;
    close_action_dialog();
    action_on_page = false;
    current_snapshot = snapshot;
    page_index = index;
    int local_index = index;
    const panel_snapshot_t *source = page_source(snapshot, &local_index);
    lv_label_set_text(chrome.title_label, panel_snapshot_text(source, source->pages[local_index].title));
    show_mode();
    panel_view_refresh(now_ms(), network_status.clock_ready, network_status.state == PANEL_NETWORK_CONNECTED);
    last_auto_ms = now_ms();
}

static bool show_page(panel_snapshot_t *snapshot, uint8_t index) {
    int local_index = index;
    const panel_snapshot_t *source = snapshot ? page_source(snapshot, &local_index) : NULL;
    if (!source || !panel_view_show(lv_screen_active(), source, local_index, source == local_snapshot, widget_clicked))
        return false;
    update_page_state(snapshot, index);
    return true;
}

static bool show_cached_snapshot(panel_snapshot_t *snapshot) {
    return show_page(snapshot, layout_home(snapshot));
}

static void set_page(int delta) {
    if (!current_snapshot) return;
    int count = layout_page_count(current_snapshot);
    if (count <= 1) return;
    int index = (page_index + count + delta) % count;
    if (index != page_index) show_page(current_snapshot, index);
    last_auto_ms = now_ms();
}

static void prev_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    last_interaction_ms = now_ms(); set_page(-1);
}
static void next_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    last_interaction_ms = now_ms(); set_page(1);
}
static void mode_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled || !current_snapshot || !uses_local_navigation(current_snapshot)) return;
    autorotate = !autorotate;
    save_mode();
    show_mode();
    last_interaction_ms = now_ms();
}

static void home_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled || !current_snapshot) return;
    pending_page = layout_home(current_snapshot);
}

static lv_obj_t *button_at(lv_obj_t *parent, const char *text, int x, int y, int w,
                           uint32_t accent, bool filled, lv_event_cb_t callback, lv_obj_t **label_out) {
    lv_obj_t *btn = lv_button_create(parent);
    if (!btn) return NULL;
    lv_obj_remove_style_all(btn);
    lv_obj_remove_flag(btn, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, 38);
    lv_color_t tint = lv_color_hex(accent);
    panel_theme_card(btn, filled ? tint : lv_color_hex(PANEL_THEME_SURFACE), lv_color_hex(PANEL_THEME_BORDER));
    lv_color_t pressed = filled ? lv_color_mix(lv_color_hex(PANEL_THEME_BACKGROUND), tint, 38) :
        lv_color_hex(PANEL_THEME_PRESSED);
    lv_obj_set_style_bg_color(btn, pressed, LV_STATE_PRESSED);
    lv_obj_set_style_text_color(btn, lv_color_hex(filled ? PANEL_THEME_INK : panel_theme_foreground(accent)), 0);
    lv_obj_set_style_text_color(btn, lv_color_hex(PANEL_THEME_DISABLED), LV_STATE_DISABLED);
    if (callback) lv_obj_add_event_cb(btn, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    if (!label) {
        lv_obj_delete(btn);
        return NULL;
    }
    lv_label_set_text(label, text);
    lv_obj_center(label);
    if (label_out) *label_out = label;
    return btn;
}

static void close_settings(void) {
    if (!settings_overlay) return;
    lv_obj_delete(settings_overlay);
    settings_overlay = NULL;
    last_interaction_ms = last_auto_ms = now_ms();
}

static void close_settings_cb(lv_event_t *event) {
    if (!touch_cancelled && !touch_swiping) close_settings();
}

static void choose_theme_cb(lv_event_t *event) {
    if (touch_cancelled || touch_swiping || managed_theme.theme_id[0]) return;
    requested_local_theme = lv_event_get_user_data(event);
    close_settings();
}

static void request_settings_cb(lv_event_t *event) {
    if (!touch_cancelled && !touch_swiping) settings_requested = true;
}

static void open_settings(void) {
    if (settings_overlay || setup_overlay || action_overlay || action_deadline) return;
    lv_mem_monitor_t memory = {0};
    lv_mem_monitor(&memory);
    if (memory.total_size && memory.free_size < 6144) {
        show_action_notice("Configurações indisponíveis", true);
        return;
    }
    settings_overlay = lv_obj_create(lv_screen_active());
    if (!settings_overlay) return;
    lv_obj_remove_style_all(settings_overlay);
    lv_obj_remove_flag(settings_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(settings_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(settings_overlay, LCD_W, LCD_H);
    lv_obj_set_style_bg_color(settings_overlay, lv_color_hex(PANEL_THEME_BACKGROUND), 0);
    lv_obj_set_style_bg_opa(settings_overlay, LV_OPA_70, 0);

    lv_obj_t *card = lv_obj_create(settings_overlay);
    if (!card) { close_settings(); return; }
    lv_obj_remove_style_all(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    const size_t theme_count = panel_theme_count();
    const int height = 152 + 44 * ((theme_count + 1) / 2);
    lv_obj_set_size(card, 280, height);
    lv_obj_center(card);
    panel_theme_card(card, lv_color_hex(PANEL_THEME_SURFACE), lv_color_hex(PANEL_THEME_BORDER));
    lv_obj_t *heading = lv_label_create(card);
    lv_obj_t *appearance = lv_label_create(card);
    lv_obj_t *detail = lv_label_create(card);
    if (!heading || !appearance || !detail ||
        !button_at(card, LV_SYMBOL_CLOSE, 230, 7, 40, PANEL_THEME_MUTED, false, close_settings_cb, NULL) ||
        !button_at(card, LV_SYMBOL_WIFI " Configurar Wi-Fi", 10, 54, 258, PANEL_THEME_CYAN, false, network_button_cb, NULL)) {
        close_settings();
        return;
    }
    lv_obj_set_pos(heading, 12, 16);
    lv_label_set_text(heading, "Configurações");
    lv_obj_set_pos(appearance, 12, 104);
    lv_label_set_text(appearance, "Aparência");
    lv_obj_set_style_text_font(detail, panel_theme_font(1), 0);
    lv_obj_set_style_text_color(detail, lv_color_hex(PANEL_THEME_MUTED), 0);
    lv_obj_set_pos(detail, 12, 127);
    lv_label_set_text_fmt(detail, "%s · %s", panel_theme_current_name(),
                          managed_theme.theme_id[0] ? "Definido pelo servidor" : "Escolha do ESP");
    for (size_t i = 0; i < theme_count; ++i) {
        const char *id = panel_theme_id(i);
        bool selected = !strcmp(id, panel_theme_current_id());
        lv_obj_t *button = button_at(card, panel_theme_name(i), 10 + 134 * (i % 2), 151 + 44 * (i / 2), 124,
                                     PANEL_THEME_MINT, selected, NULL, NULL);
        if (!button) { close_settings(); return; }
        if (managed_theme.theme_id[0]) lv_obj_add_state(button, LV_STATE_DISABLED);
        else lv_obj_add_event_cb(button, choose_theme_cb, LV_EVENT_CLICKED, (void *)id);
    }
    pending_swipe = 0;
}

static void settings_button_cb(lv_event_t *event) {
    if (!touch_swiping && !touch_cancelled) open_settings();
}

static void cancel_action_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    close_action_dialog();
    action_deadline = 0;
    last_interaction_ms = now_ms();
    hide_action_notice();
}

static void dismiss_action_notice_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    last_interaction_ms = now_ms();
    hide_action_notice();
}

static void submit_action_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled || now_ms() >= action_deadline) return;
    last_interaction_ms = now_ms();
    if (!action_confirmation_pending)
        current_action.target = (panel_action_target_t)(uintptr_t)lv_event_get_user_data(event);
    send_current_action();
}

static void open_action_dialog(bool confirm) {
    close_action_dialog();
    action_confirmation_pending = confirm;
    action_overlay = lv_obj_create(lv_screen_active());
    lv_obj_remove_style_all(action_overlay);
    lv_obj_set_size(action_overlay, LCD_W, LCD_H);
    lv_obj_set_style_bg_color(action_overlay, lv_color_hex(PANEL_THEME_INK), 0);
    lv_obj_set_style_bg_opa(action_overlay, LV_OPA_80, 0);
    lv_obj_remove_flag(action_overlay, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_add_flag(action_overlay, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_t *card = lv_obj_create(action_overlay);
    lv_obj_remove_style_all(card);
    lv_obj_remove_flag(card, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_size(card, 288, 142);
    lv_obj_center(card);
    panel_theme_card(card, lv_color_hex(PANEL_THEME_CHROME), lv_color_hex(PANEL_THEME_BORDER));
    lv_obj_set_style_text_font(card, &panel_font_14, 0);
    lv_obj_set_style_text_color(card, lv_color_hex(PANEL_THEME_TEXT), 0);

    const char *title = !confirm ? "Escolha a operação" :
        current_action.target == PANEL_ACTION_ON ? "Confirmar ligação" :
        current_action.target == PANEL_ACTION_OFF ? "Confirmar desligamento" : "Confirmar ação";
    lv_obj_t *heading = lv_label_create(card);
    lv_obj_set_pos(heading, 12, 14);
    lv_obj_set_style_text_color(heading, lv_color_hex(panel_theme_foreground(PANEL_THEME_CYAN)), 0);
    lv_label_set_text(heading, title);
    lv_obj_t *caption = lv_label_create(card);
    lv_obj_set_pos(caption, 12, 45);
    lv_obj_set_width(caption, 264);
    lv_label_set_long_mode(caption, LV_LABEL_LONG_DOT);
    lv_label_set_text(caption, action_label);
    if (confirm) {
        button_at(card, "Cancelar", 12, 90, 126, PANEL_THEME_MUTED, false, cancel_action_cb, NULL);
        button_at(card, "Confirmar", 150, 90, 126, PANEL_THEME_MINT, true, submit_action_cb, NULL);
    } else {
        button_at(card, "Cancelar", 12, 90, 84, PANEL_THEME_MUTED, false, cancel_action_cb, NULL);
        lv_obj_t *off = button_at(card, "Desligar", 102, 90, 84, PANEL_THEME_CORAL, false, NULL, NULL);
        lv_obj_t *on = button_at(card, "Ligar", 192, 90, 84, PANEL_THEME_MINT, true, NULL, NULL);
        lv_obj_add_event_cb(off, submit_action_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)PANEL_ACTION_OFF);
        lv_obj_add_event_cb(on, submit_action_cb, LV_EVENT_CLICKED, (void *)(uintptr_t)PANEL_ACTION_ON);
    }
    pending_swipe = 0;
}

static void network_button_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    close_settings();
    if (!network_started) {
        lv_label_set_text_fmt(chrome.network_label, "Wi-Fi indisponível: %s", esp_err_to_name(network_start_error));
        return;
    }
    esp_err_t err = panel_connectivity_open_setup();
    if (err == ESP_OK) lv_label_set_text(chrome.network_label, "Abrindo configuração Wi-Fi...");
    else {
        ESP_LOGW(TAG, "Solicitacao de setup falhou: %s", esp_err_to_name(err));
        lv_label_set_text_fmt(chrome.network_label, "Falha ao abrir Wi-Fi: %s", esp_err_to_name(err));
    }
}

static void cancel_setup_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    panel_connectivity_cancel_setup();
}

static void apply_brightness(uint8_t brightness) {
    if (brightness == applied_brightness) return;
    esp_err_t err = ESP_OK;
    if (!backlight_pwm) {
        ledc_timer_config_t timer = {
            .speed_mode = LEDC_LOW_SPEED_MODE, .duty_resolution = LEDC_TIMER_10_BIT,
            .timer_num = LEDC_TIMER_0, .freq_hz = 5000, .clk_cfg = LEDC_AUTO_CLK,
        };
        err = ledc_timer_config(&timer);
        if (err == ESP_OK) {
            ledc_channel_config_t channel = {
                .gpio_num = PIN_LCD_BL, .speed_mode = LEDC_LOW_SPEED_MODE,
                .channel = LEDC_CHANNEL_0, .timer_sel = LEDC_TIMER_0,
                .duty = 1023, .hpoint = 0,
            };
            err = ledc_channel_config(&channel);
            backlight_pwm = err == ESP_OK;
        }
    }
    if (err == ESP_OK) err = ledc_set_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0, brightness * 1023 / 100);
    if (err == ESP_OK) err = ledc_update_duty(LEDC_LOW_SPEED_MODE, LEDC_CHANNEL_0);
    if (err == ESP_OK) applied_brightness = brightness;
}

static void update_network_ui(void) {
    if (!network_started || now_ms() - last_network_update_ms < 200) return;
    last_network_update_ms = now_ms();
    panel_connectivity_get_status(&network_status);
    if (strstr(network_status.detail, "Falha ao salvar modo")) mode_pending_until = 0;
    if (panel_settings_validate_preferences(&network_status.preferences)) {
        auto_interval_ms = network_status.preferences.interval_ms;
        idle_resume_ms = network_status.preferences.idle_ms;
        apply_brightness(network_status.preferences.brightness);
        if (network_status.preferences.autorotate == autorotate) mode_pending_until = 0;
        if (!mode_pending_until || now_ms() >= mode_pending_until) {
            if (autorotate != network_status.preferences.autorotate) {
                autorotate = network_status.preferences.autorotate;
                show_mode();
            }
            mode_pending_until = 0;
        }
    }
    const char *text;
    switch (network_status.state) {
        case PANEL_NETWORK_UNCONFIGURED: text = "Configurar Wi-Fi"; break;
        case PANEL_NETWORK_SETUP: text = "Configurando Wi-Fi"; break;
        case PANEL_NETWORK_WIFI_CONNECTING: text = "Conectando Wi-Fi"; break;
        case PANEL_NETWORK_CLOCK_WAIT: text = "Sincronizando hora"; break;
        case PANEL_NETWORK_SERVER_CONNECTING: text = "Conectando…"; break;
        case PANEL_NETWORK_CONNECTED: text = "Conectado"; break;
        case PANEL_NETWORK_REVOKED: text = "Acesso revogado"; break;
        case PANEL_NETWORK_PAIRING_EXPIRED: text = "Pareamento expirou"; break;
        case PANEL_NETWORK_PAIRING_REJECTED: text = "Pareamento rejeitado"; break;
        case PANEL_NETWORK_EXCHANGE_LOST: text = "Novo pareamento"; break;
        case PANEL_NETWORK_STORAGE_ERROR: text = "Falha ao salvar"; break;
        case PANEL_NETWORK_PROTOCOL_ERROR: text = "Contrato incompatível"; break;
        case PANEL_NETWORK_PAIRING: text = "Aguardando aprovação"; break;
        default: text = "Desconectado"; break;
    }
    char message[96];
    if (network_status.state == PANEL_NETWORK_PAIRING && network_status.pairing_code[0])
        snprintf(message, sizeof(message), "Código: %s", network_status.pairing_code);
    else if (network_status.detail[0] && !network_status.setup_active)
        snprintf(message, sizeof(message), "%s", network_status.detail);
    else snprintf(message, sizeof(message), "%s", text);
    if (strcmp(lv_label_get_text(chrome.network_label), message)) lv_label_set_text(chrome.network_label, message);
    bool online = network_status.state == PANEL_NETWORK_CONNECTED;
    if (online != lv_obj_has_flag(chrome.network_slash, LV_OBJ_FLAG_HIDDEN)) {
        lv_obj_set_style_text_color(chrome.network_icon, lv_color_hex(online ? PANEL_THEME_CONNECTED : PANEL_THEME_RED), 0);
        lv_obj_set_style_text_color(chrome.network_label, lv_color_hex(online ? PANEL_THEME_CONNECTED : panel_theme_offline_text()), 0);
        if (online) lv_obj_add_flag(chrome.network_slash, LV_OBJ_FLAG_HIDDEN);
        else lv_obj_remove_flag(chrome.network_slash, LV_OBJ_FLAG_HIDDEN);
    }
    if (network_status.setup_active && !setup_overlay) {
        close_settings();
        hide_action_notice();
        if (action_overlay) {
            close_action_dialog();
            action_deadline = 0;
        }
        setup_overlay = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(setup_overlay);
        lv_obj_set_size(setup_overlay, LCD_W, LCD_H);
        lv_obj_set_style_bg_color(setup_overlay, lv_color_hex(PANEL_THEME_BACKGROUND), 0);
        lv_obj_set_style_bg_opa(setup_overlay, LV_OPA_COVER, 0);
        panel_theme_scanlines(setup_overlay);
        lv_obj_remove_flag(setup_overlay, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *heading = lv_label_create(setup_overlay);
        lv_obj_set_pos(heading, 12, 10);
        lv_obj_set_style_text_color(heading, lv_color_hex(panel_theme_foreground(PANEL_THEME_CYAN)), 0);
        lv_label_set_text(heading, "CONFIGURAR NEXAPANEL");
        setup_details = lv_label_create(setup_overlay);
        lv_obj_set_pos(setup_details, 12, 38);
        lv_obj_set_width(setup_details, 296);
        setup_message = lv_label_create(setup_overlay);
        lv_obj_set_pos(setup_message, 12, 168);
        lv_obj_set_width(setup_message, 296);
        lv_label_set_long_mode(setup_message, LV_LABEL_LONG_DOT);
        lv_obj_set_style_text_color(setup_message, lv_color_hex(panel_theme_foreground(PANEL_THEME_GOLD)), 0);
        button_at(setup_overlay, "Fechar setup", 8, 192, 304, PANEL_THEME_CYAN, true, cancel_setup_cb, NULL);
        pending_swipe = 0;
    }
    if (network_status.setup_active) {
        lv_label_set_text_fmt(setup_details,
            "Wi-Fi: %s\nSenha: %s\n\nNo navegador:\nhttp://192.168.4.1\n\nEncerra em %lu:%02lu",
            network_status.setup_ssid, network_status.setup_password,
            (unsigned long)network_status.setup_seconds_left / 60,
            (unsigned long)network_status.setup_seconds_left % 60);
        lv_label_set_text(setup_message, network_status.detail);
        last_interaction_ms = now_ms();
    } else if (setup_overlay) {
        lv_obj_delete(setup_overlay);
        setup_overlay = setup_details = setup_message = NULL;
        last_interaction_ms = now_ms();
        set_page(0);
    }
}

static void update_automations(uint32_t generation) {
    panel_snapshot_t *previous = automation_snapshot;
    panel_snapshot_t *candidate = panel_connectivity_take_automations();
    if (candidate && candidate->generation != generation) {
        panel_snapshot_free(candidate);
        candidate = NULL;
    }
    if (!candidate && (!previous || previous->generation == generation)) return;
    automation_snapshot = candidate;
    if (is_factory_automation_page(current_snapshot, page_index) && !show_page(current_snapshot, page_index)) {
        if (previous && previous->generation == generation) {
            automation_snapshot = previous;
            panel_snapshot_free(candidate);
            return;
        }
        panel_view_clear();
        show_page(current_snapshot, layout_home(current_snapshot));
    }
    if (candidate) panel_connectivity_apply_automations(candidate);
    panel_snapshot_free(previous);
}

static void update_snapshot(void) {
    if (!network_started || setup_overlay || settings_overlay || touch_prev) return;
    uint32_t generation;
    panel_snapshot_t *candidate = panel_connectivity_take_snapshot(&generation);
    if (current_snapshot && current_snapshot != local_snapshot && current_snapshot->generation != generation) {
        panel_snapshot_t *previous = current_snapshot;
        panel_view_clear();
        current_snapshot = NULL;
        panel_snapshot_free(previous);
        pending_page = -1;
        action_deadline = 0;
        hide_action_notice();
        if (local_snapshot) show_page(local_snapshot, local_snapshot->home);
    }
    update_automations(generation);
    if (!candidate) return;
    panel_snapshot_t *previous = current_snapshot;
    int index = layout_home(candidate);
    if (previous && candidate->layout_mode != PANEL_LAYOUT_FACTORY) {
        int previous_index = page_index;
        const panel_snapshot_t *previous_source = page_source(previous, &previous_index);
        if (previous_source && (previous_source == local_snapshot || previous_source == automation_snapshot) &&
            built_in_count(candidate)) {
            index = page_index;
        } else if (previous_source && previous_source != local_snapshot &&
                   !strcmp(previous_source->reference.profile_id, candidate->reference.profile_id)) {
            const char *id = panel_snapshot_text(previous_source, previous_source->pages[previous_index].id);
            const int retained = panel_snapshot_find_page(candidate, id);
            if (retained >= 0) index = retained + built_in_count(candidate);
        }
    }
    int local_index = index;
    const panel_snapshot_t *source = page_source(candidate, &local_index);
    if (!source || !panel_view_prepare(lv_screen_active(), source, local_index, source == local_snapshot, widget_clicked) ||
        panel_connectivity_snapshot_commit(candidate) != ESP_OK) {
        panel_view_discard();
        panel_connectivity_snapshot_result(candidate, "unavailable");
        panel_snapshot_free(candidate);
        return;
    }
    panel_view_activate();
    update_page_state(candidate, index);
    pending_page = -1;
    action_deadline = 0;
    hide_action_notice();
    last_interaction_ms = now_ms();
    if (previous != local_snapshot) panel_snapshot_free(previous);
    lv_refr_now(display);
    panel_connectivity_snapshot_result(candidate, NULL);
    ESP_LOGI(TAG, "Revisão %lu aplicada: %u páginas, %u widgets, heap mínimo %lu, maior bloco %u",
        (unsigned long)candidate->reference.revision, (unsigned)layout_page_count(candidate),
        (unsigned)candidate->widget_count, (unsigned long)esp_get_minimum_free_heap_size(),
        (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
}

static const char *action_error(const panel_action_result_t *result) {
    if (!strcmp(result->code, "stale_revision")) return "Configuração da ação alterada";
    if (!strcmp(result->status, "confirmed_by_destination") || !strcmp(result->status, "accepted")) return NULL;
    if (!strcmp(result->status, "partial")) return "Ação parcialmente executada";
    if (!strcmp(result->status, "expired")) return "Confirmação expirada";
    if (!strcmp(result->status, "uncertain")) return "Ação não confirmada";
    if (!strcmp(result->status, "failed")) return "Falha ao executar a ação";
    return "Ação indisponível";
}

static void update_action(int64_t now, bool online) {
    panel_action_result_t result;
    bool available = panel_connectivity_take_action_result(&result);
    if (!action_deadline) return;
    const char *error = NULL;
    if (!online) {
        error = "Conexão perdida com o servidor";
    } else if (now >= action_deadline) {
        error = action_overlay ? "Confirmação expirada" : "Ação não confirmada";
    } else {
        if (!available || strcmp(result.request_id, current_action.request_id) ||
            strcmp(result.action_id, current_action.action_id) ||
            !panel_snapshot_same(&result.reference, &current_action.reference)) return;
        if (!strcmp(result.status, "executing")) return;
        if (!strcmp(result.status, "confirmation_required")) {
            if (action_on_page) {
                snprintf(current_action.confirmation_id, sizeof(current_action.confirmation_id), "%s", result.confirmation_id);
                action_deadline = now + 12000;
                hide_action_notice();
                open_action_dialog(true);
                return;
            }
        } else {
            error = action_error(&result);
        }
    }
    action_deadline = 0;
    close_action_dialog();
    if (error) show_action_notice(error, true);
    else hide_action_notice();
}

static void tick_pages(void) {
    if (setup_overlay || !current_snapshot) return;
    int64_t now = now_ms();
    bool online = network_status.state == PANEL_NETWORK_CONNECTED;
    if (action_notice_until && now >= action_notice_until) hide_action_notice();
    update_action(now, online);
    if (pending_page >= 0) {
        if (pending_page != page_index) show_page(current_snapshot, pending_page);
        pending_page = -1;
        last_interaction_ms = now;
    }
    if (now - last_view_refresh_ms >= 250) {
        panel_view_refresh(now, time(NULL) >= 1704067200, online);
        last_view_refresh_ms = now;
    }
    bool local = uses_local_navigation(current_snapshot);
    panel_nav_mode_t mode = local ? (autorotate ? PANEL_NAV_HYBRID : PANEL_NAV_MANUAL) : current_snapshot->navigation;
    uint32_t interval = local ? auto_interval_ms : current_snapshot->interval_ms;
    uint32_t idle = local ? idle_resume_ms : current_snapshot->idle_ms;
    if (!touch_prev && !action_overlay && !settings_overlay && mode != PANEL_NAV_MANUAL && now - last_auto_ms >= interval &&
        (mode == PANEL_NAV_AUTOMATIC || now - last_interaction_ms >= idle)) set_page(1);
}

#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
static void diagnostic_event_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    lv_event_code_t code = lv_event_get_code(event);
    const char *name = lv_event_get_user_data(event);
    if (code == LV_EVENT_CLICKED) {
        ++diagnostic_clicks;
        lv_label_set_text_fmt(diagnostic_event, "%s: clique\nTotal: %u", name, diagnostic_clicks);
    } else if (code == LV_EVENT_LONG_PRESSED) {
        lv_label_set_text_fmt(diagnostic_event, "%s: toque longo", name);
    }
}

static void init_touch_diagnostics(void) {
    static const char *names[] = {"SE", "SD", "CENTRO", "IE", "ID"};
    static const int positions[5][2] = {{0, 0}, {256, 0}, {128, 101}, {0, 202}, {256, 202}};
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    for (int i = 0; i < 5; ++i) {
        lv_obj_t *button = lv_button_create(screen);
        lv_obj_set_pos(button, positions[i][0], positions[i][1]);
        lv_obj_set_size(button, 64, 38);
        lv_obj_remove_flag(button, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_add_event_cb(button, diagnostic_event_cb, LV_EVENT_ALL, (void *)names[i]);
        lv_obj_t *label = lv_label_create(button);
        lv_label_set_text(label, names[i]);
        lv_obj_center(label);
    }
    diagnostic_coordinates = lv_label_create(screen);
    lv_obj_set_pos(diagnostic_coordinates, 68, 48);
    lv_obj_set_width(diagnostic_coordinates, 245);
    lv_label_set_text(diagnostic_coordinates, "Toque nos cinco alvos");
    diagnostic_event = lv_label_create(screen);
    lv_obj_set_pos(diagnostic_event, 76, 150);
    lv_obj_set_width(diagnostic_event, 240);
    lv_label_set_text(diagnostic_event, "Toque / segure / swipe");
}
#endif

static bool init_network_indicator(lv_obj_t *screen) {
    lv_obj_t *indicator = lv_obj_create(screen);
    if (!indicator) return false;
    lv_obj_remove_style_all(indicator);
    lv_obj_remove_flag(indicator, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(indicator, 160, PANEL_CONTENT_TOP);
    lv_obj_align(indicator, LV_ALIGN_TOP_RIGHT, -4, 0);
    lv_obj_set_flex_flow(indicator, LV_FLEX_FLOW_ROW);
    lv_obj_set_flex_align(indicator, LV_FLEX_ALIGN_END, LV_FLEX_ALIGN_CENTER, LV_FLEX_ALIGN_CENTER);
    lv_obj_set_style_pad_column(indicator, 4, 0);
#if LV_FONT_MONTSERRAT_12
    lv_obj_set_style_text_font(indicator, panel_theme_font(1), 0);
#endif

    lv_obj_t *wifi = lv_obj_create(indicator);
    if (!wifi) return false;
    lv_obj_remove_style_all(wifi);
    lv_obj_remove_flag(wifi, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_size(wifi, 15, 17);
    chrome.network_icon = lv_label_create(wifi);
    if (!chrome.network_icon) return false;
    lv_obj_center(chrome.network_icon);
    lv_label_set_text(chrome.network_icon, LV_SYMBOL_WIFI);
    lv_obj_set_style_text_color(chrome.network_icon, lv_color_hex(PANEL_THEME_RED), 0);
    static const lv_point_precise_t slash[] = {{0, 12}, {13, 0}};
    chrome.network_slash = lv_line_create(wifi);
    if (!chrome.network_slash) return false;
    lv_line_set_points(chrome.network_slash, slash, 2);
    lv_obj_center(chrome.network_slash);
    lv_obj_set_style_line_color(chrome.network_slash, lv_color_hex(PANEL_THEME_RED), 0);

    chrome.network_label = lv_label_create(indicator);
    if (!chrome.network_label) return false;
    lv_obj_set_style_max_width(chrome.network_label, 141, 0);
    lv_label_set_long_mode(chrome.network_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_obj_set_style_text_color(chrome.network_label, lv_color_hex(panel_theme_offline_text()), 0);
    lv_label_set_text(chrome.network_label, "Wi-Fi: iniciando...");
    return true;
}

static bool draw_chrome(lv_obj_t *screen, int y, int height, lv_border_side_t separator) {
    lv_obj_t *bar = lv_obj_create(screen);
    if (!bar) return false;
    lv_obj_remove_style_all(bar);
    lv_obj_remove_flag(bar, LV_OBJ_FLAG_SCROLLABLE | LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_pos(bar, 0, y);
    lv_obj_set_size(bar, LCD_W, height);
    lv_obj_set_style_bg_color(bar, lv_color_hex(PANEL_THEME_CHROME), 0);
    lv_obj_set_style_bg_opa(bar, LV_OPA_COVER, 0);
    lv_obj_set_style_border_side(bar, separator, 0);
    lv_obj_set_style_border_width(bar, 1, 0);
    lv_obj_set_style_border_color(bar, lv_color_hex(PANEL_THEME_BORDER), 0);
    panel_theme_scanlines(bar);
    return true;
}

static bool init_action_notice(lv_obj_t *screen) {
    chrome.action_notice = lv_obj_create(screen);
    if (!chrome.action_notice) return false;
    lv_obj_remove_style_all(chrome.action_notice);
    lv_obj_remove_flag(chrome.action_notice, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_pos(chrome.action_notice, 8, PANEL_CONTENT_END - 44);
    lv_obj_set_size(chrome.action_notice, LCD_W - 16, 40);
    panel_theme_card(chrome.action_notice, lv_color_hex(PANEL_THEME_CHROME), lv_color_hex(PANEL_THEME_BORDER));
    chrome.action_notice_label = lv_label_create(chrome.action_notice);
    if (!chrome.action_notice_label) return false;
    lv_obj_set_width(chrome.action_notice_label, LCD_W - 82);
    lv_obj_set_style_text_font(chrome.action_notice_label, panel_theme_font(0), 0);
    lv_label_set_long_mode(chrome.action_notice_label, LV_LABEL_LONG_DOT);
    lv_obj_align(chrome.action_notice_label, LV_ALIGN_LEFT_MID, 10, 0);
    lv_obj_add_flag(chrome.action_notice, LV_OBJ_FLAG_HIDDEN);
    return button_at(chrome.action_notice, LV_SYMBOL_CLOSE, LCD_W - 58, 1, 40,
                     PANEL_THEME_MUTED, false, dismiss_action_notice_cb, NULL) != NULL;
}

static bool create_chrome(lv_obj_t *screen) {
    lv_obj_set_style_bg_color(screen, lv_color_hex(PANEL_THEME_BACKGROUND), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(PANEL_THEME_TEXT), 0);
    lv_obj_set_style_text_font(screen, panel_theme_font(0), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    panel_theme_scanlines(screen);
    if (!draw_chrome(screen, 0, PANEL_CONTENT_TOP, LV_BORDER_SIDE_BOTTOM) ||
        !draw_chrome(screen, PANEL_CONTENT_END, LCD_H - PANEL_CONTENT_END, LV_BORDER_SIDE_TOP)) return false;
    chrome.title_label = lv_label_create(screen);
    if (!chrome.title_label) return false;
    lv_obj_set_pos(chrome.title_label, 8, 2);
    lv_obj_set_width(chrome.title_label, 146);
    lv_label_set_long_mode(chrome.title_label, LV_LABEL_LONG_DOT);
    lv_label_set_text(chrome.title_label, "NexaPanel");
    if (!button_at(screen, LV_SYMBOL_LEFT, 4, 201, 40, PANEL_THEME_MUTED, false, prev_cb, NULL)) return false;
    lv_obj_t *home = button_at(screen, LV_SYMBOL_HOME " Início", 48, 201, 64, PANEL_THEME_TEAL, false, NULL, NULL);
    if (!home) return false;
    if (panel_theme_is_terminal()) lv_obj_set_style_text_font(home, panel_theme_font(1), 0);
    lv_obj_add_event_cb(home, home_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_obj_add_event_cb(home, request_settings_cb, LV_EVENT_LONG_PRESSED, NULL);
    chrome.mode_button = button_at(screen, "MANUAL", 116, 201, 85, PANEL_THEME_VIOLET, false, mode_cb, &chrome.mode_button_label);
    return chrome.mode_button &&
        button_at(screen, LV_SYMBOL_SETTINGS " Conf", 205, 201, 67, PANEL_THEME_CYAN, false, settings_button_cb, NULL) &&
        button_at(screen, LV_SYMBOL_RIGHT, 276, 201, 40, PANEL_THEME_MUTED, false, next_cb, NULL) &&
        init_network_indicator(screen) && init_action_notice(screen);
}

static void init_ui(void) {
    panel_settings_load_themes(local_theme, &managed_theme);
    if (!panel_theme_select(local_theme)) snprintf(local_theme, sizeof(local_theme), "%s", panel_theme_id(0));
    if (managed_theme.theme_id[0] && !panel_theme_select(managed_theme.theme_id))
        managed_theme = (panel_managed_theme_t){0};
    const bool ready = create_chrome(lv_screen_active());
    assert(ready);
    local_snapshot = panel_snapshot_default();
    if (local_snapshot) {
        factory_automation_page = panel_snapshot_find_page(local_snapshot, "automation");
        show_page(local_snapshot, local_snapshot->home);
    }
}

static bool apply_appearance(const char *id, const char *save_local, const panel_managed_theme_t *save_managed) {
    const char *previous = panel_theme_current_id();
    const bool change = strcmp(previous, id) != 0;
    const panel_chrome_t old_chrome = chrome;
    lv_obj_t *old_screen = lv_screen_active();
    lv_obj_t *screen = NULL;
    int index = page_index;
    const panel_snapshot_t *source = current_snapshot ? page_source(current_snapshot, &index) : NULL;

    if (change) {
        lv_mem_monitor_t memory = {0};
        lv_mem_monitor(&memory);
        if (memory.total_size && memory.free_size < 10240) return false;
        if (!panel_theme_select(id)) return false;
        screen = lv_obj_create(NULL);
        if (!screen || !create_chrome(screen) ||
            (source && !panel_view_prepare(screen, source, index, source == local_snapshot, widget_clicked))) {
            goto rollback;
        }
    }

    esp_err_t saved = ESP_OK;
    if (save_local) saved = panel_settings_save_local_theme(save_local);
    if (save_managed) saved = panel_settings_save_managed_theme(save_managed);
    if (saved != ESP_OK) {
        ESP_LOGW(TAG, "Falha ao salvar aparência: %s", esp_err_to_name(saved));
        goto rollback;
    }
    if (!change) return true;

    close_settings();
    lv_screen_load(screen);
    panel_view_activate();
    if (source) lv_label_set_text(chrome.title_label, panel_snapshot_text(source, source->pages[index].title));
    show_mode();
    lv_label_set_text(chrome.network_label, lv_label_get_text(old_chrome.network_label));
    if (network_status.state == PANEL_NETWORK_CONNECTED) {
        lv_obj_add_flag(chrome.network_slash, LV_OBJ_FLAG_HIDDEN);
        lv_obj_set_style_text_color(chrome.network_icon, lv_color_hex(PANEL_THEME_CONNECTED), 0);
        lv_obj_set_style_text_color(chrome.network_label, lv_color_hex(PANEL_THEME_CONNECTED), 0);
    }
    if (!lv_obj_has_flag(old_chrome.action_notice, LV_OBJ_FLAG_HIDDEN)) {
        const int64_t deadline = action_notice_until;
        show_action_notice(lv_label_get_text(old_chrome.action_notice_label), action_notice_error);
        action_notice_until = deadline;
    }
    lv_obj_delete(old_screen);
    panel_view_refresh(now_ms(), network_status.clock_ready, network_status.state == PANEL_NETWORK_CONNECTED);
    ESP_LOGI(TAG, "Aparência aplicada: %s", id);
    return true;

rollback:
    panel_view_discard();
    chrome = old_chrome;
    if (screen) lv_obj_delete(screen);
    panel_theme_select(previous);
    return false;
}

static void report_appearance(uint32_t revision, bool applied) {
    if (!revision) return;
    panel_theme_report_t report = { .revision = revision, .applied = applied };
    snprintf(report.active_id, sizeof(report.active_id), "%s", panel_theme_current_id());
    panel_connectivity_report_theme(&report, appearance_generation);
}

static void update_appearance(void) {
    uint32_t generation;
    panel_theme_request_t request;
    bool received = panel_connectivity_take_theme_request(&request, &generation);
    if (generation != appearance_generation) {
        appearance_generation = generation;
        appearance_revision = requested_theme.revision = 0;
        appearance_binding_changed = managed_theme.theme_id[0] != 0;
    }
    if (received) requested_theme = request;
    if (touch_prev || setup_overlay || action_overlay || action_deadline || panel_view_volume_dragging()) return;

    if (requested_theme.revision) {
        request = requested_theme;
        requested_theme.revision = 0;
        if (!request.preference.theme_id[0]) request.preference = (panel_managed_theme_t){0};
        const bool changed = memcmp(&managed_theme, &request.preference, sizeof(managed_theme)) != 0;
        const char *id = request.preference.theme_id[0] ? request.preference.theme_id : local_theme;
        bool applied = apply_appearance(id, NULL, changed ? &request.preference : NULL);
        if (applied) {
            managed_theme = request.preference;
            appearance_binding_changed = false;
            if (changed) close_settings();
        }
        appearance_revision = request.revision;
        report_appearance(appearance_revision, applied);
    }
    if (appearance_binding_changed) {
        if (apply_appearance(local_theme, NULL, NULL)) {
            appearance_binding_changed = false;
            managed_theme = (panel_managed_theme_t){0};
            close_settings();
        }
    }
    if (requested_local_theme) {
        char id[PANEL_THEME_ID_SIZE] = {0};
        snprintf(id, sizeof(id), "%s", requested_local_theme);
        requested_local_theme = NULL;
        if (!managed_theme.theme_id[0] && strcmp(id, local_theme)) {
            if (apply_appearance(id, id, NULL)) {
                memcpy(local_theme, id, sizeof(local_theme));
                report_appearance(appearance_revision, true);
            } else show_action_notice("Falha ao aplicar o tema", true);
        }
    }
    if (settings_requested) {
        settings_requested = false;
        if (!touch_swiping && !touch_cancelled) open_settings();
    }
}

static void tick_cb(void *arg) { lv_tick_inc(2); }

#ifdef CONFIG_NEXAPANEL_DISPLAY_SELF_TEST
static void show_lvgl_color_test(void) {
    static const uint32_t colors[] = {0xFF0000, 0x00FF00, 0x0000FF, 0xFFFFFF, 0x000000};
    lv_obj_t *screen = lv_screen_active();
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_set_style_bg_color(screen, lv_color_black(), 0);
    lv_obj_set_style_bg_opa(screen, LV_OPA_COVER, 0);
    lv_obj_set_style_text_color(screen, lv_color_white(), 0);
    for (int i = 0; i < 5; ++i) {
        lv_obj_t *rectangle = lv_obj_create(screen);
        lv_obj_remove_style_all(rectangle);
        lv_obj_set_pos(rectangle, i * LCD_W / 5, 0);
        lv_obj_set_size(rectangle, LCD_W / 5, 120);
        lv_obj_set_style_bg_color(rectangle, lv_color_hex(colors[i]), 0);
        lv_obj_set_style_bg_opa(rectangle, LV_OPA_COVER, 0);
    }
    lv_obj_t *title = lv_label_create(screen);
    lv_label_set_text(title, "NexaPanel - LVGL 320x240");
    lv_obj_set_pos(title, 12, 140);
    lv_obj_t *counter = lv_label_create(screen);
    lv_obj_set_pos(counter, 12, 174);
    lv_obj_set_width(counter, 280);
    ESP_LOGI(TAG, "DISPLAY LVGL: conferir cores, texto e contador por 5 segundos");
    for (unsigned frame = 1; frame <= 20; ++frame) {
        lv_label_set_text_fmt(counter, "Atualizacao LVGL: %u / 20", frame);
        lv_timer_handler();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
    lv_obj_clean(screen);
}
#endif

void app_main(void) {
    /* Falhar sem apagar dados; recuperacao NVS exige diagnostico explicito. */
    ESP_ERROR_CHECK(nvs_flash_init());
    load_mode();
    board_display_init();
#ifdef CONFIG_NEXAPANEL_DISPLAY_SELF_TEST
    board_display_color_bars();
    vTaskDelay(pdMS_TO_TICKS(5000));
#endif
    board_touch_init();
    lv_init();
    display = lv_display_create(LCD_W, LCD_H);
    assert(display);
    lv_obj_set_style_text_font(lv_screen_active(), &panel_font_14, 0);
    /* Format must be set BEFORE deriving stride and registering the draw buffer. */
    lv_display_set_color_format(display, LV_COLOR_FORMAT_RGB565);
    const size_t stride = lv_draw_buf_width_to_stride(LCD_W, LV_COLOR_FORMAT_RGB565);
    const size_t pixel_bytes = stride * LCD_BUFFER_LINES;
    void *buffer = heap_caps_malloc(pixel_bytes, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    assert(buffer);
    lv_display_set_buffers(display, buffer, NULL, pixel_bytes, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(display, flush_cb);
    pointer = lv_indev_create();
    lv_indev_set_type(pointer, LV_INDEV_TYPE_POINTER);
    lv_indev_set_display(pointer, display);
    lv_indev_set_read_cb(pointer, touch_cb);
    esp_timer_handle_t tick_timer;
    const esp_timer_create_args_t tick_args = {.callback = tick_cb, .name = "lv_tick"};
    ESP_ERROR_CHECK(esp_timer_create(&tick_args, &tick_timer));
    ESP_ERROR_CHECK(esp_timer_start_periodic(tick_timer, 2000));
#ifdef CONFIG_NEXAPANEL_DISPLAY_SELF_TEST
    show_lvgl_color_test();
#endif
#ifndef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
    init_ui();
    network_start_error = panel_connectivity_start(show_cached_snapshot);
    network_started = network_start_error == ESP_OK;
    if (!network_started) {
        ESP_LOGW(TAG, "Rede indisponivel nesta inicializacao: %s (%d)",
                 esp_err_to_name(network_start_error), (int)network_start_error);
        lv_label_set_text_fmt(chrome.network_label, "Wi-Fi indisponivel: %s", esp_err_to_name(network_start_error));
    }
#endif
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
    lv_obj_clean(lv_screen_active());
    init_touch_diagnostics();
#endif
    last_auto_ms = last_interaction_ms = now_ms();
    ESP_LOGI(TAG, "CYD pronto! Heap livre=%lu bytes", (unsigned long)esp_get_free_heap_size());
    while (true) {
        lv_timer_handler();
#ifndef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
        update_network_ui();
        update_snapshot();
        update_appearance();
#endif
        if (pending_swipe != 0) {
            const int direction = pending_swipe;
            pending_swipe = 0;
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
            lv_label_set_text_fmt(diagnostic_event, "Swipe para %s", direction > 0 ? "esquerda" : "direita");
#else
            if (!setup_overlay && !action_overlay && !settings_overlay) set_page(direction);
#endif
        }
#ifndef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
        tick_pages();
#endif
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
