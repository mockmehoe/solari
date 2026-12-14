#include "../src/json.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

int main(void) {
    const char *input =
        "{\"routes\":[{\"number\":\"123\",\"delay\":-4,\"valid\":true,"
        "\"station\":\"Łódź \\uD83D\\uDE82\"}],\"empty\":null}";
    JsonDocument document;
    char error[128];
    assert(json_parse(&document, input, error, sizeof(error)));
    size_t routes = json_object_get(&document, 0, "routes");
    assert(json_array_size(&document, routes) == 1);
    size_t route = json_array_get(&document, routes, 0);
    assert(json_string_equals(&document, json_object_get(&document, route, "number"), "123"));
    int delay = 0;
    assert(json_int(&document, json_object_get(&document, route, "delay"), &delay));
    assert(delay == -4);
    bool valid = false;
    assert(json_bool(&document, json_object_get(&document, route, "valid"), &valid));
    assert(valid);
    char *station = json_string(&document, json_object_get(&document, route, "station"));
    assert(station != NULL && strcmp(station, "Łódź 🚂") == 0);
    free(station);
    json_free(&document);

    assert(!json_parse(&document, "{\"invalid\":01}", error, sizeof(error)));
    return 0;
}
