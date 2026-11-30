#include "panel_snapshot.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include "mbedtls/sha256.h"

typedef struct { uint16_t start, end, next; } token_t;
typedef struct {
    const char *text;
    size_t length, cursor;
    uint16_t count, limit;
    token_t *tokens;
    const char *error;
} json_t;

const char *const panel_widget_names[] = {"text", "metric", "progress", "button", "status", "media", "clock", "core_strip"};
static const char *const nav_names[] = {"manual", "automatic", "hybrid"};
static const char *const font_names[] = {"regular", "small", "large"};
static const char *const align_names[] = {"left", "center", "right"};
static const char *const icon_names[] = {"home", "light", "power", "play", "pause", "next", "previous", "volume",
                                        "mute", "settings", "clock", "computer", "link"};
const char *const panel_pc_command_names[] = {"media.playPause", "media.next", "media.previous", "audio.setVolume", "audio.setMute"};
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))

static char peek(const json_t *j) { return j->cursor < j->length ? j->text[j->cursor] : '\0'; }
static bool digit(char c) { return c >= '0' && c <= '9'; }
static int hex(char c) {
    if (digit(c)) return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    return -1;
}

static void spaces(json_t *j) {
    while (peek(j) == ' ' || peek(j) == '\t' || peek(j) == '\r' || peek(j) == '\n') ++j->cursor;
}

static bool take(json_t *j, char c) {
    if (peek(j) != c) return false;
    ++j->cursor;
    return true;
}

static bool word(json_t *j, const char *text) {
    size_t n = strlen(text);
    if (n > j->length - j->cursor || memcmp(j->text + j->cursor, text, n)) return false;
    j->cursor += n;
    return true;
}

static bool scan_string(json_t *j) {
    while (j->cursor < j->length) {
        unsigned char c = (unsigned char)j->text[j->cursor++];
        if (c == '"') return true;
        if (c < 32) return false;
        if (c != '\\') continue;
        char escaped = peek(j);
        if (!escaped || !strchr("\"\\/bfnrtu", escaped)) return false;
        ++j->cursor;
        if (escaped == 'u') {
            for (unsigned i = 0; i < 4; ++i) {
                if (hex(peek(j)) < 0) return false;
                ++j->cursor;
            }
        }
    }
    return false;
}

static bool scan_number(json_t *j) {
    take(j, '-');
    if (!take(j, '0')) {
        if (!digit(peek(j))) return false;
        do ++j->cursor; while (digit(peek(j)));
    }
    if (take(j, '.')) {
        if (!digit(peek(j))) return false;
        do ++j->cursor; while (digit(peek(j)));
    }
    if (take(j, 'e') || take(j, 'E')) {
        if (!take(j, '+')) take(j, '-');
        if (!digit(peek(j))) return false;
        do ++j->cursor; while (digit(peek(j)));
    }
    return true;
}

static bool scan_value(json_t *j, unsigned depth) {
    spaces(j);
    if (j->count >= j->limit) {
        j->error = "capacity_exceeded";
        return false;
    }
    token_t *token = &j->tokens[j->count++];
    token->start = j->cursor;
    char c = peek(j);
    if (c == '{' || c == '[') {
        if (depth > 8) {
            j->error = "capacity_exceeded";
            return false;
        }
        ++j->cursor;
        const char end = c == '{' ? '}' : ']';
        spaces(j);
        if (!take(j, end)) {
            do {
                spaces(j);
                if (c == '{') {
                    if (peek(j) != '"' || !scan_value(j, depth + 1)) return false;
                    spaces(j);
                    if (!take(j, ':')) return false;
                }
                if (!scan_value(j, depth + 1)) return false;
                spaces(j);
                if (take(j, end)) goto complete;
            } while (take(j, ','));
            return false;
        }
    } else if (take(j, '"')) {
        if (!scan_string(j)) return false;
    } else if (c == 't' || c == 'f' || c == 'n') {
        if (!word(j, c == 't' ? "true" : c == 'f' ? "false" : "null")) return false;
    } else if ((c != '-' && !digit(c)) || !scan_number(j)) return false;
complete:
    token->end = j->cursor;
    token->next = j->count;
    return true;
}

static char type(const json_t *j, const token_t *token) { return token ? j->text[token->start] : '\0'; }

static bool equals(const json_t *j, const token_t *token, const char *name, size_t length) {
    return type(j, token) == '"' && token->end - token->start == length + 2 &&
        !memcmp(j->text + token->start + 1, name, length);
}

