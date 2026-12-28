#include "../native/json_view.h"

#include <stdio.h>
#include <string.h>

static int expect_valid(const char *json)
{
    if (!ipc_json_validate_view((const uint8_t *) json, strlen(json))) {
        fprintf(stderr, "expected valid JSON: %s\n", json);
        return 1;
    }
    return 0;
}

static int expect_invalid(const char *json)
{
    if (ipc_json_validate_view((const uint8_t *) json, strlen(json))) {
        fprintf(stderr, "expected invalid JSON: %s\n", json);
        return 1;
    }
    return 0;
}

int main(void)
{
    static const char utf8[] = "{\"greeting\":\"Привет\",\"n\":-1.25e+2}";
    static const uint8_t invalid_utf8[] = {'"', 0xc0, 0xaf, '"'};
    char too_deep[2 * (IPC_JSON_MAX_DEPTH + 2) + 2];
    size_t position = 0;
    int failures = 0;

    failures += expect_valid("{\"id\":1,\"items\":[true,false,null,{\"x\":\"a\\nb\"}]}");
    failures += expect_valid(" [ 0, -0, 12, 1.0, 2e10, \"\\u20ac\" ] ");
    failures += expect_valid("{}") + expect_valid("[]") + expect_valid("\"text\"");
    failures += expect_valid(utf8);
    failures += expect_invalid("");
    failures += expect_invalid("{\"x\":}");
    failures += expect_invalid("{\"x\":1,}");
    failures += expect_invalid("[1,]");
    failures += expect_invalid("01");
    failures += expect_invalid("1.");
    failures += expect_invalid("1e+");
    failures += expect_invalid("true false");
    failures += expect_invalid("\"bad\\qescape\"");
    failures += expect_invalid("\"unclosed");
    failures += expect_invalid("\"control\nbyte\"");
    if (ipc_json_validate_view(invalid_utf8, sizeof(invalid_utf8))) {
        fprintf(stderr, "expected invalid UTF-8 in JSON string\n");
        failures++;
    }

    for (unsigned int i = 0; i < IPC_JSON_MAX_DEPTH + 1; i++) too_deep[position++] = '[';
    too_deep[position++] = '0';
    for (unsigned int i = 0; i < IPC_JSON_MAX_DEPTH + 1; i++) too_deep[position++] = ']';
    if (ipc_json_validate_view((const uint8_t *) too_deep, position)) {
        fprintf(stderr, "expected excessive nesting to be rejected\n");
        failures++;
    }

    if (failures != 0) return 1;
    puts("zero-copy JSON view parser: PASS");
    return 0;
}
