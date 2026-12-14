#ifndef SOLARI_JSON_H
#define SOLARI_JSON_H

#include <stdbool.h>
#include <stddef.h>

typedef enum {
    JSON_OBJECT,
    JSON_ARRAY,
    JSON_STRING,
    JSON_PRIMITIVE
} JsonKind;

typedef struct {
    JsonKind kind;
    size_t start;
    size_t end;
    size_t next;
} JsonToken;

typedef struct {
    const char *text;
    JsonToken *tokens;
    size_t count;
} JsonDocument;

bool json_parse(JsonDocument *document, const char *text, char *error, size_t error_size);
void json_free(JsonDocument *document);
size_t json_object_get(const JsonDocument *document, size_t object, const char *key);
size_t json_array_size(const JsonDocument *document, size_t array);
size_t json_array_get(const JsonDocument *document, size_t array, size_t index);
char *json_string(const JsonDocument *document, size_t token);
bool json_string_equals(const JsonDocument *document, size_t token, const char *value);
bool json_int(const JsonDocument *document, size_t token, int *value);
bool json_bool(const JsonDocument *document, size_t token, bool *value);

#endif
