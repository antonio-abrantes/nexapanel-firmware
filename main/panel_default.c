#include "panel_snapshot.h"
#include "esp_log.h"

#define RECT(x, y, w, h) "\"rect\":{\"x\":" #x ",\"y\":" #y ",\"width\":" #w ",\"height\":" #h "},"
#define WIDGET(id, kind, x, y, w, h) "{\"id\":\"" id "\",\"kind\":\"" kind "\"," RECT(x, y, w, h)
#define PROPS(text) "\"props\":" text "}"
#define LINK(id, text, x, y, symbol, target) WIDGET(id, "button", x, y, 148, 76) \
    PROPS("{\"label\":\"" text "\",\"icon\":\"" symbol "\",\"targetPageId\":\"" target "\"}")
#define ARC(id, text, x) WIDGET(id, "progress", x, 28, 96, 76) \
    "\"style\":{\"font\":\"large\"}," \
    PROPS("{\"label\":\"" text "\",\"variant\":\"arc\",\"unit\":\"%\"}")
#define PAGE(id, title) "{\"id\":\"" id "\",\"title\":\"" title "\",\"widgets\":["

static const char layout[] =
    "{\"schemaVersion\":1,\"catalogVersion\":1,\"profileId\":\"local\",\"revision\":1,"
    "\"viewport\":{\"width\":320,\"height\":240},\"navigation\":{\"mode\":\"manual\","
    "\"pageIntervalMs\":10000,\"idleResumeMs\":30000,\"homePageId\":\"home\"},\"pages\":["
    PAGE("home", "NexaPanel")
        LINK("computer-link", "Computador", 8, 32, "computer", "computer") ","
        LINK("automation-link", "Automações", 164, 32, "settings", "automation") ","
        LINK("media-link", "Mídia", 8, 116, "play", "media") ","
        LINK("clock-link", "Relógio", 164, 116, "clock", "clock")
    "]},"
    PAGE("computer", "Computador")
        ARC("cpu", "CPU", 8) "," ARC("gpu", "GPU", 112) "," ARC("mem", "MEM", 216) ","
        WIDGET("cores", "core_strip", 8, 108, 304, 32)
            PROPS("{\"label\":\"CPU lógica\",\"offset\":0,\"count\":8}") ","
        WIDGET("temp", "metric", 8, 144, 148, 48)
            PROPS("{\"label\":\"TEMP CPU\",\"unit\":\"°C\",\"decimals\":1}") ","
        WIDGET("power", "metric", 164, 144, 148, 48)
            PROPS("{\"label\":\"POTÊNCIA CPU\",\"unit\":\"W\",\"decimals\":1}")
    "]},"
    PAGE("automation", "Automações")
        WIDGET("availability", "status", 8, 32, 304, 62)
            PROPS("{\"label\":\"Ações do servidor\"}")
    "]},"
    PAGE("media", "Mídia")
        WIDGET("player", "media", 8, 32, 304, 62)
            PROPS("{\"label\":\"Player\"}")
    "]},"
    PAGE("clock", "Relógio")
        WIDGET("localtime", "clock", 8, 32, 304, 86)
            "\"style\":{\"font\":\"large\"}," PROPS("{\"format\":\"24h\",\"showDate\":true}")
    "]}]}";

panel_snapshot_t *panel_snapshot_default(void) {
    const char *error;
    panel_snapshot_t *snapshot = panel_snapshot_parse(layout, sizeof(layout) - 1, NULL, &error);
    if (!snapshot) ESP_LOGE("nexapanel-view", "Layout inicial indisponível: %s", error);
    return snapshot;
}
