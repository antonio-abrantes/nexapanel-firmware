#include "panel_metrics.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define METRIC_SLOTS 24
#define MONITOR_SLOTS 14
#define CLOCK_SLOTS 8
#define LIVE_SLOTS (METRIC_SLOTS + MONITOR_SLOTS)
#define TOTAL_SLOTS (LIVE_SLOTS + CLOCK_SLOTS)
#define LOGICAL_MISSING UINT8_MAX

typedef struct {
    char source[65], key[97], hardware[65], sensor[65], sample[65];
    panel_value_t value;
    int64_t expires;
    uint8_t logical[PANEL_LOGICAL_PROCESSORS];
    uint16_t total, first, end;
} metric_t;

static metric_t *slots[TOTAL_SLOTS];
static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
typedef struct command_grant {
    char source[65];
    panel_command_access_t access;
    struct command_grant *next;
} command_grant_t;
static command_grant_t *command_grants;
static uint32_t command_epoch;
static unsigned command_grant_count;

void panel_metrics_set_command_access(const char *source, const char *computer, uint8_t commands) {
    command_grant_t *candidate = commands ? calloc(1, sizeof(*candidate)) : NULL;
    command_grant_t *removed = NULL;
    portENTER_CRITICAL(&lock);
    command_grant_t **entry = &command_grants;
    while (*entry && strcmp((*entry)->source, source)) entry = &(*entry)->next;
    if (commands) {
        if (!*entry && candidate && command_grant_count <= PANEL_SNAPSHOT_WIDGETS) {
            *entry = candidate;
            candidate = NULL;
            strcpy((*entry)->source, source);
            ++command_grant_count;
        }
        if (*entry && ((*entry)->access.commands != commands ||
                       strcmp((*entry)->access.computer_id, computer))) {
            strcpy((*entry)->access.computer_id, computer);
            (*entry)->access.commands = commands;
            (*entry)->access.epoch = ++command_epoch;
        }
    } else if (*entry) {
        removed = *entry;
        *entry = removed->next;
        --command_grant_count;
    }
    portEXIT_CRITICAL(&lock);
    free(candidate);
    free(removed);
}

panel_command_access_t panel_metrics_command_access(const char *source) {
    panel_command_access_t access = {0};
    portENTER_CRITICAL(&lock);
    for (const command_grant_t *item = command_grants; item; item = item->next) {
        if (strcmp(source, item->source)) continue;
        access = item->access;
        break;
    }
    portEXIT_CRITICAL(&lock);
    return access;
}

static const cJSON *field(const cJSON *obj, const char *name) {
    return cJSON_GetObjectItemCaseSensitive(obj, name);
}

static const char *str(const cJSON *obj, const char *name, size_t maximum) {
    const cJSON *value = field(obj, name);
    return cJSON_IsString(value) && strlen(value->valuestring) <= maximum ? value->valuestring : NULL;
}

static bool integer(const cJSON *obj, const char *name, unsigned low, unsigned high, unsigned *out) {
    const cJSON *value = field(obj, name);
    if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble) || value->valuedouble < low ||
        value->valuedouble > high || value->valuedouble != (unsigned)value->valuedouble) return false;
    *out = value->valuedouble;
    return true;
}

static bool logical_batch(metric_t *record, const cJSON *value) {
    const char *sample = str(value, "sampleId", 64);
    const cJSON *items = field(value, "items");
    unsigned offset, total;
    if (!sample || !*sample || !cJSON_IsArray(items) ||
        !integer(value, "offset", 0, 255, &offset) ||
        !integer(value, "total", 1, PANEL_LOGICAL_PROCESSORS, &total)) return false;
    int count = cJSON_GetArraySize(items);
    if (count < 1 || count > 32 || offset + count > total) return false;
    memset(record->logical, LOGICAL_MISSING, sizeof(record->logical));
    strcpy(record->sample, sample);
    record->total = total;
    record->first = offset;
    record->end = offset + count;
    const cJSON *item;
    cJSON_ArrayForEach(item, items) {
        const cJSON *percent = field(item, "percent");
        if (cJSON_IsNumber(percent) && isfinite(percent->valuedouble) &&
            percent->valuedouble >= 0 && percent->valuedouble <= 100) {
            record->logical[offset] = (uint8_t)(percent->valuedouble + 0.5);
        } else if (!cJSON_IsNull(percent)) return false;
        ++offset;
    }
    return true;
}

