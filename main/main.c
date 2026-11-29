/* CYD ESP32-2432S028R (ILI9341 + XPT2046) - firmware demonstrador ESP-IDF 5.4.x */
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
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

#define AUTO_INTERVAL_MS 10000
#define IDLE_AFTER_TOUCH_MS 30000

static const char *TAG = "cyd-panel";
static lv_display_t *display;
static lv_indev_t *pointer;
static lv_obj_t *title_label;
static lv_obj_t *body_label;
static lv_obj_t *footer_label;
static lv_obj_t *mode_button_label;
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
static lv_obj_t *network_label;
static lv_obj_t *setup_overlay;
static lv_obj_t *setup_details;
static lv_obj_t *setup_message;
static panel_connectivity_status_t network_status;
static int64_t last_network_update_ms;
static int64_t mode_pending_until;
static uint8_t applied_brightness = 100;
static bool backlight_pwm;
static uint32_t auto_interval_ms = AUTO_INTERVAL_MS;
static uint32_t idle_resume_ms = IDLE_AFTER_TOUCH_MS;
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
static lv_obj_t *diagnostic_coordinates;
static lv_obj_t *diagnostic_event;
static unsigned diagnostic_clicks;
static board_touch_point_t diagnostic_point;
#endif
static const char *page_titles[] = {"COMPUTADOR", "PLAYER", "AUTOMACOES", "MONITORAMENTO", "EVENTOS"};
static const char *page_descriptions[] = {
    "CPU: --%    RAM: --%\n\nAguardando agente do PC.\nDados reais na proxima fase.",
    "Nenhum player conectado.\n\nPlay / Pause / Volume\nserao integrados depois.",
    "Luz da suite\nModo noturno\n\nBotoes e acoes serao\nconfigurados pelo navegador.",
    "Proxmox / Docker / Servicos\n\nAguardando servidor central.\nSem metricas simuladas.",
    "Webhook HTTP generico\n\nDestinos e body serao\ncadastrados no servidor."
};
#define PAGE_COUNT (sizeof(page_titles)/sizeof(page_titles[0]))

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
        if (!touch_swiping && abs(dx) > 55 && abs(dx) > abs(dy) * 2) {
            touch_swiping = true;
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
        if (touch_prev && !touch_cancelled) {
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

static void set_page(int delta) {
    page_index = (uint8_t)((page_index + PAGE_COUNT + delta) % PAGE_COUNT);
    lv_label_set_text_fmt(title_label, "%s", page_titles[page_index]);
    lv_label_set_text(body_label, page_descriptions[page_index]);
    lv_label_set_text_fmt(footer_label, "%u / %u   |   %s",
                          (unsigned)page_index + 1, (unsigned)PAGE_COUNT,
                          autorotate ? "AUTO" : "MANUAL");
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
    if (touch_swiping || touch_cancelled) return;
    autorotate = !autorotate;
    save_mode();
    lv_label_set_text(mode_button_label, autorotate ? "AUTO ON" : "AUTO OFF");
    last_interaction_ms = now_ms();
    set_page(0);
}

static lv_obj_t *button_at(lv_obj_t *parent, const char *text, int x, int y, int w,
                           lv_event_cb_t callback, lv_obj_t **label_out) {
    lv_obj_t *btn = lv_button_create(parent);
    lv_obj_set_pos(btn, x, y);
    lv_obj_set_size(btn, w, 38);
    lv_obj_add_event_cb(btn, callback, LV_EVENT_CLICKED, NULL);
    lv_obj_t *label = lv_label_create(btn);
    lv_label_set_text(label, text);
    lv_obj_center(label);
    if (label_out) *label_out = label;
    return btn;
}

static void network_button_cb(lv_event_t *event) {
    if (touch_swiping || touch_cancelled) return;
    if (!network_started) {
        lv_label_set_text_fmt(network_label, "Wi-Fi indisponivel: %s", esp_err_to_name(network_start_error));
        return;
    }
    esp_err_t err = panel_connectivity_open_setup();
    if (err == ESP_OK) lv_label_set_text(network_label, "Abrindo configuracao Wi-Fi...");
    else {
        ESP_LOGW(TAG, "Solicitacao de setup falhou: %s", esp_err_to_name(err));
        lv_label_set_text_fmt(network_label, "Falha ao abrir Wi-Fi: %s", esp_err_to_name(err));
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
                lv_label_set_text(mode_button_label, autorotate ? "AUTO ON" : "AUTO OFF");
                set_page(0);
            }
            mode_pending_until = 0;
        }
    }
    const char *text;
    switch (network_status.state) {
        case PANEL_NETWORK_UNCONFIGURED: text = "Toque WI-FI para configurar a rede"; break;
        case PANEL_NETWORK_SETUP: text = "Wi-Fi: configuracao local aberta"; break;
        case PANEL_NETWORK_WIFI_CONNECTING: text = "Wi-Fi: conectando..."; break;
        case PANEL_NETWORK_WIFI_OFFLINE: text = "Wi-Fi offline | configurar: WI-FI"; break;
        case PANEL_NETWORK_CLOCK_WAIT: text = "Sincronizando hora para HTTPS"; break;
        case PANEL_NETWORK_SERVER_CONNECTING: text = "Conectando ao servidor..."; break;
        case PANEL_NETWORK_CONNECTED: text = "Servidor conectado"; break;
        case PANEL_NETWORK_REVOKED: text = "Acesso revogado | configurar: WI-FI"; break;
        case PANEL_NETWORK_PAIRING_EXPIRED: text = "Pareamento expirou | toque WI-FI"; break;
        case PANEL_NETWORK_PAIRING_REJECTED: text = "Pareamento rejeitado | toque WI-FI"; break;
        case PANEL_NETWORK_EXCHANGE_LOST: text = "Novo pareamento | toque WI-FI"; break;
        case PANEL_NETWORK_STORAGE_ERROR: text = "Falha ao salvar | toque WI-FI"; break;
        case PANEL_NETWORK_PROTOCOL_ERROR: text = "Contrato V1 incompativel"; break;
        case PANEL_NETWORK_PAIRING: text = "Aguardando aprovacao no navegador"; break;
        default: text = "Servidor offline | configurar: WI-FI"; break;
    }
    if (network_status.state == PANEL_NETWORK_PAIRING && network_status.pairing_code[0])
        lv_label_set_text_fmt(network_label, "APROVAR NO SERVIDOR: %s", network_status.pairing_code);
    else if (network_status.detail[0] && !network_status.setup_active)
        lv_label_set_text(network_label, network_status.detail);
    else lv_label_set_text_fmt(network_label, "%s%s", network_status.development ? "DEV HTTP | " : "", text);
    if (network_status.setup_active && !setup_overlay) {
        setup_overlay = lv_obj_create(lv_screen_active());
        lv_obj_remove_style_all(setup_overlay);
        lv_obj_set_size(setup_overlay, LCD_W, LCD_H);
        lv_obj_set_style_bg_color(setup_overlay, lv_color_hex(0x101923), 0);
        lv_obj_set_style_bg_opa(setup_overlay, LV_OPA_COVER, 0);
        lv_obj_remove_flag(setup_overlay, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_t *heading = lv_label_create(setup_overlay);
        lv_obj_set_pos(heading, 12, 10);
        lv_label_set_text(heading, "CONFIGURAR NEXAPANEL");
        setup_details = lv_label_create(setup_overlay);
        lv_obj_set_pos(setup_details, 12, 38);
        lv_obj_set_width(setup_details, 296);
        setup_message = lv_label_create(setup_overlay);
        lv_obj_set_pos(setup_message, 12, 168);
        lv_obj_set_width(setup_message, 296);
        lv_label_set_long_mode(setup_message, LV_LABEL_LONG_DOT);
        button_at(setup_overlay, "Fechar setup", 8, 192, 304, cancel_setup_cb, NULL);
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

static void init_ui(void) {
    lv_obj_t *screen = lv_screen_active();
    lv_obj_set_style_bg_color(screen, lv_color_hex(0x101923), 0);
    lv_obj_set_style_text_color(screen, lv_color_hex(0xEAF1FB), 0);
    lv_obj_remove_flag(screen, LV_OBJ_FLAG_SCROLLABLE);
    title_label = lv_label_create(screen);
    lv_obj_set_style_text_font(title_label, LV_FONT_DEFAULT, 0);
    lv_obj_set_pos(title_label, 12, 9);
    body_label = lv_label_create(screen);
    lv_obj_set_pos(body_label, 14, 45);
    lv_obj_set_width(body_label, 292);
    lv_label_set_long_mode(body_label, LV_LABEL_LONG_WRAP);
    footer_label = lv_label_create(screen);
    lv_obj_set_pos(footer_label, 14, 156);
    button_at(screen, "<", 8, 192, 44, prev_cb, NULL);
    button_at(screen, "AUTO OFF", 60, 192, 100, mode_cb, &mode_button_label);
    button_at(screen, "WI-FI", 168, 192, 84, network_button_cb, NULL);
    button_at(screen, ">", 260, 192, 52, next_cb, NULL);
    lv_label_set_text(mode_button_label, autorotate ? "AUTO ON" : "AUTO OFF");
    network_label = lv_label_create(screen);
    lv_obj_set_pos(network_label, 8, 171);
    lv_obj_set_width(network_label, 304);
    lv_label_set_long_mode(network_label, LV_LABEL_LONG_SCROLL_CIRCULAR);
    lv_label_set_text(network_label, "Wi-Fi: iniciando...");
    set_page(0);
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
    init_ui();
#ifndef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
    network_start_error = panel_connectivity_start();
    network_started = network_start_error == ESP_OK;
    if (!network_started) {
        ESP_LOGW(TAG, "Rede indisponivel nesta inicializacao: %s (%d)",
                 esp_err_to_name(network_start_error), (int)network_start_error);
        lv_label_set_text_fmt(network_label, "Wi-Fi indisponivel: %s", esp_err_to_name(network_start_error));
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
#endif
        if (pending_swipe != 0) {
            const int direction = pending_swipe;
            pending_swipe = 0;
#ifdef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
            lv_label_set_text_fmt(diagnostic_event, "Swipe para %s", direction > 0 ? "esquerda" : "direita");
#else
            if (!setup_overlay) set_page(direction);
#endif
        }
#ifndef CONFIG_NEXAPANEL_TOUCH_DIAGNOSTICS
        int64_t t = now_ms();
        if (!setup_overlay && autorotate && (t - last_interaction_ms) >= idle_resume_ms &&
            (t - last_auto_ms) >= auto_interval_ms) set_page(1);
#endif
        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
