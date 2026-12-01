#include "panel_snapshot.h"
#include "esp_log.h"

#define RECT(x, y, w, h) "\"rect\":{\"x\":" #x ",\"y\":" #y ",\"width\":" #w ",\"height\":" #h "},"
#define WIDGET(id, kind, x, y, w, h) "{\"id\":\"" id "\",\"kind\":\"" kind "\"," RECT(x, y, w, h)
#define PROPS(text) "\"props\":" text "}"
#define PC_METRIC(key, origin) "\"binding\":{\"sourceId\":\"pc-monitor\",\"metric\":\"" key "\"" origin "},"
#define GPU_ADAPTER ",\"hardwareId\":\"primary\""
#define GPU_SENSOR(key) GPU_ADAPTER ",\"sensorId\":\"" key "\""
#define LINK(id, text, x, y, symbol, target) WIDGET(id, "button", x, y, 148, 76) \
    PROPS("{\"label\":\"" text "\",\"icon\":\"" symbol "\",\"targetPageId\":\"" target "\"}")
#define ARC(id, text, x, key, origin) WIDGET(id, "progress", x, 28, 96, 76) \
    "\"style\":{\"font\":\"large\"}," \
    PC_METRIC(key, origin) \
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
        ARC("cpu", "CPU", 8, "cpu.total.percent", "") ","
        ARC("gpu", "GPU", 112, "gpu.total.percent", GPU_ADAPTER) ","
        ARC("mem", "MEM", 216, "memory.used.percent", "") ","
        WIDGET("cores", "core_strip", 8, 108, 304, 32)
            PC_METRIC("cpu.logical.load", "")
            PROPS("{\"label\":\"CPU lógica\",\"offset\":0,\"count\":32}") ","
        WIDGET("cpu-temp", "metric", 8, 144, 148, 48)
            PC_METRIC("cpu.package.temperature.celsius", ",\"hardwareId\":\"package\",\"sensorId\":\"temperature\"")
            "\"style\":{\"fg\":\"#FFE36E\"},"
            PROPS("{\"label\":\"Temperatura CPU\",\"unit\":\"°C\",\"decimals\":1}") ","
        WIDGET("gpu-temp", "metric", 164, 144, 148, 48)
            PC_METRIC("gpu.temperature.celsius", GPU_SENSOR("temperature"))
            PROPS("{\"label\":\"Temperatura GPU\",\"unit\":\"°C\",\"decimals\":1}")
    "]},"
    PAGE("automation", "Automações")
        WIDGET("availability", "text", 8, 36, 304, 120)
            PROPS("{\"text\":\"No NexaPanel, abra Ações e toque em Mostrar em Automações.\",\"align\":\"center\"}")
    "]},"
    PAGE("media", "Mídia")
        WIDGET("player", "media", 8, 32, 304, 160)
            PC_METRIC("media.title", "")
            PROPS("{\"label\":\"Player\",\"controls\":[\"media.playPause\",\"media.next\",\"media.previous\",\"audio.setVolume\",\"audio.setMute\"]}")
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
