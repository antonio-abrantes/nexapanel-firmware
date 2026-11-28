#pragma once

#include <stdint.h>

typedef enum {
    BOARD_TOUCH_RELEASED,
    BOARD_TOUCH_PRESSED,
    BOARD_TOUCH_INVALID,
} board_touch_state_t;

typedef struct {
    uint16_t raw_x;
    uint16_t raw_y;
    int16_t x;
    int16_t y;
} board_touch_point_t;

void board_touch_init(void);
board_touch_state_t board_touch_read(board_touch_point_t *point);
