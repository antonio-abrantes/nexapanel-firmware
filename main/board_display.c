#include <stdbool.h>
#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_ili9341.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "board_config.h"
#include "board_display.h"

#define LCD_TX_BYTES (LCD_W * LCD_BUFFER_LINES * 2)
#define LCD_DMA_TIMEOUT_MS 2000

static const char *TAG = "nexapanel-lcd";
static esp_lcd_panel_io_handle_t lcd_io;
static SemaphoreHandle_t lcd_done;
static uint8_t *tx_buffer;

/* The recovered 2026-10-18 setup selected ILI9341_2_DRIVER, not ILI9341_DRIVER.
 * These are the alternative profile's register values. The profiles use
 * different power, VCOM, frame rate and gamma settings on the same controller.
 * Reference: TFT_eSPI/TFT_Drivers/ILI9341_Init.h, ILI9341_2_DRIVER branch.
 * Keep the controller asleep until the complete table has been programmed.
 */
static const ili9341_lcd_init_cmd_t cyd_init[] = {
    {0xCF, (uint8_t[]){0x00, 0xC1, 0x30}, 3, 0},
    {0xED, (uint8_t[]){0x64, 0x03, 0x12, 0x81}, 4, 0},
    {0xE8, (uint8_t[]){0x85, 0x00, 0x78}, 3, 0},
    {0xCB, (uint8_t[]){0x39, 0x2C, 0x00, 0x34, 0x02}, 5, 0},
    {0xF7, (uint8_t[]){0x20}, 1, 0},
    {0xEA, (uint8_t[]){0x00, 0x00}, 2, 0},
    {0xC0, (uint8_t[]){0x10}, 1, 0},
    {0xC1, (uint8_t[]){0x00}, 1, 0},
    {0xC5, (uint8_t[]){0x30, 0x30}, 2, 0},
    {0xC7, (uint8_t[]){0xB7}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x36, (uint8_t[]){0x08}, 1, 0},
    {0xB1, (uint8_t[]){0x00, 0x1A}, 2, 0},
    {0xB6, (uint8_t[]){0x08, 0x82, 0x27}, 3, 0},
    {0xF2, (uint8_t[]){0x00}, 1, 0},
    {0x26, (uint8_t[]){0x01}, 1, 0},
    {0xE0, (uint8_t[]){0x0F, 0x2A, 0x28, 0x08, 0x0E, 0x08, 0x54, 0xA9,
                      0x43, 0x0A, 0x0F, 0x00, 0x00, 0x00, 0x00}, 15, 0},
    {0xE1, (uint8_t[]){0x00, 0x15, 0x17, 0x07, 0x11, 0x06, 0x2B, 0x56,
                      0x3C, 0x05, 0x10, 0x0F, 0x3F, 0x3F, 0x0F}, 15, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0x3F}, 4, 0},
    {0x2A, (uint8_t[]){0x00, 0x00, 0x00, 0xEF}, 4, 0},
    {0x11, NULL, 0, 120},
};

static bool color_sent(esp_lcd_panel_io_handle_t io,
                       esp_lcd_panel_io_event_data_t *event, void *context)
{
    BaseType_t woken = pdFALSE;
    xSemaphoreGiveFromISR((SemaphoreHandle_t)context, &woken);
    return woken == pdTRUE;
}

/* Exactly one color transfer is outstanding. The same persistent DMA buffer
 * must not be touched until its completion interrupt has been received.
 */