static bool parse_metric(metric_t *m, const cJSON *obj, const char *source, int64_t now) {
    m->value.received_at = now;
    const char *key = str(obj, "key", 96);
    const char *kind = str(obj, "type", 12);
    const char *unit = str(obj, "unit", 24);
    const char *quality = str(obj, "quality", 11);
    const cJSON *origin = field(obj, "origin");
    if (!key || !*key || !kind || !unit || !quality || !cJSON_IsObject(origin)) return false;
    const char *hardware = str(origin, "hardwareId", 64);
    const char *sensor = str(origin, "sensorId", 64);
    strcpy(m->source, source);
    strcpy(m->key, key);
    strcpy(m->hardware, hardware ? hardware : "");
    strcpy(m->sensor, sensor ? sensor : "");
    strcpy(m->value.unit, unit);
    unsigned ttl = 20000;
    if (field(obj, "ttlMs") && !integer(obj, "ttlMs", 1000, 3600000, &ttl)) return false;
    m->expires = now + ttl;
    const cJSON *value = field(obj, "value");
    if (!strcmp(quality, "stale")) m->value.quality = PANEL_DATA_STALE;
    else if (!strcmp(quality, "unavailable")) m->value.quality = PANEL_DATA_MISSING;
    else if (!strcmp(quality, "fresh") && !cJSON_IsNull(value)) m->value.quality = PANEL_DATA_FRESH;
    else return false;
    if (!strcmp(kind, "number")) m->value.kind = PANEL_VALUE_NUMBER;
    else if (!strcmp(kind, "boolean")) m->value.kind = PANEL_VALUE_FLAG;
    else if (!strcmp(kind, "text")) m->value.kind = PANEL_VALUE_TEXT;
    else if (!strcmp(kind, "logical_load")) m->value.kind = PANEL_VALUE_LOGICAL;
    else return false;
    if (m->value.quality != PANEL_DATA_FRESH) return true;
    switch (m->value.kind) {
        case PANEL_VALUE_NUMBER:
            if (!cJSON_IsNumber(value) || !isfinite(value->valuedouble)) return false;
            m->value.value.number = value->valuedouble;
            return true;
        case PANEL_VALUE_FLAG:
            if (!cJSON_IsBool(value)) return false;
            m->value.value.flag = cJSON_IsTrue(value);
            return true;
        case PANEL_VALUE_TEXT:
            if (!cJSON_IsString(value) || strlen(value->valuestring) > PANEL_TEXT_BYTES) return false;
            strcpy(m->value.value.text, value->valuestring);
            return true;
        case PANEL_VALUE_LOGICAL:
            return logical_batch(m, value);
        default:
            return false;
    }
}

static bool same_key(const metric_t *a, const metric_t *b) {
    return !strcmp(a->source, b->source) && !strcmp(a->key, b->key) &&
        !strcmp(a->hardware, b->hardware) && !strcmp(a->sensor, b->sensor);
}

static void slot_range(const char *source, size_t *first, size_t *end) {
    if (!strcmp(source, "clock")) {
        *first = LIVE_SLOTS;
        *end = TOTAL_SLOTS;
    } else if (!strcmp(source, "pc-monitor")) {
        *first = METRIC_SLOTS;
        *end = LIVE_SLOTS;
    } else {
        *first = 0;
        *end = METRIC_SLOTS;
    }
}

static void store(metric_t *metric, int64_t now) {
    size_t first, end;
    slot_range(metric->source, &first, &end);
    portENTER_CRITICAL(&lock);
    size_t oldest = first;
    size_t target = end;
    for (size_t i = first; i < end; ++i) {
        if (!slots[i]) {
            if (target == end) target = i;
        } else if (same_key(slots[i], metric)) {
            target = i;
            break;
        } else if (!slots[oldest] || slots[i]->expires < slots[oldest]->expires) oldest = i;
    }
    if (target == end) target = oldest;
    metric_t *previous = slots[target];
    if (previous && metric->sample[0] && previous->expires > now &&
        previous->total == metric->total && same_key(previous, metric) && !strcmp(previous->sample, metric->sample)) {
        for (unsigned i = 0; i < metric->total; ++i) {
            if (i < metric->first || i >= metric->end) metric->logical[i] = previous->logical[i];
        }
        if (previous->expires < metric->expires) metric->expires = previous->expires;
    }
    slots[target] = metric;
    portEXIT_CRITICAL(&lock);
    free(previous);
}