static const token_t *field(const json_t *j, const token_t *object, const char *name) {
    if (type(j, object) != '{') return NULL;
    const size_t length = strlen(name);
    for (const token_t *key = object + 1; key < j->tokens + object->next; key = j->tokens + key[1].next) {
        if (equals(j, key, name, length)) return key + 1;
    }
    return NULL;
}

static bool shape(const json_t *j, const token_t *object, const char *keys) {
    if (type(j, object) != '{') return false;
    unsigned used = 0;
    for (const token_t *key = object + 1; key < j->tokens + object->next; key = j->tokens + key[1].next) {
        const char *name = keys;
        unsigned bit = 1;
        for (;;) {
            const size_t length = strcspn(name, "|");
            if (equals(j, key, name, length)) break;
            if (!name[length]) return false;
            name += length + 1;
            bit <<= 1;
        }
        if (used & bit) return false;
        used |= bit;
    }
    return true;
}

static int choice(const json_t *j, const token_t *t, const char *const *names, size_t count) {
    for (size_t i = 0; i < count; ++i) if (equals(j, t, names[i], strlen(names[i]))) return (int)i;
    return -1;
}

static bool number(const json_t *j, const token_t *t, double minimum, double maximum, double *result) {
    char buffer[64];
    if (!t || !(digit(type(j, t)) || type(j, t) == '-') || t->end - t->start >= sizeof(buffer)) return false;
    size_t length = t->end - t->start;
    memcpy(buffer, j->text + t->start, length);
    buffer[length] = 0;
    double value = strtod(buffer, NULL);
    if (!isfinite(value) || value < minimum || value > maximum) return false;
    *result = value;
    return true;
}

static bool integer(const json_t *j, const token_t *t, uint32_t min, uint32_t max, uint32_t *result) {
    double value;
    if (!number(j, t, min, max, &value) || value != (uint32_t)value) return false;
    *result = (uint32_t)value;
    return true;
}

static uint32_t unicode_hex(const char *p) {
    return (hex(p[0]) << 12) | (hex(p[1]) << 8) | (hex(p[2]) << 4) | hex(p[3]);
}

static unsigned utf8_width(uint8_t first) {
    if (first < 0x80) return 1;
    if (first >= 0xc2 && first <= 0xdf) return 2;
    if (first >= 0xe0 && first <= 0xef) return 3;
    if (first >= 0xf0 && first <= 0xf4) return 4;
    return 0;
}

static bool utf8_valid(const char *text, size_t size) {
    for (size_t i = 0; i < size;) {
        uint8_t first = text[i];
        unsigned width = utf8_width(first);
        if (!first || !width || width > size - i) return false;
        for (unsigned b = 1; b < width; ++b) if ((text[i + b] & 0xc0) != 0x80) return false;
        if (width > 2) {
            uint8_t second = text[i + 1];
            if ((first == 0xe0 && second < 0xa0) || (first == 0xed && second >= 0xa0) ||
                (first == 0xf0 && second < 0x90) || (first == 0xf4 && second >= 0x90)) return false;
        }
        i += width;
    }
    return true;
}

static bool decode(const json_t *j, const token_t *t, char *text, size_t limit, size_t *length) {
    if (type(j, t) != '"') return false;
    const char *p = j->text + t->start + 1;
    const char *end = j->text + t->end - 1;
    size_t n = 0;
    while (p < end) {
        uint8_t c = *p++;
        if (c != '\\') {
            if (n == limit) return false;
            text[n++] = c;
            continue;
        }
        c = *p++;
        if (c != 'u') {
            if (n == limit) return false;
            static const char escapes[] = "\"\\/bfnrt";
            text[n++] = "\"\\/\b\f\n\r\t"[strchr(escapes, c) - escapes];
            continue;
        }
        uint32_t code = unicode_hex(p);
        p += 4;
        if (code >= 0xd800 && code <= 0xdbff) {
            if (end - p < 6 || p[0] != '\\' || p[1] != 'u') return false;
            uint32_t low = unicode_hex(p + 2);
            if (low < 0xdc00 || low > 0xdfff) return false;
            code = 0x10000 + ((code - 0xd800) << 10) + low - 0xdc00;
            p += 6;
        } else if (code >= 0xdc00 && code <= 0xdfff) return false;
        unsigned width = code < 0x80 ? 1 : code < 0x800 ? 2 : code < 0x10000 ? 3 : 4;
        if (width > limit - n) return false;
        static const uint8_t prefixes[] = {0, 0, 0xc0, 0xe0, 0xf0};
        text[n++] = prefixes[width] | (code >> (6 * (width - 1)));
        for (unsigned b = width - 1; b > 0; --b) text[n++] = 0x80 | ((code >> (6 * (b - 1))) & 0x3f);
    }
    if (!utf8_valid(text, n)) return false;
    text[n] = 0;
    *length = n;
    return true;
}

