#include "json.h"

#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define JSON_NONE ((size_t)-1)

typedef struct {
    const char *text;
    size_t length;
    size_t position;
    size_t token_capacity;
    JsonDocument *document;
    char *error;
    size_t error_size;
} Parser;

static void set_error(Parser *parser, const char *message) {
    if (parser->error_size > 0) {
        snprintf(parser->error, parser->error_size, "%s at byte %zu", message,
                 parser->position);
    }
}

static void skip_space(Parser *parser) {
    while (parser->position < parser->length &&
           isspace((unsigned char)parser->text[parser->position])) {
        parser->position++;
    }
}

static size_t add_token(Parser *parser, JsonKind kind, size_t start) {
    if (parser->document->count == parser->token_capacity) {
        size_t capacity = parser->token_capacity == 0 ? 256 : parser->token_capacity * 2;
        if (capacity < parser->token_capacity ||
            capacity > SIZE_MAX / sizeof(JsonToken)) {
            set_error(parser, "json document is too large");
            return JSON_NONE;
        }
        JsonToken *tokens =
            realloc(parser->document->tokens, capacity * sizeof(JsonToken));
        if (tokens == NULL) {
            set_error(parser, "out of memory");
            return JSON_NONE;
        }
        parser->document->tokens = tokens;
        parser->token_capacity = capacity;
    }
    size_t index = parser->document->count++;
    parser->document->tokens[index] = (JsonToken){
        .kind = kind,
        .start = start,
        .end = start,
        .next = index + 1,
    };
    return index;
}

static bool parse_value(Parser *parser, size_t *result);

static bool valid_primitive(const char *text, size_t length) {
    if ((length == 4 && memcmp(text, "true", 4) == 0) ||
        (length == 5 && memcmp(text, "false", 5) == 0) ||
        (length == 4 && memcmp(text, "null", 4) == 0)) {
        return true;
    }
    size_t index = 0;
    if (index < length && text[index] == '-') {
        index++;
    }
    if (index >= length) {
        return false;
    }
    if (text[index] == '0') {
        index++;
        if (index < length && isdigit((unsigned char)text[index])) {
            return false;
        }
    } else if (text[index] >= '1' && text[index] <= '9') {
        while (index < length && isdigit((unsigned char)text[index])) {
            index++;
        }
    } else {
        return false;
    }
    if (index < length && text[index] == '.') {
        index++;
        size_t fraction_start = index;
        while (index < length && isdigit((unsigned char)text[index])) {
            index++;
        }
        if (index == fraction_start) {
            return false;
        }
    }
    if (index < length && (text[index] == 'e' || text[index] == 'E')) {
        index++;
        if (index < length && (text[index] == '+' || text[index] == '-')) {
            index++;
        }
        size_t exponent_start = index;
        while (index < length && isdigit((unsigned char)text[index])) {
            index++;
        }
        if (index == exponent_start) {
            return false;
        }
    }
    return index == length;
}

static bool parse_string(Parser *parser, size_t *result) {
    size_t start = parser->position++;
    size_t token = add_token(parser, JSON_STRING, start + 1);
    if (token == JSON_NONE) {
        return false;
    }
    while (parser->position < parser->length) {
        unsigned char character = (unsigned char)parser->text[parser->position++];
        if (character == '"') {
            parser->document->tokens[token].end = parser->position - 1;
            *result = token;
            return true;
        }
        if (character < 0x20) {
            set_error(parser, "control character in string");
            return false;
        }
        if (character != '\\') {
            continue;
        }
        if (parser->position >= parser->length) {
            break;
        }
        char escaped = parser->text[parser->position++];
        if (strchr("\"\\/bfnrt", escaped) != NULL) {
            continue;
        }
        if (escaped != 'u' || parser->length - parser->position < 4) {
            set_error(parser, "invalid string escape");
            return false;
        }
        for (size_t i = 0; i < 4; i++) {
            if (!isxdigit((unsigned char)parser->text[parser->position + i])) {
                set_error(parser, "invalid unicode escape");
                return false;
            }
        }
        parser->position += 4;
    }
    set_error(parser, "unterminated string");
    return false;
}

