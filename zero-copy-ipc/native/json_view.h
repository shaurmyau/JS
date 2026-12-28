#ifndef ZERO_COPY_IPC_JSON_VIEW_H
#define ZERO_COPY_IPC_JSON_VIEW_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define IPC_JSON_MAX_DEPTH 64u

typedef struct {
    const uint8_t *data;
    size_t length;
    size_t position;
} ipc_json_parser_t;

/* Allocation-free JSON parser: it only walks the caller's mmap-backed byte view. */
static void ipc_json_skip_ws(ipc_json_parser_t *parser)
{
    while (parser->position < parser->length) {
        uint8_t c = parser->data[parser->position];
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r') break;
        parser->position++;
    }
}

static int ipc_json_digit(uint8_t c) { return c >= '0' && c <= '9'; }
static int ipc_json_hex(uint8_t c)
{
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

static int ipc_json_utf8(ipc_json_parser_t *parser, uint8_t lead)
{
    uint8_t second;
    unsigned int remaining;

    if (lead >= 0xc2 && lead <= 0xdf) remaining = 1;
    else if (lead >= 0xe0 && lead <= 0xef) remaining = 2;
    else if (lead >= 0xf0 && lead <= 0xf4) remaining = 3;
    else return 0;

    if (parser->length - parser->position < remaining) return 0;
    second = parser->data[parser->position];
    if ((second & 0xc0) != 0x80) return 0;
    if (lead == 0xe0 && second < 0xa0) return 0;
    if (lead == 0xed && second >= 0xa0) return 0;
    if (lead == 0xf0 && second < 0x90) return 0;
    if (lead == 0xf4 && second > 0x8f) return 0;

    parser->position++;
    while (--remaining != 0) {
        uint8_t c = parser->data[parser->position++];
        if ((c & 0xc0) != 0x80) return 0;
    }
    return 1;
}

static int ipc_json_string(ipc_json_parser_t *parser)
{
    if (parser->position >= parser->length || parser->data[parser->position++] != '"') return 0;
    while (parser->position < parser->length) {
        uint8_t c = parser->data[parser->position++];
        if (c == '"') return 1;
        if (c < 0x20) return 0;
        if (c >= 0x80) {
            if (!ipc_json_utf8(parser, c)) return 0;
            continue;
        }
        if (c != '\\') continue;
        if (parser->position >= parser->length) return 0;
        c = parser->data[parser->position++];
        if (c == '"' || c == '\\' || c == '/' || c == 'b' || c == 'f'
            || c == 'n' || c == 'r' || c == 't') continue;
        if (c != 'u' || parser->length - parser->position < 4) return 0;
        for (unsigned int i = 0; i < 4; i++) {
            if (!ipc_json_hex(parser->data[parser->position++])) return 0;
        }
    }
    return 0;
}

static int ipc_json_number(ipc_json_parser_t *parser)
{
    size_t start = parser->position;
    if (parser->position < parser->length && parser->data[parser->position] == '-') parser->position++;
    if (parser->position >= parser->length) return 0;

    if (parser->data[parser->position] == '0') {
        parser->position++;
        if (parser->position < parser->length && ipc_json_digit(parser->data[parser->position])) return 0;
    } else {
        uint8_t c = parser->data[parser->position];
        if (c < '1' || c > '9') return 0;
        do { parser->position++; }
        while (parser->position < parser->length && ipc_json_digit(parser->data[parser->position]));
    }

    if (parser->position < parser->length && parser->data[parser->position] == '.') {
        parser->position++;
        if (parser->position >= parser->length || !ipc_json_digit(parser->data[parser->position])) return 0;
        do { parser->position++; }
        while (parser->position < parser->length && ipc_json_digit(parser->data[parser->position]));
    }

    if (parser->position < parser->length
        && (parser->data[parser->position] == 'e' || parser->data[parser->position] == 'E')) {
        parser->position++;
        if (parser->position < parser->length
            && (parser->data[parser->position] == '+' || parser->data[parser->position] == '-')) parser->position++;
        if (parser->position >= parser->length || !ipc_json_digit(parser->data[parser->position])) return 0;
        do { parser->position++; }
        while (parser->position < parser->length && ipc_json_digit(parser->data[parser->position]));
    }
    return parser->position > start;
}

static int ipc_json_value(ipc_json_parser_t *parser, unsigned int depth);

static int ipc_json_array(ipc_json_parser_t *parser, unsigned int depth)
{
    parser->position++;
    ipc_json_skip_ws(parser);
    if (parser->position < parser->length && parser->data[parser->position] == ']') {
        parser->position++;
        return 1;
    }
    for (;;) {
        if (!ipc_json_value(parser, depth + 1)) return 0;
        ipc_json_skip_ws(parser);
        if (parser->position >= parser->length) return 0;
        if (parser->data[parser->position] == ']') {
            parser->position++;
            return 1;
        }
        if (parser->data[parser->position++] != ',') return 0;
        ipc_json_skip_ws(parser);
    }
}

static int ipc_json_object(ipc_json_parser_t *parser, unsigned int depth)
{
    parser->position++;
    ipc_json_skip_ws(parser);
    if (parser->position < parser->length && parser->data[parser->position] == '}') {
        parser->position++;
        return 1;
    }
    for (;;) {
        if (!ipc_json_string(parser)) return 0;
        ipc_json_skip_ws(parser);
        if (parser->position >= parser->length || parser->data[parser->position++] != ':') return 0;
        ipc_json_skip_ws(parser);
        if (!ipc_json_value(parser, depth + 1)) return 0;
        ipc_json_skip_ws(parser);
        if (parser->position >= parser->length) return 0;
        if (parser->data[parser->position] == '}') {
            parser->position++;
            return 1;
        }
        if (parser->data[parser->position++] != ',') return 0;
        ipc_json_skip_ws(parser);
    }
}

static int ipc_json_value(ipc_json_parser_t *parser, unsigned int depth)
{
    uint8_t c;
    if (depth > IPC_JSON_MAX_DEPTH || parser->position >= parser->length) return 0;
    c = parser->data[parser->position];

    if (c == '{') return ipc_json_object(parser, depth);
    if (c == '[') return ipc_json_array(parser, depth);
    if (c == '"') return ipc_json_string(parser);
    if (c == 't' && parser->length - parser->position >= 4
        && memcmp(parser->data + parser->position, "true", 4) == 0) {
        parser->position += 4;
        return 1;
    }
    if (c == 'f' && parser->length - parser->position >= 5
        && memcmp(parser->data + parser->position, "false", 5) == 0) {
        parser->position += 5;
        return 1;
    }
    if (c == 'n' && parser->length - parser->position >= 4
        && memcmp(parser->data + parser->position, "null", 4) == 0) {
        parser->position += 4;
        return 1;
    }
    return ipc_json_number(parser);
}

static int ipc_json_validate_view(const uint8_t *data, size_t length)
{
    ipc_json_parser_t parser = { .data = data, .length = length, .position = 0 };
    if (data == NULL || length == 0) return 0;
    ipc_json_skip_ws(&parser);
    if (!ipc_json_value(&parser, 0)) return 0;
    ipc_json_skip_ws(&parser);
    return parser.position == parser.length;
}

#endif