static esp_err_t send_window(int x1, int y1, int x2, int y2)
{
    const uint8_t columns[] = {x1 >> 8, x1 & 0xFF, (x2 - 1) >> 8, (x2 - 1) & 0xFF};
    const uint8_t rows[] = {y1 >> 8, y1 & 0xFF, (y2 - 1) >> 8, (y2 - 1) & 0xFF};
    const size_t bytes = (size_t)(x2 - x1) * (y2 - y1) * 2;
    if (bytes == 0 || bytes > LCD_TX_BYTES) return ESP_ERR_INVALID_SIZE;

    /* A stale notification must never release the next transfer early. */
    if (xSemaphoreTake(lcd_done, 0) == pdTRUE) {
        ESP_LOGE(TAG, "Notificacao DMA inesperada antes da transferencia");
        return ESP_ERR_INVALID_STATE;
    }
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(lcd_io, 0x2A, columns, sizeof(columns)),
                        TAG, "Falha na janela X");
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_param(lcd_io, 0x2B, rows, sizeof(rows)),
                        TAG, "Falha na janela Y");
    /* Use tx_color directly: driver 2.1.0 draw_bitmap ignores its return value. */
    ESP_RETURN_ON_ERROR(esp_lcd_panel_io_tx_color(lcd_io, 0x2C, tx_buffer, bytes),
                        TAG, "Falha ao enfileirar pixels");
    if (xSemaphoreTake(lcd_done, pdMS_TO_TICKS(LCD_DMA_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGE(TAG, "Timeout DMA: buffer retido, area=(%d,%d)-(%d,%d)", x1, y1, x2, y2);
        /* Abort rather than returning ownership while SPI may still read it. */
        ESP_ERROR_CHECK(ESP_ERR_TIMEOUT);
    }
    return ESP_OK;
}

static esp_err_t fill_rectangle(int x1, int y1, int x2, int y2, uint16_t color)
{
    const int width = x2 - x1;
    const int max_rows = LCD_TX_BYTES / (width * 2);
    for (int y = y1; y < y2;) {
        int rows = y2 - y;
        if (rows > max_rows) rows = max_rows;
        const size_t pixels = (size_t)width * rows;
        for (size_t i = 0; i < pixels; ++i) {
            tx_buffer[2 * i] = color >> 8;
            tx_buffer[2 * i + 1] = color & 0xFF;
        }
        ESP_RETURN_ON_ERROR(send_window(x1, y, x2, y + rows), TAG, "Falha no preenchimento");
        y += rows;
    }
    return ESP_OK;
}

void board_display_init(void)
{
    gpio_config_t backlight = {
        .pin_bit_mask = 1ULL << PIN_LCD_BL,
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&backlight));
    gpio_set_level(PIN_LCD_BL, 0);
    lcd_done = xSemaphoreCreateBinary();
    ESP_ERROR_CHECK(lcd_done ? ESP_OK : ESP_ERR_NO_MEM);
    tx_buffer = heap_caps_malloc(LCD_TX_BYTES,
                                 MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    ESP_ERROR_CHECK(tx_buffer ? ESP_OK : ESP_ERR_NO_MEM);

    spi_bus_config_t bus = {
        .sclk_io_num = PIN_LCD_SCLK,
        .mosi_io_num = PIN_LCD_MOSI,
        .miso_io_num = PIN_LCD_MISO,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = LCD_TX_BYTES,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &bus, SPI_DMA_CH_AUTO));
    esp_lcd_panel_io_spi_config_t io_config = {
        .dc_gpio_num = PIN_LCD_DC,
        .cs_gpio_num = PIN_LCD_CS,
        .pclk_hz = LCD_SPI_HZ,
        .lcd_cmd_bits = 8,
        .lcd_param_bits = 8,
        .spi_mode = 0,
        .trans_queue_depth = 1,
        .on_color_trans_done = color_sent,
        .user_ctx = lcd_done,
    };
    ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                           &io_config, &lcd_io));
    const esp_lcd_panel_dev_config_t device = {
        .reset_gpio_num = PIN_LCD_RST,
        .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_BGR,
        .bits_per_pixel = 16,
    };
    esp_lcd_panel_handle_t panel;
    ESP_ERROR_CHECK(esp_lcd_new_panel_ili9341(lcd_io, &device, &panel));
    ESP_ERROR_CHECK(esp_lcd_panel_reset(panel));
    vTaskDelay(pdMS_TO_TICKS(150));
    /* Driver 2.1.0 init() sends SLPOUT before the vendor table. Replay the
     * recovered profile explicitly so its power/gamma registers are programmed
     * in sleep mode, then SLPOUT waits 120 ms, exactly in the reference order.
     * The constructor already initialized MADCTL/BGR and pixel format state.
     */
    for (size_t i = 0; i < sizeof(cyd_init) / sizeof(cyd_init[0]); ++i) {
        ESP_ERROR_CHECK(esp_lcd_panel_io_tx_param(lcd_io, cyd_init[i].cmd,
                                                cyd_init[i].data, cyd_init[i].data_bytes));
        if (cyd_init[i].delay_ms) vTaskDelay(pdMS_TO_TICKS(cyd_init[i].delay_ms));
    }
    ESP_ERROR_CHECK(esp_lcd_panel_swap_xy(panel, LCD_SWAP_XY));
    ESP_ERROR_CHECK(esp_lcd_panel_mirror(panel, LCD_MIRROR_X, LCD_MIRROR_Y));
    ESP_ERROR_CHECK(esp_lcd_panel_invert_color(panel, LCD_INVERT_COLORS));
    ESP_ERROR_CHECK(esp_lcd_panel_set_gap(panel, 0, 0));
    ESP_ERROR_CHECK(fill_rectangle(0, 0, LCD_W, LCD_H, 0x0000));
    ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(panel, true));
    gpio_set_level(PIN_LCD_BL, 1);
    ESP_LOGI(TAG, "DISPLAY REV3 perfil=ILI9341_2 fisico=240x320 logico=%dx%d SPI=%dHz RGB565/BGR MSB-first DMA=%d bytes",
             LCD_W, LCD_H, LCD_SPI_HZ, LCD_TX_BYTES);
}

esp_err_t board_display_write_rgb565(int x1, int y1, int x2, int y2,
                                    const uint8_t *pixels, size_t stride)
{
    if (!pixels || x1 < 0 || y1 < 0 || x2 > LCD_W || y2 > LCD_H ||
        x1 >= x2 || y1 >= y2 || stride < (size_t)(x2 - x1) * 2) {
        return ESP_ERR_INVALID_ARG;
    }
    const int width = x2 - x1;
    const int max_rows = LCD_TX_BYTES / (width * 2);
    for (int y = y1; y < y2;) {
        int rows = y2 - y;
        if (rows > max_rows) rows = max_rows;
        for (int row = 0; row < rows; ++row) {
            const uint8_t *source = pixels + (size_t)(y - y1 + row) * stride;
            uint8_t *destination = tx_buffer + (size_t)row * width * 2;
            for (int x = 0; x < width; ++x) {
                /* LVGL native little-endian RGB565 -> wire big-endian RGB565.
                 * Never mutate LVGL's render buffer or swap the same data twice.
                 */
                destination[2 * x] = source[2 * x + 1];
                destination[2 * x + 1] = source[2 * x];
            }
        }
        ESP_RETURN_ON_ERROR(send_window(x1, y, x2, y + rows), TAG, "Falha no flush");
        y += rows;
    }
    return ESP_OK;
}

void board_display_color_bars(void)
{
    static const uint16_t colors[] = {0xF800, 0x07E0, 0x001F, 0xFFFF, 0x0000};
    ESP_LOGI(TAG, "DIAGNOSTICO RAW: vermelho | verde | azul | branco | preto (sem LVGL)");
    for (int bar = 0; bar < 5; ++bar) {
        ESP_ERROR_CHECK(fill_rectangle(bar * LCD_W / 5, 0,
                                       (bar + 1) * LCD_W / 5, LCD_H, colors[bar]));
    }
}
