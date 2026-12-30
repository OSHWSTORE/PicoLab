#ifndef PICOLAB_JSON_H
#define PICOLAB_JSON_H

// A small JSON reader and writer. The reader works on the original text without copying it.

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// One value inside a checked text. start is NULL when a key does not exist.
typedef struct {
    const char *start;
    const char *end;
} json_t;

typedef struct {
    const char *next;
    const char *end;
    bool object;
} json_iter_t;

// Checks the complete text. The functions below may only be used on values from here.
bool json_parse(const char *text, size_t length, json_t *root);

// '{' '[' '"' '0' (number) 't' (true) 'f' (false) 'n' (null), or 0 for a missing value
char json_type(json_t value);
json_t json_get(json_t object, const char *key);
json_iter_t json_iter(json_t container);
bool json_next(json_iter_t *iter, json_t *key, json_t *value);

// Copies a string as UTF-8. Returns false if it is no string or does not fit with its final 0.
bool json_string(json_t value, char *out, size_t capacity, size_t *length);
bool json_equals(json_t value, const char *text);
bool json_number(json_t value, double *out);

// Writes JSON into a buffer that grows as needed. Commas are added automatically.
typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    size_t limit;
    bool failed; // Out of memory or over the limit
    bool nested; // Writes JSON text inside a JSON string
} json_out_t;

void json_out_free(json_out_t *out);
bool json_out_reserve(json_out_t *out, size_t capacity);
void json_raw(json_out_t *out, const char *text, size_t length);
void json_open(json_out_t *out, const char *key, char bracket); // key is NULL inside arrays
void json_close(json_out_t *out, char bracket);
void json_add_string(json_out_t *out, const char *key, const char *text);
void json_add_text(json_out_t *out, const char *key, const char *text, size_t length);
void json_add_int(json_out_t *out, const char *key, long value);
void json_add_fixed(json_out_t *out, const char *key, double value, int decimals);
void json_add_bool(json_out_t *out, const char *key, bool value);
void json_add_null(json_out_t *out, const char *key);
void json_add_value(json_out_t *out, const char *key, const char *json, size_t length);

// Length of the valid UTF-8 character at text, or 0
size_t utf8_character(const char *text, size_t length);

#endif