static bool identifier(const char *s, bool dotted) {
    if (!*s) return false;
    for (; *s; ++s) {
        char c = *s;
        if (!digit(c) && !(c >= 'A' && c <= 'Z') && !(c >= 'a' && c <= 'z') &&
            c != '-' && c != '_' && !(dotted && c == '.')) return false;
    }
    return true;
}

static bool pool_text(json_t *j, panel_snapshot_t *s, const token_t *t, size_t min, size_t max,
                      bool id, bool dotted, uint16_t *offset) {
    char text[PANEL_TEXT_BYTES + 1];
    size_t size;
    if (!decode(j, t, text, max, &size) || size < min || (id && !identifier(text, dotted))) return false;
    if (!size) { *offset = 0; return true; }
    const size_t end = s->used + size + 1;
    if (end > PANEL_SNAPSHOT_BYTES) {
        j->error = "capacity_exceeded";
        return false;
    }
    if (end > s->capacity) {
        size_t capacity = s->capacity ? s->capacity : 256;
        while (capacity < end) capacity *= 2;
        char *next = realloc(s->strings, capacity);
        if (!next) { j->error = "unavailable"; return false; }
        s->strings = next;
        s->capacity = capacity;
    }
    memcpy(s->strings + s->used, text, size + 1);
    *offset = s->used;
    s->used = end;
    return true;
}

const char *panel_snapshot_text(const panel_snapshot_t *s, uint16_t offset) {
    return offset && offset < s->used ? s->strings + offset : "";
}

static bool optional_text(json_t *j, panel_snapshot_t *s, const token_t *object, const char *name,
                          size_t max, bool id, uint16_t *offset) {
    const token_t *t = field(j, object, name);
    return !t || pool_text(j, s, t, id ? 1 : 0, max, id, false, offset);
}

static bool paint(const json_t *j, const token_t *t, uint32_t *color) {
    static const char *const roles[] = {"background", "surface", "pressed", "text", "muted", "accent",
                                        "warning", "success", "error", "disabled"};
    static const uint32_t colors[] = {0x101923, 0x1B2A39, 0x2A4359, 0xF0F6FC, 0xA8BBCD, 0x55C2E6,
                                      0xF8C46C, 0x64DF9A, 0xFF8790, 0x8A9AA9};
    *color = PANEL_DEFAULT_PAINT;
    if (!t) return true;
    int index = choice(j, t, roles, COUNT(roles));
    if (index >= 0) {
        *color = colors[index];
        return true;
    }
    const char *p = j->text + t->start + 1;
    if (type(j, t) != '"' || t->end - t->start != 9 || *p++ != '#') return false;
    uint32_t rgb = 0;
    for (unsigned i = 0; i < 6; ++i) {
        int digit_value = hex(p[i]);
        if (digit_value < 0) return false;
        rgb = (rgb << 4) | digit_value;
    }
    *color = rgb;
    return true;
}

static bool rectangle(const json_t *j, const token_t *rect, panel_widget_t *w) {
    uint32_t x, y, width, height;
    if (!shape(j, rect, "x|y|width|height") ||
        !integer(j, field(j, rect, "x"), 0, PANEL_VIEW_WIDTH - 1, &x) ||
        !integer(j, field(j, rect, "y"), PANEL_CONTENT_TOP, PANEL_CONTENT_END - 1, &y) ||
        !integer(j, field(j, rect, "width"), 1, PANEL_VIEW_WIDTH - x, &width) ||
        !integer(j, field(j, rect, "height"), 1, PANEL_CONTENT_END - y, &height)) return false;
    w->x = x; w->y = y; w->width = width; w->height = height;
    return true;
}

static bool binding(json_t *j, panel_snapshot_t *s, const token_t *object, panel_binding_t *b) {
    return !object || (shape(j, object, "sourceId|metric|hardwareId|sensorId") &&
        pool_text(j, s, field(j, object, "sourceId"), 1, 64, true, false, &b->source) &&
        pool_text(j, s, field(j, object, "metric"), 1, PANEL_TEXT_BYTES, true, true, &b->metric) &&
        optional_text(j, s, object, "hardwareId", 64, true, &b->hardware) &&
        optional_text(j, s, object, "sensorId", 64, true, &b->sensor));
}

