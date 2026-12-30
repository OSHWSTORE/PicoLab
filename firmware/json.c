#include "json.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_MAX_DEPTH 16

static const char *skip_space(const char *p, const char *end) {
    while (p < end && (*p == ' ' || *p == '\t' || *p == '\r' || *p == '\n')) p++;
    return p;
}

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool hex4(const char *p, const char *end, uint32_t *value) {
    if (end - p < 4) return false;
    *value = 0;
    for (int i = 0; i < 4; i++) {
        int digit = hex_digit(p[i]);
        if (digit < 0) return false;
        *value = (*value << 4) | (uint32_t)digit;
    }
    return true;
}

size_t utf8_character(const char *text, size_t length) {
    const unsigned char *s = (const unsigned char *)text;
    if (!length) return 0;
    if (s[0] < 0x80) return 1;
    size_t size = s[0] >= 0xF0 ? 4 : s[0] >= 0xE0 ? 3 : 2;
    if (s[0] < 0xC2 || s[0] > 0xF4 || size > length) return 0;
    for (size_t i = 1; i < size; i++) {
        if ((s[i] & 0xC0) != 0x80) return 0;
    }
    // Overlong forms, surrogates and values above U+10FFFF
    if ((s[0] == 0xE0 && s[1] < 0xA0) || (s[0] == 0xED && s[1] > 0x9F) ||
        (s[0] == 0xF0 && s[1] < 0x90) || (s[0] == 0xF4 && s[1] > 0x8F)) return 0;
    return size;
}

