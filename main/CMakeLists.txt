idf_component_register(
    SRCS "panel_theme.c" "panel_fonts.c" "panel_connectivity.c" "panel_provisioning.c" "panel_client.c" "panel_settings.c"
         "panel_snapshot.c" "panel_snapshot_cache.c" "panel_default.c" "panel_metrics.c" "panel_view.c" "panel_theme.c"
         "main.c" "board_display.c" "board_touch.c"
    INCLUDE_DIRS "."
    REQUIRES esp_lcd driver esp_driver_ledc esp_timer nvs_flash esp_wifi esp_event esp_netif
             esp_http_server esp_http_client tcp_transport esp-tls mbedtls json http_parser esp_app_format
             esp_partition spi_flash bootloader_support
)