bool panel_metrics_receive(const cJSON *payload, int64_t now) {
    const char *source = str(payload, "sourceId", 64);
    const cJSON *values = field(payload, "values");
    if (!source || !*source || !cJSON_IsArray(values) || cJSON_GetArraySize(values) > 32) return false;
    const cJSON *item;
    cJSON_ArrayForEach(item, values) {
        metric_t *record = calloc(1, sizeof(*record));
        if (!record) return true;
        if (parse_metric(record, item, source, now)) store(record, now);
        else free(record);
    }
    return true;
}

void panel_metrics_clear(bool include_clock) {
    metric_t *previous[TOTAL_SLOTS];
    size_t count = include_clock ? TOTAL_SLOTS : LIVE_SLOTS;
    portENTER_CRITICAL(&lock);
    memcpy(previous, slots, count * sizeof(*slots));
    memset(slots, 0, count * sizeof(*slots));
    command_grant_t *grants = command_grants;
    command_grants = NULL;
    command_grant_count = 0;
    ++command_epoch;
    portEXIT_CRITICAL(&lock);
    for (size_t i = 0; i < count; ++i) free(previous[i]);
    while (grants) {
        command_grant_t *item = grants;
        grants = item->next;
        free(item);
    }
}

static void read_metric(const char *source, const char *key, const char *hardware, const char *sensor,
                        unsigned offset, unsigned count, int64_t now, panel_value_t *value) {
    *value = (panel_value_t){0};
    size_t first, end;
    slot_range(source, &first, &end);
    portENTER_CRITICAL(&lock);
    const metric_t *matches[PANEL_DATA_FRESH + 1] = {0};
    bool ambiguous[PANEL_DATA_FRESH + 1] = {0};
    for (size_t i = first; i < end; ++i) {
        const metric_t *candidate = slots[i];
        if (!candidate || strcmp(candidate->source, source) || strcmp(candidate->key, key) ||
            (*hardware && strcmp(candidate->hardware, hardware)) || (*sensor && strcmp(candidate->sensor, sensor))) continue;
        panel_quality_t quality = candidate->value.quality;
        if (quality == PANEL_DATA_FRESH && now >= candidate->expires) quality = PANEL_DATA_STALE;
        if (matches[quality]) ambiguous[quality] = true;
        matches[quality] = candidate;
    }
    for (int quality = PANEL_DATA_FRESH; quality >= PANEL_DATA_MISSING; --quality) {
        const metric_t *match = matches[quality];
        if (!match) continue;
        if (ambiguous[quality]) break;
        *value = match->value;
        value->quality = (panel_quality_t)quality;
        if (value->kind == PANEL_VALUE_LOGICAL) {
            value->logical_total = match->total;
            memset(value->value.logical, LOGICAL_MISSING, sizeof(value->value.logical));
            for (size_t index = 0; index < count && offset + index < match->total; ++index)
                value->value.logical[index] = match->logical[offset + index];
        }
        break;
    }
    portEXIT_CRITICAL(&lock);
}

void panel_metrics_lookup(const char *source, const char *key, int64_t now, panel_value_t *value) {
    read_metric(source, key, "", "", 0, 0, now, value);
}

void panel_metrics_read(const panel_snapshot_t *snapshot, const panel_widget_t *widget,
                        int64_t now, panel_value_t *value) {
    const panel_binding_t *binding = &widget->binding;
    if (!binding->source || !binding->metric) {
        *value = (panel_value_t){0};
        return;
    }
    read_metric(panel_snapshot_text(snapshot, binding->source), panel_snapshot_text(snapshot, binding->metric),
                panel_snapshot_text(snapshot, binding->hardware), panel_snapshot_text(snapshot, binding->sensor),
                widget->offset, widget->count, now, value);
}