static bool widget_props(json_t *j, panel_snapshot_t *s, const token_t *p, panel_widget_t *w) {
    const token_t *value;
    int index;
    uint32_t count, offset;
    switch (w->kind) {
        case PANEL_WIDGET_TEXT:
            if (!shape(j, p, "text|align") ||
                !pool_text(j, s, field(j, p, "text"), 0, PANEL_TEXT_BYTES, false, false, &w->text)) return false;
            value = field(j, p, "align");
            if (value && (index = choice(j, value, align_names, COUNT(align_names))) < 0) return false;
            w->align = value ? (uint8_t)index : 0;
            return true;
        case PANEL_WIDGET_BUTTON:
            if (!shape(j, p, "label|icon|targetPageId|actionSwitch") ||
                !pool_text(j, s, field(j, p, "label"), 1, PANEL_TEXT_BYTES, false, false, &w->text) ||
                !optional_text(j, s, p, "targetPageId", 64, true, &w->target) || (w->action && w->target)) return false;
            value = field(j, p, "icon");
            if (value && (index = choice(j, value, icon_names, COUNT(icon_names))) < 0) return false;
            w->icon = value ? (uint8_t)(index + 1) : 0;
            value = field(j, p, "actionSwitch");
            if (value && (!w->action || !w->binding.source || type(j, value) != 't')) return false;
            w->action_switch = value != NULL;
            return true;
        case PANEL_WIDGET_CLOCK:
            if (!shape(j, p, "format|showDate")) return false;
            value = field(j, p, "format");
            w->clock_12h = equals(j, value, "12h", 3);
            if (value && !w->clock_12h && !equals(j, value, "24h", 3)) return false;
            value = field(j, p, "showDate");
            w->clock_date = !value || type(j, value) == 't';
            return !value || type(j, value) == 't' || type(j, value) == 'f';
        case PANEL_WIDGET_CORE_STRIP:
            if (!shape(j, p, "label|offset|count") ||
                !integer(j, field(j, p, "offset"), 0, PANEL_LOGICAL_PROCESSORS - 1, &offset) ||
                !integer(j, field(j, p, "count"), 1, 32, &count) || offset + count > PANEL_LOGICAL_PROCESSORS) return false;
            w->offset = offset;
            w->count = count;
            break;
        case PANEL_WIDGET_STATUS:
            if (!shape(j, p, "label")) return false;
            break;
        case PANEL_WIDGET_MEDIA:
            if (!shape(j, p, "label|controls")) return false;
            value = field(j, p, "controls");
            if (value) {
                if (type(j, value) != '[') return false;
                unsigned seen = 0;
                for (const token_t *t = value + 1; t < j->tokens + value->next; t = j->tokens + t->next) {
                    index = choice(j, t, panel_pc_command_names, PANEL_PC_COMMAND_COUNT);
                    if (index < 0 || (seen & (1u << index))) return false;
                    seen |= 1u << index;
                }
                w->media_controls = seen;
            }
            break;
        case PANEL_WIDGET_METRIC:
        case PANEL_WIDGET_PROGRESS:
            if (!shape(j, p, w->kind == PANEL_WIDGET_PROGRESS ? "label|unit|min|max|variant|decimals" : "label|unit|decimals") ||
                !optional_text(j, s, p, "unit", 24, false, &w->unit)) return false;
            value = field(j, p, "decimals");
            if (value && !integer(j, value, 0, 3, &count)) return false;
            w->decimals = value ? count : 0;
            if (w->kind == PANEL_WIDGET_PROGRESS) {
                w->minimum = 0; w->maximum = 100;
                value = field(j, p, "min");
                if (value && !number(j, value, -1e9, 1e9, &w->minimum)) return false;
                value = field(j, p, "max");
                if (value && !number(j, value, -1e9, 1e9, &w->maximum)) return false;
                value = field(j, p, "variant");
                w->arc = equals(j, value, "arc", 3);
                if (w->minimum >= w->maximum || (value && !w->arc && !equals(j, value, "bar", 3))) return false;
            }
            break;
        default:
            return false;
    }
    return optional_text(j, s, p, "label", PANEL_TEXT_BYTES, false, &w->text);
}