static bool parse_container(Parser *parser, JsonKind kind, size_t *result) {
    char closing = kind == JSON_OBJECT ? '}' : ']';
    parser->position++;
    size_t token = add_token(parser, kind, parser->position - 1);
    if (token == JSON_NONE) {
        return false;
    }
    skip_space(parser);
    if (parser->position < parser->length &&
        parser->text[parser->position] == closing) {
        parser->position++;
        parser->document->tokens[token].end = parser->position;
        parser->document->tokens[token].next = parser->document->count;
        *result = token;
        return true;
    }

    while (parser->position < parser->length) {
        size_t child;
        if (kind == JSON_OBJECT) {
            if (parser->text[parser->position] != '"') {
                set_error(parser, "expected object key");
                return false;
            }
            if (!parse_string(parser, &child)) {
                return false;
            }
            skip_space(parser);
            if (parser->position >= parser->length ||
                parser->text[parser->position++] != ':') {
                set_error(parser, "expected ':'");
                return false;
            }
            skip_space(parser);
        }
        if (!parse_value(parser, &child)) {
            return false;
        }
        skip_space(parser);
        if (parser->position >= parser->length) {
            break;
        }
        char separator = parser->text[parser->position++];
        if (separator == closing) {
            parser->document->tokens[token].end = parser->position;
            parser->document->tokens[token].next = parser->document->count;
            *result = token;
            return true;
        }
        if (separator != ',') {
            set_error(parser, "expected ',' or closing bracket");
            return false;
        }
        skip_space(parser);
    }
    set_error(parser, "unterminated object or array");
    return false;
}

static bool parse_value(Parser *parser, size_t *result) {
    skip_space(parser);
    if (parser->position >= parser->length) {
        set_error(parser, "expected value");
        return false;
    }
    char character = parser->text[parser->position];
    if (character == '{') {
        return parse_container(parser, JSON_OBJECT, result);
    }
    if (character == '[') {
        return parse_container(parser, JSON_ARRAY, result);
    }
    if (character == '"') {
        return parse_string(parser, result);
    }

    size_t start = parser->position;
    while (parser->position < parser->length &&
           strchr(",]} \t\r\n", parser->text[parser->position]) == NULL) {
        parser->position++;
    }
    if (parser->position == start) {
        set_error(parser, "invalid value");
        return false;
    }
    if (!valid_primitive(parser->text + start, parser->position - start)) {
        set_error(parser, "invalid value");
        return false;
    }
    size_t token = add_token(parser, JSON_PRIMITIVE, start);
    if (token == JSON_NONE) {
        return false;
    }
    parser->document->tokens[token].end = parser->position;
    parser->document->tokens[token].next = parser->document->count;
    *result = token;
    return true;
}

bool json_parse(JsonDocument *document, const char *text, char *error, size_t error_size) {
    memset(document, 0, sizeof(*document));
    if (error_size > 0) {
        error[0] = '\0';
    }
    Parser parser = {
        .text = text,
        .length = strlen(text),
        .document = document,
        .error = error,
        .error_size = error_size,
    };
    size_t root;
    if (!parse_value(&parser, &root)) {
        json_free(document);
        return false;
    }
    skip_space(&parser);
    if (parser.position != parser.length || root != 0) {
        set_error(&parser, "unexpected trailing data");
        json_free(document);
        return false;
    }
    document->text = text;
    return true;
}

void json_free(JsonDocument *document) {
    free(document->tokens);
    memset(document, 0, sizeof(*document));
}

static bool token_key_equals(const JsonDocument *document, size_t token,
                             const char *key) {
    if (token >= document->count || document->tokens[token].kind != JSON_STRING) {
        return false;
    }
    size_t length = document->tokens[token].end - document->tokens[token].start;
    return strlen(key) == length &&
           memcmp(document->text + document->tokens[token].start, key, length) == 0;
}

size_t json_object_get(const JsonDocument *document, size_t object, const char *key) {
    if (object >= document->count || document->tokens[object].kind != JSON_OBJECT) {
        return JSON_NONE;
    }
    size_t cursor = object + 1;
    while (cursor < document->tokens[object].next) {
        size_t value = cursor + 1;
        if (value >= document->tokens[object].next) {
            return JSON_NONE;
        }
        if (token_key_equals(document, cursor, key)) {
            return value;
        }
        cursor = document->tokens[value].next;
    }
    return JSON_NONE;
}

size_t json_array_size(const JsonDocument *document, size_t array) {
    if (array >= document->count || document->tokens[array].kind != JSON_ARRAY) {
        return 0;
    }
    size_t count = 0;
    for (size_t cursor = array + 1; cursor < document->tokens[array].next;
         cursor = document->tokens[cursor].next) {
        count++;
    }
    return count;
}

size_t json_array_get(const JsonDocument *document, size_t array, size_t index) {
    if (array >= document->count || document->tokens[array].kind != JSON_ARRAY) {
        return JSON_NONE;
    }
    size_t cursor = array + 1;
    while (cursor < document->tokens[array].next && index > 0) {
        cursor = document->tokens[cursor].next;
        index--;
    }
    return cursor < document->tokens[array].next ? cursor : JSON_NONE;
}

