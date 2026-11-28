#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

void board_display_init(void);
esp_err_t board_display_write_rgb565(int x1, int y1, int x2, int y2,
                                    const uint8_t *pixels, size_t stride);
void board_display_color_bars(void);