int panel_snapshot_find_page(const panel_snapshot_t *s, const char *id) {
    for (uint8_t i = 0; i < s->page_count; ++i) {
        if (!strcmp(panel_snapshot_text(s, s->pages[i].id), id)) return i;
    }
    return -1;
}

bool panel_snapshot_same(const panel_snapshot_reference_t *a, const panel_snapshot_reference_t *b) {
    return a->revision == b->revision && !strcmp(a->profile_id, b->profile_id) && !strcasecmp(a->hash, b->hash);
}

static bool widget(json_t *j, panel_snapshot_t *s, const token_t *t, panel_widget_t *w) {
    const int kind = choice(j, field(j, t, "kind"), panel_widget_names, PANEL_WIDGET_COUNT);
    if (kind < 0) { j->error = "catalog_incompatible"; return false; }
    w->kind = kind;
    const bool has_binding = kind != PANEL_WIDGET_TEXT && kind != PANEL_WIDGET_CLOCK;
    const char *keys = kind == PANEL_WIDGET_BUTTON ? "id|rect|kind|props|style|binding|actionId" :
        has_binding ? "id|rect|kind|props|style|binding" : "id|rect|kind|props|style";
    const token_t *style = field(j, t, "style");
    const token_t *font = field(j, style, "font");
    const int font_index = font ? choice(j, font, font_names, COUNT(font_names)) : 0;
    if (!shape(j, t, keys) || (style && !shape(j, style, "fg|bg|font")) || font_index < 0 ||
        !pool_text(j, s, field(j, t, "id"), 1, 64, true, false, &w->id) ||
        !rectangle(j, field(j, t, "rect"), w) ||
        !paint(j, field(j, style, "fg"), &w->foreground) || !paint(j, field(j, style, "bg"), &w->background) ||
        !binding(j, s, field(j, t, "binding"), &w->binding) ||
        !optional_text(j, s, t, "actionId", 64, true, &w->action)) return false;
    w->font = font_index;
    return widget_props(j, s, field(j, t, "props"), w);
}

static bool layout(json_t *j, panel_snapshot_t *s, const token_t *pages) {
    if (type(j, pages) != '[') return false;
    for (const token_t *p = pages + 1; p < j->tokens + pages->next; p = j->tokens + p->next) {
        if (s->page_count == PANEL_SNAPSHOT_PAGES) { j->error = "capacity_exceeded"; return false; }
        panel_page_t *page = &s->pages[s->page_count];
        const token_t *widgets = field(j, p, "widgets");
        if (!shape(j, p, "id|title|widgets") || type(j, widgets) != '[' ||
            !pool_text(j, s, field(j, p, "id"), 1, 64, true, false, &page->id) ||
            !pool_text(j, s, field(j, p, "title"), 1, PANEL_TEXT_BYTES, false, false, &page->title) ||
            panel_snapshot_find_page(s, panel_snapshot_text(s, page->id)) >= 0) return false;
        ++s->page_count;
        page->first = s->widget_count;
        for (const token_t *w = widgets + 1; w < j->tokens + widgets->next; w = j->tokens + w->next) {
            if (s->widget_count == PANEL_SNAPSHOT_WIDGETS || page->count == PANEL_SNAPSHOT_PAGE_WIDGETS) {
                j->error = "capacity_exceeded";
                return false;
            }
            panel_widget_t *item = &s->widgets[s->widget_count];
            if (!widget(j, s, w, item)) return false;
            for (unsigned i = page->first; i < s->widget_count; ++i) {
                if (!strcmp(panel_snapshot_text(s, s->widgets[i].id), panel_snapshot_text(s, item->id))) return false;
            }
            ++s->widget_count;
            ++page->count;
        }
    }
    for (uint8_t i = 0; i < s->widget_count; ++i) {
        uint16_t target = s->widgets[i].target;
        if (target && panel_snapshot_find_page(s, panel_snapshot_text(s, target)) < 0) return false;
    }
    return s->page_count > 0;
}

