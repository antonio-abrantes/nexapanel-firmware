idf_component_register(SRCS "main.c" "board_display.c" "board_touch.c" INCLUDE_DIRS "." REQUIRES esp_lcd driver esp_timer nvs_flash)
