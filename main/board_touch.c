#include <stdbool.h>
#include "driver/gpio.h"
#include "esp_err.h"
#include "esp_rom_sys.h"
#include "board_config.h"
#include "board_touch.h"

_Static_assert(TOUCH_MAX_X > TOUCH_MIN_X, "Intervalo X invalido");
_Static_assert(TOUCH_MAX_Y > TOUCH_MIN_Y, "Intervalo Y invalido");

/* SPI modo 0 em pinos dedicados; GPIO36/39 permanecem somente entradas. */
static uint16_t read_raw(uint8_t command) {
    uint16_t raw = 0;
    gpio_set_level(PIN_TP_CS, 0);
    for (int bit = 7; bit >= 0; --bit) {
        gpio_set_level(PIN_TP_SCLK, 0);
        gpio_set_level(PIN_TP_MOSI, (command >> bit) & 1);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_TP_SCLK, 1);
        esp_rom_delay_us(1);
    }
    for (int bit = 15; bit >= 0; --bit) {
        gpio_set_level(PIN_TP_SCLK, 0);
        esp_rom_delay_us(1);
        gpio_set_level(PIN_TP_SCLK, 1);
        raw |= (uint16_t)gpio_get_level(PIN_TP_MISO) << bit;
        esp_rom_delay_us(1);
    }
    gpio_set_level(PIN_TP_SCLK, 0);
    gpio_set_level(PIN_TP_CS, 1);
    return (raw >> 3) & 0x0FFF;
}

void board_touch_init(void) {
    gpio_config_t out = {
        .pin_bit_mask = (1ULL << PIN_TP_CS) | (1ULL << PIN_TP_SCLK) | (1ULL << PIN_TP_MOSI),
        .mode = GPIO_MODE_OUTPUT,
    };
    ESP_ERROR_CHECK(gpio_config(&out));
    gpio_set_level(PIN_TP_CS, 1);
    gpio_set_level(PIN_TP_SCLK, 0);
    gpio_config_t in = {
        .pin_bit_mask = (1ULL << PIN_TP_MISO) | (1ULL << PIN_TP_IRQ),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&in));
}

static bool read_axis(uint8_t command, uint16_t *value) {
    /* A primeira conversao apos a troca de canal e descartada. */
    (void)read_raw(command);
    uint16_t samples[3];
    for (unsigned i = 0; i < 3; ++i) samples[i] = read_raw(command);
    for (unsigned i = 0; i < 2; ++i) {
        for (unsigned j = i + 1; j < 3; ++j) {
            if (samples[j] < samples[i]) {
                uint16_t tmp = samples[i];
                samples[i] = samples[j];
                samples[j] = tmp;
            }
        }
    }
    if (samples[0] == 0 || samples[2] == 4095 ||
        samples[2] - samples[0] > TOUCH_SAMPLE_SPREAD_MAX) return false;
    *value = samples[1];
    return true;
}

static int16_t scale_clamp(uint16_t raw, int low, int high, int size) {
    /* Preserva map(raw, min, max, 0, size), seguido de constrain(0, size-1). */
    int value = ((int)raw - low) * size / (high - low);
    if (value < 0) value = 0;
    if (value >= size) value = size - 1;
    return (int16_t)value;
}

board_touch_state_t board_touch_read(board_touch_point_t *point) {
    if (gpio_get_level(PIN_TP_IRQ) != 0) return BOARD_TOUCH_RELEASED;
    uint16_t x, y;
    bool valid = read_axis(TOUCH_COMMAND_X, &x);
    valid = read_axis(TOUCH_COMMAND_Y, &y) && valid;
    /* Reconfere IRQ apos as conversoes para nao aceitar um toque ja solto. */
    if (gpio_get_level(PIN_TP_IRQ) != 0) return BOARD_TOUCH_RELEASED;
    if (!valid) return BOARD_TOUCH_INVALID;
    point->raw_x = x;
    point->raw_y = y;
    /* Rotacao 1 da biblioteca Arduino nao inverte os eixos logicos. */
    point->x = scale_clamp(x, TOUCH_MIN_X, TOUCH_MAX_X, LCD_W);
    point->y = scale_clamp(y, TOUCH_MIN_Y, TOUCH_MAX_Y, LCD_H);
    return BOARD_TOUCH_PRESSED;
}