static bool parse_snapshot(json_t *j, panel_snapshot_t *s, const panel_snapshot_reference_t *expected) {
    if (!scan_value(j, 1)) return false;
    spaces(j);
    const token_t *root = j->tokens;
    const token_t *viewport = field(j, root, "viewport");
    const token_t *appearance = field(j, root, "appearance");
    const token_t *navigation = field(j, root, "navigation");
    uint32_t ignored;
    if (j->cursor != j->length || !shape(j, root, "schemaVersion|catalogVersion|profileId|revision|viewport|appearance|navigation|pages|layoutMode"))
        return false;
    if (!integer(j, field(j, root, "schemaVersion"), 1, 1, &ignored) ||
        !integer(j, field(j, root, "catalogVersion"), 1, 1, &ignored)) {
        j->error = "catalog_incompatible";
        return false;
    }
    const token_t *layout_mode = field(j, root, "layoutMode");
    if (layout_mode) {
        static const char *const layout_names[] = {"replace", "append", "factory"};
        const int index = choice(j, layout_mode, layout_names, COUNT(layout_names));
        if (index < 0) return false;
        s->layout_mode = index;
    }
    const token_t *theme = field(j, appearance, "themeId");
    size_t id_length;
    if (!shape(j, viewport, "width|height") ||
        !integer(j, field(j, viewport, "width"), PANEL_VIEW_WIDTH, PANEL_VIEW_WIDTH, &ignored) ||
        !integer(j, field(j, viewport, "height"), PANEL_VIEW_HEIGHT, PANEL_VIEW_HEIGHT, &ignored) ||
        (appearance && (!shape(j, appearance, "themeId") || (theme && !equals(j, theme, "nexa-dark", 9)))) ||
        !decode(j, field(j, root, "profileId"), s->reference.profile_id, 64, &id_length) ||
        !identifier(s->reference.profile_id, false) ||
        !integer(j, field(j, root, "revision"), 1, INT32_MAX, &s->reference.revision)) return false;
    if (expected) {
        if (expected->revision != s->reference.revision || strcmp(expected->profile_id, s->reference.profile_id)) return false;
        memcpy(s->reference.hash, expected->hash, sizeof(s->reference.hash));
    }
    const int mode = choice(j, field(j, navigation, "mode"), nav_names, COUNT(nav_names));
    if (mode < 0 || !shape(j, navigation, "mode|pageIntervalMs|idleResumeMs|homePageId") ||
        !integer(j, field(j, navigation, "pageIntervalMs"), 3000, 3600000, &s->interval_ms) ||
        !integer(j, field(j, navigation, "idleResumeMs"), 0, 3600000, &s->idle_ms) ||
        !layout(j, s, field(j, root, "pages"))) return false;
    s->navigation = mode;
    const token_t *home = field(j, navigation, "homePageId");
    if (home) {
        char id[65];
        if (!decode(j, home, id, 64, &id_length)) return false;
        int home_index = panel_snapshot_find_page(s, id);
        if (home_index < 0) return false;
        s->home = home_index;
    }
    return true;
}

bool panel_snapshot_digest_matches(const uint8_t digest[32], const char *hash) {
    static const char hex_digits[] = "0123456789abcdef";
    if (strlen(hash) != 64) return false;
    for (size_t i = 0; i < 32; ++i) {
        if (tolower((unsigned char)hash[i * 2]) != hex_digits[digest[i] >> 4] ||
            tolower((unsigned char)hash[i * 2 + 1]) != hex_digits[digest[i] & 15]) return false;
    }
    return true;
}

bool panel_snapshot_verify_hash(const char *body, size_t size, const char *hash) {
    uint8_t digest[32];
    return mbedtls_sha256((const uint8_t *)body, size, digest, 0) == 0 && panel_snapshot_digest_matches(digest, hash);
}

panel_snapshot_t *panel_snapshot_parse(const char *body, size_t size,
                                       const panel_snapshot_reference_t *reference, const char **error) {
    if (!size || size > PANEL_SNAPSHOT_BYTES) {
        *error = "capacity_exceeded";
        return NULL;
    }
    json_t j = {.text = body, .length = size, .error = "invalid_snapshot",
                .limit = size < PANEL_SNAPSHOT_TOKENS ? size : PANEL_SNAPSHOT_TOKENS};
    j.tokens = malloc(j.limit * sizeof(*j.tokens));
    panel_snapshot_t *s = calloc(1, sizeof(*s));
    if (!s || !j.tokens) j.error = "unavailable";
    else {
        s->used = 1;
        if (parse_snapshot(&j, s, reference)) {
            free(j.tokens);
            *error = NULL;
            return s;
        }
    }
    free(j.tokens);
    panel_snapshot_free(s);
    *error = j.error;
    return NULL;
}

void panel_snapshot_free(panel_snapshot_t *s) {
    if (s) free(s->strings);
    free(s);
}