static void append_utf8(char *output, size_t capacity, size_t *length, uint32_t code) {
    unsigned char bytes[4];
    size_t count;
    if (code <= 0x7f) {
        bytes[0] = (unsigned char)code;
        count = 1;
    } else if (code <= 0x7ff) {
        bytes[0] = (unsigned char)(0xc0 | (code >> 6));
        bytes[1] = (unsigned char)(0x80 | (code & 0x3f));
        count = 2;
    } else if (code <= 0xffff) {
        bytes[0] = (unsigned char)(0xe0 | (code >> 12));
        bytes[1] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | (code & 0x3f));
        count = 3;
    } else {
        bytes[0] = (unsigned char)(0xf0 | (code >> 18));
        bytes[1] = (unsigned char)(0x80 | ((code >> 12) & 0x3f));
        bytes[2] = (unsigned char)(0x80 | ((code >> 6) & 0x3f));
        bytes[3] = (unsigned char)(0x80 | (code & 0x3f));
        count = 4;
    }
    if (*length + count < capacity) {
        memcpy(output + *length, bytes, count);
        *length += count;
    }
}

static bool read_hex4(const char *text, uint32_t *value) {
    *value = 0;
    for (size_t i = 0; i < 4; i++) {
        unsigned char character = (unsigned char)text[i];
        unsigned digit = isdigit(character) ? character - '0'
                         : character >= 'a' && character <= 'f'
                             ? character - 'a' + 10
                         : character >= 'A' && character <= 'F'
                             ? character - 'A' + 10
                             : 16;
        if (digit > 15) {
            return false;
        }
        *value = (*value << 4) | digit;
    }
    return true;
}

char *json_string(const JsonDocument *document, size_t token) {
    if (token >= document->count || document->tokens[token].kind != JSON_STRING) {
        return NULL;
    }
    size_t input_length = document->tokens[token].end - document->tokens[token].start;
    size_t capacity = input_length * 2 + 1;
    char *output = malloc(capacity);
    if (output == NULL) {
        return NULL;
    }
    size_t input = document->tokens[token].start;
    size_t end = document->tokens[token].end;
    size_t length = 0;
    while (input < end) {
        unsigned char character = (unsigned char)document->text[input++];
        if (character != '\\') {
            output[length++] = (char)character;
            continue;
        }
        char escaped = document->text[input++];
        switch (escaped) {
        case '"': output[length++] = '"'; break;
        case '\\': output[length++] = '\\'; break;
        case '/': output[length++] = '/'; break;
        case 'b': output[length++] = '\b'; break;
        case 'f': output[length++] = '\f'; break;
        case 'n': output[length++] = '\n'; break;
        case 'r': output[length++] = '\r'; break;
        case 't': output[length++] = '\t'; break;
        case 'u': {
            uint32_t code;
            if (!read_hex4(document->text + input, &code)) {
                free(output);
                return NULL;
            }
            input += 4;
            if (code >= 0xd800 && code <= 0xdbff && input + 6 <= end &&
                document->text[input] == '\\' && document->text[input + 1] == 'u') {
                uint32_t low;
                if (!read_hex4(document->text + input + 2, &low) ||
                    low < 0xdc00 || low > 0xdfff) {
                    free(output);
                    return NULL;
                }
                code = 0x10000 + ((code - 0xd800) << 10) + (low - 0xdc00);
                input += 6;
            }
            if (code >= 0xd800 && code <= 0xdfff) {
                free(output);
                return NULL;
            }
            append_utf8(output, capacity, &length, code);
            break;
        }
        default:
            free(output);
            return NULL;
        }
    }
    output[length] = '\0';
    return output;
}

bool json_string_equals(const JsonDocument *document, size_t token, const char *value) {
    char *actual = json_string(document, token);
    if (actual == NULL) {
        return false;
    }
    bool equals = strcmp(actual, value) == 0;
    free(actual);
    return equals;
}

bool json_int(const JsonDocument *document, size_t token, int *value) {
    if (token >= document->count || document->tokens[token].kind != JSON_PRIMITIVE) {
        return false;
    }
    size_t length = document->tokens[token].end - document->tokens[token].start;
    if (length == 0 || length >= 32) {
        return false;
    }
    char buffer[32];
    memcpy(buffer, document->text + document->tokens[token].start, length);
    buffer[length] = '\0';
    char *end;
    long parsed = strtol(buffer, &end, 10);
    if (*end != '\0' || parsed < INT32_MIN || parsed > INT32_MAX) {
        return false;
    }
    *value = (int)parsed;
    return true;
}

bool json_bool(const JsonDocument *document, size_t token, bool *value) {
    if (token >= document->count || document->tokens[token].kind != JSON_PRIMITIVE) {
        return false;
    }
    size_t length = document->tokens[token].end - document->tokens[token].start;
    const char *text = document->text + document->tokens[token].start;
    if (length == 4 && memcmp(text, "true", 4) == 0) {
        *value = true;
        return true;
    }
    if (length == 5 && memcmp(text, "false", 5) == 0) {
        *value = false;
        return true;
    }
    return false;
}
