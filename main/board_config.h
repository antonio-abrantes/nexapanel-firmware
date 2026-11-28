#pragma once

/* ESP32-2432S028R classica. Nao reutilizar a pinagem do Juvenal/ESP32-S3. */
#define LCD_HOST SPI2_HOST
#define PIN_LCD_SCLK 14
#define PIN_LCD_MOSI 13
#define PIN_LCD_MISO 12
#define PIN_LCD_CS 15
#define PIN_LCD_DC 2
#define PIN_LCD_RST (-1)
#define PIN_LCD_BL 21
#define LCD_W 320
#define LCD_H 240
#define LCD_SWAP_XY true
#define LCD_MIRROR_X false
#define LCD_MIRROR_Y false
#define LCD_INVERT_COLORS true
#define LCD_SPI_HZ 20000000
#define LCD_BUFFER_LINES 20

/* Touch por SPI em software, separado do barramento do display. */
#define PIN_TP_SCLK 25
#define PIN_TP_MOSI 32
#define PIN_TP_MISO 39
#define PIN_TP_CS 33
#define PIN_TP_IRQ 36

/* Recuperados da aplicacao Arduino, apos touch.setRotation(1). */
#define TOUCH_MIN_X 300
#define TOUCH_MAX_X 3700
#define TOUCH_MIN_Y 550
#define TOUCH_MAX_Y 3750
/* Comandos na ordem dos eixos LOGICOS de XPT2046_Touchscreen, rotacao 1. */
#define TOUCH_COMMAND_X 0x90
#define TOUCH_COMMAND_Y 0xD0
/* Limite inicial de ruido entre tres leituras; ainda sem validacao fisica. */
#define TOUCH_SAMPLE_SPREAD_MAX 400