// Reads one character of a string. Returns the text after it, or NULL if it is invalid.
static const char *string_character(const char *p, const char *end, char out[4], size_t *size) {
    if (*p != '\\') {
        *size = (unsigned char)*p < 0x20 ? 0 : utf8_character(p, (size_t)(end - p));
        if (!*size) return NULL;
        memcpy(out, p, *size);
        return p + *size;
    }
    if (++p >= end) return NULL;
    static const char names[] = "\"\\/bfnrt", values[] = "\"\\/\b\f\n\r\t";
    const char *name = *p ? strchr(names, *p) : NULL;
    if (name) {
        out[0] = values[name - names];
        *size = 1;
        return p + 1;
    }
    uint32_t code, low;
    if (*p != 'u' || !hex4(p + 1, end, &code)) return NULL;
    p += 5;
    if (code >= 0xDC00 && code <= 0xDFFF) return NULL;
    if (code >= 0xD800 && code <= 0xDBFF) {
        if (end - p < 6 || p[0] != '\\' || p[1] != 'u' || !hex4(p + 2, end, &low) ||
            low < 0xDC00 || low > 0xDFFF) return NULL;
        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
        p += 6;
    }
    if (code < 0x80) {
        out[0] = (char)code;
        *size = 1;
    } else if (code < 0x800) {
        out[0] = (char)(0xC0 | (code >> 6));
        out[1] = (char)(0x80 | (code & 0x3F));
        *size = 2;
    } else if (code < 0x10000) {
        out[0] = (char)(0xE0 | (code >> 12));
        out[1] = (char)(0x80 | ((code >> 6) & 0x3F));
        out[2] = (char)(0x80 | (code & 0x3F));
        *size = 3;
    } else {
        out[0] = (char)(0xF0 | (code >> 18));
        out[1] = (char)(0x80 | ((code >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((code >> 6) & 0x3F));
        out[3] = (char)(0x80 | (code & 0x3F));
        *size = 4;
    }
    return p;
}

static const char *skip_string(const char *p, const char *end) {
    char character[4];
    size_t size;
    for (p++; p && p < end; p = string_character(p, end, character, &size)) {
        if (*p == '"') return p + 1;
    }
    return NULL;
}

static bool is_digit(const char *p, const char *end) { return p < end && *p >= '0' && *p <= '9'; }

static const char *skip_number(const char *p, const char *end) {
    if (*p == '-') p++;
    if (!is_digit(p, end)) return NULL;
    if (*p == '0') p++;
    else while (is_digit(p, end)) p++;
    if (p < end && *p == '.') {
        if (!is_digit(++p, end)) return NULL;
        while (is_digit(p, end)) p++;
    }
    if (p < end && (*p == 'e' || *p == 'E')) {
        p++;
        if (p < end && (*p == '+' || *p == '-')) p++;
        if (!is_digit(p, end)) return NULL;
        while (is_digit(p, end)) p++;
    }
    return p;
}

// Returns the text after the value, or NULL if it is invalid
static const char *skip_value(const char *p, const char *end, int depth) {
    static const char *const words[] = { "true", "false", "null" };
    if (p >= end) return NULL;
    if (*p == '"') return skip_string(p, end);
    if (*p == '-' || (*p >= '0' && *p <= '9')) return skip_number(p, end);
    if (*p != '{' && *p != '[') {
        for (int i = 0; i < 3; i++) {
            size_t length = strlen(words[i]);
            if ((size_t)(end - p) >= length && memcmp(p, words[i], length) == 0) return p + length;
        }
        return NULL;
    }

    bool object = *p == '{';
    char close = object ? '}' : ']';
    if (depth >= JSON_MAX_DEPTH) return NULL;
    p = skip_space(p + 1, end);
    if (p < end && *p == close) return p + 1;
    while (p < end) {
        if (object) {
            if (*p != '"' || !(p = skip_string(p, end))) return NULL;
            p = skip_space(p, end);
            if (p >= end || *p != ':') return NULL;
            p = skip_space(p + 1, end);
        }
        if (!(p = skip_value(p, end, depth + 1))) return NULL;
        p = skip_space(p, end);
        if (p >= end) return NULL;
        if (*p == close) return p + 1;
        if (*p != ',') return NULL;
        p = skip_space(p + 1, end);
    }
    return NULL;
}

bool json_parse(const char *text, size_t length, json_t *root) {
    const char *end = text + length;
    root->start = skip_space(text, end);
    root->end = skip_value(root->start, end, 0);
    if (root->end && skip_space(root->end, end) == end) return true;
    root->start = root->end = NULL;
    return false;
}

char json_type(json_t value) {
    if (!value.start) return 0;
    char c = *value.start;
    return c == '-' || (c >= '0' && c <= '9') ? '0' : c;
}

json_iter_t json_iter(json_t container) {
    json_iter_t iter = { NULL, NULL, false };
    char type = json_type(container);
    if (type != '{' && type != '[') return iter;
    iter.next = container.start + 1;
    iter.end = container.end - 1;
    iter.object = type == '{';
    return iter;
}

bool json_next(json_iter_t *iter, json_t *key, json_t *value) {
    const char *p = iter->next ? skip_space(iter->next, iter->end) : NULL;
    if (!p || p >= iter->end) return false;
    if (*p == ',') p = skip_space(p + 1, iter->end);
    if (key) key->start = key->end = NULL;
    if (iter->object) {
        const char *key_end = skip_string(p, iter->end);
        if (key) {
            key->start = p;
            key->end = key_end;
        }
        p = skip_space(key_end, iter->end) + 1; // The colon
        p = skip_space(p, iter->end);
    }
    value->start = p;
    value->end = skip_value(p, iter->end, 0);
    iter->next = value->end;
    return value->end != NULL;
}

bool json_string(json_t value, char *out, size_t capacity, size_t *length) {
    size_t used = 0;
    if (json_type(value) != '"' || !capacity) return false;
    for (const char *p = value.start + 1; p < value.end - 1;) {
        char character[4];
        size_t size;
        p = string_character(p, value.end - 1, character, &size);
        if (!p || used + size >= capacity) return false;
        memcpy(out + used, character, size);
        used += size;
    }
    out[used] = '\0';
    if (length) *length = used;
    return true;
}

bool json_equals(json_t value, const char *text) {
    size_t length = strlen(text), used = 0;
    if (json_type(value) != '"') return false;
    for (const char *p = value.start + 1; p < value.end - 1;) {
        char character[4];
        size_t size;
        p = string_character(p, value.end - 1, character, &size);
        if (!p || used + size > length || memcmp(text + used, character, size) != 0) return false;
        used += size;
    }
    return used == length;
}

json_t json_get(json_t object, const char *key) {
    json_t none = { NULL, NULL }, name, value;
    if (json_type(object) != '{') return none;
    for (json_iter_t iter = json_iter(object); json_next(&iter, &name, &value);) {
        if (json_equals(name, key)) return value;
    }
    return none;
}

bool json_number(json_t value, double *out) {
    char text[64];
    size_t length = (size_t)(value.end - value.start);
    if (json_type(value) != '0' || length >= sizeof(text)) return false;
    memcpy(text, value.start, length);
    text[length] = '\0';
    *out = strtod(text, NULL);
    return isfinite(*out);
}

void json_out_free(json_out_t *out) {
    free(out->data);
    memset(out, 0, sizeof(*out));
}

bool json_out_reserve(json_out_t *out, size_t capacity) {
    if (capacity <= out->capacity) return true;
    char *data = out->limit && capacity > out->limit ? NULL : realloc(out->data, capacity);
    if (!data) {
        out->failed = true;
        return false;
    }
    out->data = data;
    out->capacity = capacity;
    return true;
}

static void put(json_out_t *out, const char *text, size_t length) {
    if (out->failed) return;
    size_t needed = out->length + length;
    if (needed > out->capacity) {
        size_t capacity = out->capacity ? out->capacity + out->capacity / 2 : 512;
        if (capacity < needed) capacity = needed;
        if (out->limit && capacity > out->limit && needed <= out->limit) capacity = out->limit;
        if (!json_out_reserve(out, capacity)) return;
    }
    memcpy(out->data + out->length, text, length);
    out->length = needed;
}

// Text that is already JSON. All control characters in it are escaped, so nesting needs only these.
static void put_json(json_out_t *out, const char *text, size_t length) {
    if (!out->nested) {
        put(out, text, length);
        return;
    }
    for (size_t i = 0; i < length; i++) {
        if (text[i] == '"' || text[i] == '\\') put(out, "\\", 1);
        put(out, text + i, 1);
    }
}

void json_raw(json_out_t *out, const char *text, size_t length) { put(out, text, length); }

static void put_string(json_out_t *out, const char *text, size_t length) {
    put_json(out, "\"", 1);
    for (size_t i = 0; i < length;) {
        unsigned char c = (unsigned char)text[i];
        size_t size = utf8_character(text + i, length - i);
        char escaped[8];
        if (c == '"' || c == '\\') {
            snprintf(escaped, sizeof(escaped), "\\%c", c);
        } else if (c == '\n' || c == '\r' || c == '\t') {
            snprintf(escaped, sizeof(escaped), "\\%c", c == '\n' ? 'n' : c == '\r' ? 'r' : 't');
        } else if (c < 0x20 || c == 0x7F) {
            snprintf(escaped, sizeof(escaped), "\\u%04x", c);
        } else if (!size) {
            snprintf(escaped, sizeof(escaped), "\\ufffd");
        } else {
            put(out, text + i, size);
            i += size;
            continue;
        }
        put_json(out, escaped, strlen(escaped));
        i++;
    }
    put_json(out, "\"", 1);
}

// The comma before an element, and its key
static void begin(json_out_t *out, const char *key) {
    char last = out->length && !out->failed ? out->data[out->length - 1] : '{';
    if (last != '{' && last != '[' && last != ':') put(out, ",", 1);
    if (key) {
        put_string(out, key, strlen(key));
        put(out, ":", 1);
    }
}

void json_open(json_out_t *out, const char *key, char bracket) {
    begin(out, key);
    put(out, &bracket, 1);
}

void json_close(json_out_t *out, char bracket) { put(out, &bracket, 1); }

void json_add_text(json_out_t *out, const char *key, const char *text, size_t length) {
    begin(out, key);
    put_string(out, text, length);
}

void json_add_string(json_out_t *out, const char *key, const char *text) {
    json_add_text(out, key, text, strlen(text));
}

void json_add_value(json_out_t *out, const char *key, const char *json, size_t length) {
    begin(out, key);
    put_json(out, json, length);
}

void json_add_int(json_out_t *out, const char *key, long value) {
    char text[24];
    json_add_value(out, key, text, (size_t)snprintf(text, sizeof(text), "%ld", value));
}

void json_add_fixed(json_out_t *out, const char *key, double value, int decimals) {
    char text[48];
    int length = snprintf(text, sizeof(text), "%.*f", decimals, value);
    if (!isfinite(value) || length >= (int)sizeof(text)) {
        json_add_null(out, key);
        return;
    }
    // 3.300 -> 3.3
    if (memchr(text, '.', (size_t)length)) {
        while (text[length - 1] == '0') length--;
        if (text[length - 1] == '.') length--;
    }
    json_add_value(out, key, text, (size_t)length);
}

void json_add_bool(json_out_t *out, const char *key, bool value) {
    json_add_value(out, key, value ? "true" : "false", value ? 4 : 5);
}

void json_add_null(json_out_t *out, const char *key) { json_add_value(out, key, "null", 4); }
