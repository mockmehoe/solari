#define _XOPEN_SOURCE 700

#include "open_data.h"

#include "json.h"

#include <curl/curl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define API_URL "https://pdp-api.plk-sa.pl/api/v1"
#define RESPONSE_LIMIT (128u * 1024u * 1024u)
#define JSON_NONE ((size_t)-1)

typedef struct {
    char *data;
    size_t length;
    size_t capacity;
    int limit_exceeded;
    int out_of_memory;
} ResponseBuffer;

static void set_error(char *error, size_t size, const char *message) {
    if (size > 0) {
        snprintf(error, size, "%s", message);
    }
}

static char *duplicate_string(const char *text) {
    if (text == NULL) {
        return NULL;
    }
    size_t length = strlen(text) + 1;
    char *copy = malloc(length);
    if (copy != NULL) {
        memcpy(copy, text, length);
    }
    return copy;
}

static size_t receive_response(char *data, size_t size, size_t count, void *context) {
    ResponseBuffer *buffer = context;
    if (size != 0 && count > SIZE_MAX / size) {
        return 0;
    }
    size_t bytes = size * count;
    if (bytes > RESPONSE_LIMIT - buffer->length - 1) {
        buffer->limit_exceeded = 1;
        return 0;
    }
    size_t required = buffer->length + bytes + 1;
    if (required > buffer->capacity) {
        size_t capacity = buffer->capacity == 0 ? 4096 : buffer->capacity;
        while (capacity < required) {
            if (capacity > RESPONSE_LIMIT / 2) {
                capacity = RESPONSE_LIMIT + 1;
                break;
            }
            capacity *= 2;
        }
        char *resized = realloc(buffer->data, capacity);
        if (resized == NULL) {
            buffer->out_of_memory = 1;
            return 0;
        }
        buffer->data = resized;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->length, data, bytes);
    buffer->length += bytes;
    buffer->data[buffer->length] = '\0';
    return bytes;
}

static int request_cancelled(void *context, curl_off_t download_total,
                             curl_off_t download_now, curl_off_t upload_total,
                             curl_off_t upload_now) {
    const OpenDataClient *client = context;
    (void)download_total;
    (void)download_now;
    (void)upload_total;
    (void)upload_now;
    return client->cancel_requested != NULL &&
           atomic_load_explicit(client->cancel_requested, memory_order_relaxed);
}

static int request(OpenDataClient *client, const char *url, char **body,
                   char *error, size_t error_size) {
    *body = NULL;
    ResponseBuffer buffer = {0};
    CURL *curl = client->http_handle;
    if (curl == NULL) {
        set_error(error, error_size, "nie można utworzyć klienta http");
        return 0;
    }
    curl_easy_reset(curl);
    size_t header_size = strlen(client->api_key) + 13;
    char *api_header = malloc(header_size);
    if (api_header == NULL) {
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    snprintf(api_header, header_size, "X-API-Key: %s", client->api_key);
    struct curl_slist *headers = curl_slist_append(NULL, api_header);
    free(api_header);
    if (headers == NULL) {
        set_error(error, error_size, "brak pamięci");
        return 0;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "solari-c/0.1.0");
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, request_cancelled);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, client);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, receive_response);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &buffer);
    CURLcode result = curl_easy_perform(curl);
    long status = 0;
    if (result == CURLE_OK) {
        curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    }
    curl_slist_free_all(headers);

    if (result != CURLE_OK) {
        if (buffer.limit_exceeded) {
            set_error(error, error_size,
                      "odpowiedź api PLK przekracza limit 128 MiB");
        } else if (buffer.out_of_memory) {
            set_error(error, error_size,
                      "brak pamięci podczas odbierania odpowiedzi api PLK");
        } else {
            snprintf(error, error_size, "błąd połączenia z api PLK: %s",
                     curl_easy_strerror(result));
        }
        free(buffer.data);
        return 0;
    }
    if (status < 200 || status >= 300) {
        switch (status) {
        case 401:
            set_error(error, error_size, "klucz api jest nieprawidłowy lub nieaktywny (http 401)");
            break;
        case 403:
            set_error(error, error_size, "brak uprawnień api PLK (http 403)");
            break;
        case 429:
            set_error(error, error_size, "przekroczono limit zapytań api (http 429)");
            break;
        default:
            snprintf(error, error_size, "serwer api PLK zwrócił http %ld", status);
            break;
        }
        free(buffer.data);
        return 0;
    }
    if (buffer.data == NULL) {
        buffer.data = duplicate_string("");
        if (buffer.data == NULL) {
            set_error(error, error_size, "brak pamięci");
            return 0;
        }
    }
    *body = buffer.data;
    return 1;
}

static size_t object_get(const JsonDocument *document, size_t object, const char *key) {
    return json_object_get(document, object, key);
}

static size_t object_get_any(const JsonDocument *document, size_t object,
                             const char *full_name, const char *short_name) {
    size_t value = object_get(document, object, full_name);
    return value == JSON_NONE ? object_get(document, object, short_name) : value;
}

static char *json_string_any(const JsonDocument *document, size_t object,
                             const char *full_name, const char *short_name) {
    return json_string(document,
                       object_get_any(document, object, full_name, short_name));
}

static int integer_any(const JsonDocument *document, size_t object,
                       const char *full_name, const char *short_name, int fallback) {
    int value;
    return json_int(document,
                    object_get_any(document, object, full_name, short_name), &value)
               ? value
               : fallback;
}

static int operating_date_matches(const JsonDocument *document, size_t dates,
                                  const char *date) {
    for (size_t i = 0; i < json_array_size(document, dates); i++) {
        if (json_string_equals(document, json_array_get(document, dates, i), date)) {
            return 1;
        }
    }
    return 0;
}

static void replace_platform(char **current, char *value) {
    if (value != NULL) {
        free(*current);
        *current = value;
    }
}

static void read_platform_values(const JsonDocument *document, size_t station,
                                 const char *operating_date, PlannedStop *stop) {
    stop->arrival_platform =
        json_string_any(document, station, "arrivalPlatform", "apl");
    stop->arrival_track =
        json_string_any(document, station, "arrivalTrack", "atr");
    stop->departure_platform =
        json_string_any(document, station, "departurePlatform", "dpl");
    stop->departure_track =
        json_string_any(document, station, "departureTrack", "dtr");

    size_t variants = object_get_any(document, station, "platformVariants", "pv");
    for (size_t i = 0; i < json_array_size(document, variants); i++) {
        size_t variant = json_array_get(document, variants, i);
        size_t dates = object_get_any(document, variant, "operatingDates", "od");
        if (!operating_date_matches(document, dates, operating_date)) {
            continue;
        }
        replace_platform(&stop->arrival_platform,
                         json_string_any(document, variant, "arrivalPlatform", "apl"));
        replace_platform(&stop->arrival_track,
                         json_string_any(document, variant, "arrivalTrack", "atr"));
        replace_platform(&stop->departure_platform,
                         json_string_any(document, variant, "departurePlatform", "dpl"));
        replace_platform(&stop->departure_track,
                         json_string_any(document, variant, "departureTrack", "dtr"));
        break;
    }
}

static char *string_or_empty(const JsonDocument *document, size_t object,
                             const char *key) {
    char *value = json_string(document, object_get(document, object, key));
    return value == NULL ? duplicate_string("") : value;
}

static int integer_or(const JsonDocument *document, size_t object, const char *key,
                      int fallback) {
    int value;
    return json_int(document, object_get(document, object, key), &value)
               ? value
               : fallback;
}

static char *format_clock(const char *input) {
    if (input == NULL || input[0] == '\0') {
        return NULL;
    }
    unsigned hour = 0;
    unsigned minute = 0;
    if (strncmp(input, "PT", 2) == 0) {
        const char *cursor = input + 2;
        while (*cursor != '\0') {
            char *end;
            unsigned long amount = strtoul(cursor, &end, 10);
            if (end == cursor || amount > UINT_MAX) {
                return NULL;
            }
            if (*end == 'H') {
                hour = (unsigned)amount;
            } else if (*end == 'M') {
                minute = (unsigned)amount;
            } else if (*end == 'S') {
                end++;
            } else {
                return NULL;
            }
            cursor = end + (*end != '\0');
        }
        if (hour > 23 || minute > 59) {
            return NULL;
        }
    } else {
        const char *clock = strrchr(input, 'T');
        clock = clock == NULL ? input : clock + 1;
        const char *dot = strchr(clock, '.');
        if (dot != NULL) {
            clock = dot + 1;
        }
        if (sscanf(clock, "%u:%u", &hour, &minute) != 2 || hour > 23 ||
            minute > 59) {
            return NULL;
        }
    }
    char *formatted = malloc(6);
    if (formatted != NULL) {
        snprintf(formatted, 6, "%02u:%02u", hour, minute);
    }
    return formatted;
}

static int stop_compare(const void *left, const void *right) {
    const PlannedStop *a = left;
    const PlannedStop *b = right;
    return (a->order_number > b->order_number) - (a->order_number < b->order_number);
}

static void free_candidate(TrainCandidate *candidate) {
    free(candidate->number);
    free(candidate->carrier);
    free(candidate->from);
    free(candidate->to);
    free(candidate->departure);
    free(candidate->arrival);
    for (size_t i = 0; candidate->stops != NULL && i < candidate->stop_count; i++) {
        free(candidate->stops[i].station);
        free(candidate->stops[i].arrival);
        free(candidate->stops[i].departure);
        free(candidate->stops[i].arrival_platform);
        free(candidate->stops[i].arrival_track);
        free(candidate->stops[i].departure_platform);
        free(candidate->stops[i].departure_track);
    }
    free(candidate->stops);
    memset(candidate, 0, sizeof(*candidate));
}

void open_data_free_candidates(TrainCandidate *candidates, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free_candidate(&candidates[i]);
    }
    free(candidates);
}

void open_data_free_station_trains(StationTrain *trains, size_t count) {
    for (size_t i = 0; i < count; i++) {
        free_candidate(&trains[i].candidate);
    }
    free(trains);
}

static char *station_name(const JsonDocument *document, size_t dictionaries,
                          int station_id) {
    size_t stations = object_get_any(document, dictionaries, "stations", "st");
    char id[32];
    snprintf(id, sizeof(id), "%d", station_id);
    size_t station = object_get(document, stations, id);
    char *name = json_string_any(document, station, "name", "nm");
    if (name == NULL) {
        char fallback[48];
        snprintf(fallback, sizeof(fallback), "stacja %d", station_id);
        return duplicate_string(fallback);
    }
    return name;
}

static int has_fallback_station_name(const PlannedStop *stop) {
    char fallback[48];
    snprintf(fallback, sizeof(fallback), "stacja %d", stop->station_id);
    return strcmp(stop->station, fallback) == 0;
}

static int load_station_dictionary(OpenDataClient *client, char *error,
                                   size_t error_size) {
    if (client->station_dictionary_loaded) {
        return 1;
    }
    char *body;
    if (!request(client, API_URL "/dictionaries/stations?page=1&pageSize=10000",
                 &body, error, error_size)) {
        return 0;
    }
    JsonDocument document;
    if (!json_parse(&document, body, error, error_size)) {
        free(body);
        return 0;
    }
    size_t stations = object_get(&document, 0, "stations");
    size_t count = json_array_size(&document, stations);
    StationName *names = calloc(count, sizeof(*names));
    if (count > 0 && names == NULL) {
        json_free(&document);
        free(body);
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    size_t name_count = 0;
    for (size_t i = 0; i < count; i++) {
        size_t station = json_array_get(&document, stations, i);
        int id;
        if (!json_int(&document, object_get(&document, station, "id"), &id)) {
            continue;
        }
        char *name = json_string(&document, object_get(&document, station, "name"));
        if (name == NULL || name[0] == '\0') {
            free(name);
            continue;
        }
        names[name_count++] = (StationName){.id = id, .name = name};
    }
    json_free(&document);
    free(body);
    if (name_count == 0) {
        free(names);
        set_error(error, error_size,
                  "słownik stacji api PLK nie zawiera nazw stacji");
        return 0;
    }
    client->stations = names;
    client->station_count = name_count;
    client->station_dictionary_loaded = 1;
    return 1;
}

static const char *cached_station_name(const OpenDataClient *client, int id) {
    for (size_t i = 0; i < client->station_count; i++) {
        if (client->stations[i].id == id) {
            return client->stations[i].name;
        }
    }
    return NULL;
}

static int resolve_station_names(OpenDataClient *client,
                                 TrainCandidate *candidates, size_t count,
                                 char *error, size_t error_size) {
    int needs_dictionary = 0;
    for (size_t i = 0; i < count && !needs_dictionary; i++) {
        for (size_t j = 0; j < candidates[i].stop_count; j++) {
            if (has_fallback_station_name(&candidates[i].stops[j])) {
                needs_dictionary = 1;
                break;
            }
        }
    }
    if (!needs_dictionary) {
        return 1;
    }
    if (!load_station_dictionary(client, error, error_size)) {
        return 0;
    }
    for (size_t i = 0; i < count; i++) {
        TrainCandidate *candidate = &candidates[i];
        for (size_t j = 0; j < candidate->stop_count; j++) {
            PlannedStop *stop = &candidate->stops[j];
            if (!has_fallback_station_name(stop)) {
                continue;
            }
            const char *name = cached_station_name(client, stop->station_id);
            if (name == NULL) {
                snprintf(error, error_size,
                         "brak nazwy stacji %d w słowniku api PLK", stop->station_id);
                return 0;
            }
            char *copy = duplicate_string(name);
            if (copy == NULL) {
                set_error(error, error_size, "brak pamięci");
                return 0;
            }
            free(stop->station);
            stop->station = copy;
        }
        free(candidate->from);
        free(candidate->to);
        candidate->from = duplicate_string(candidate->stops[0].station);
        candidate->to =
            duplicate_string(candidate->stops[candidate->stop_count - 1].station);
        if (candidate->from == NULL || candidate->to == NULL) {
            set_error(error, error_size, "brak pamięci");
            return 0;
        }
    }
    return 1;
}

static char *route_number(const JsonDocument *document, size_t route,
                          const char *query) {
    const char *fields[][2] = {
        {"nationalNumber", "nn"},
        {"internationalArrivalNumber", "ian"},
        {"internationalDepartureNumber", "idn"},
    };
    char *prefix_match = NULL;
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        char *number =
            json_string_any(document, route, fields[i][0], fields[i][1]);
        if (number == NULL) {
            continue;
        }
        if (strcmp(number, query) == 0) {
            free(prefix_match);
            return number;
        }
        if (prefix_match == NULL && strncmp(number, query, strlen(query)) == 0) {
            prefix_match = number;
        } else {
            free(number);
        }
    }
    return prefix_match;
}

static int date_is_operating(const JsonDocument *document, size_t route,
                             const char *date) {
    size_t dates = object_get_any(document, route, "operatingDates", "od");
    if (dates == JSON_NONE) {
        return 1;
    }
    return operating_date_matches(document, dates, date);
}

static int append_candidate(TrainCandidate **candidates, size_t *count,
                            TrainCandidate *candidate) {
    if (*count == SIZE_MAX / sizeof(**candidates)) {
        return 0;
    }
    TrainCandidate *resized =
        realloc(*candidates, (*count + 1) * sizeof(**candidates));
    if (resized == NULL) {
        return 0;
    }
    *candidates = resized;
    resized[*count] = *candidate;
    (*count)++;
    memset(candidate, 0, sizeof(*candidate));
    return 1;
}

static int candidate_seen(const TrainCandidate *candidates, size_t count,
                          int schedule_id, int order_id, const char *date) {
    for (size_t i = 0; i < count; i++) {
        if (candidates[i].schedule_id == schedule_id &&
            candidates[i].order_id == order_id &&
            strcmp(candidates[i].operating_date, date) == 0) {
            return 1;
        }
    }
    return 0;
}

int open_data_init(OpenDataClient *client, char *error, size_t error_size) {
    memset(client, 0, sizeof(*client));
    const char *key = getenv("SOLARI_API_KEY");
    if (key == NULL || key[0] == '\0') {
        set_error(error, error_size,
                  "brak klucza api. skonfiguruj go w ~/.config/solari/api-key lub ustaw SOLARI_API_KEY");
        return 0;
    }
    for (const char *character = key; *character != '\0'; character++) {
        if (*character == '\r' || *character == '\n') {
            set_error(error, error_size, "klucz api zawiera nieprawidłowe znaki");
            return 0;
        }
    }
    client->api_key = duplicate_string(key);
    if (client->api_key == NULL) {
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    CURLcode result = curl_global_init(CURL_GLOBAL_DEFAULT);
    if (result != CURLE_OK) {
        free(client->api_key);
        client->api_key = NULL;
        snprintf(error, error_size, "nie można uruchomić libcurl: %s",
                 curl_easy_strerror(result));
        return 0;
    }
    client->http_handle = curl_easy_init();
    if (client->http_handle == NULL) {
        curl_global_cleanup();
        free(client->api_key);
        client->api_key = NULL;
        set_error(error, error_size, "nie można utworzyć klienta http");
        return 0;
    }
    return 1;
}

void open_data_destroy(OpenDataClient *client) {
    if (client->http_handle != NULL) {
        curl_easy_cleanup(client->http_handle);
        client->http_handle = NULL;
    }
    free(client->api_key);
    client->api_key = NULL;
    for (size_t i = 0; i < client->station_count; i++) {
        free(client->stations[i].name);
    }
    free(client->stations);
    client->stations = NULL;
    client->station_count = 0;
    curl_global_cleanup();
}

static int build_candidate(const JsonDocument *document, size_t route,
                           size_t dictionaries, const char *query,
                           const char *date, TrainCandidate *candidate,
                           char *error, size_t error_size) {
    memset(candidate, 0, sizeof(*candidate));
    char *number = route_number(document, route, query);
    if (number == NULL) {
        return 0;
    }
    size_t stations = object_get_any(document, route, "stations", "st");
    size_t station_count = json_array_size(document, stations);
    if (station_count == 0) {
        free(number);
        return 0;
    }
    candidate->number = number;
    candidate->carrier = string_or_empty(document, route, "cc");
    candidate->schedule_id = integer_any(document, route, "scheduleId", "sid", 0);
    candidate->order_id = integer_any(document, route, "orderId", "oid", 0);
    candidate->train_order_id =
        integer_any(document, route, "trainOrderId", "toid", candidate->order_id);
    candidate->stop_count = station_count;
    snprintf(candidate->operating_date, sizeof(candidate->operating_date), "%s", date);
    candidate->stops = calloc(station_count, sizeof(*candidate->stops));
    if (candidate->carrier == NULL || candidate->stops == NULL) {
        set_error(error, error_size, "brak pamięci");
        free_candidate(candidate);
        return -1;
    }
    for (size_t j = 0; j < station_count; j++) {
        size_t item = json_array_get(document, stations, j);
        PlannedStop *stop = &candidate->stops[j];
        stop->station_id = integer_any(document, item, "stationId", "id", 0);
        stop->order_number =
            integer_any(document, item, "orderNumber", "ord", (int)j);
        stop->station = station_name(document, dictionaries, stop->station_id);
        char *arrival_value = json_string_any(document, item, "arrivalTime", "atm");
        char *departure_value = json_string_any(document, item, "departureTime", "dtm");
        stop->arrival = format_clock(arrival_value);
        stop->departure = format_clock(departure_value);
        free(arrival_value);
        free(departure_value);
        int value;
        size_t arrival_day = object_get_any(document, item, "arrivalDay", "ady");
        stop->has_arrival_day = json_int(document, arrival_day, &value);
        stop->arrival_day = stop->has_arrival_day ? value : 0;
        size_t departure_day = object_get_any(document, item, "departureDay", "ddy");
        stop->has_departure_day = json_int(document, departure_day, &value);
        stop->departure_day = stop->has_departure_day ? value : 0;
        read_platform_values(document, item, date, stop);
        if (stop->station == NULL) {
            set_error(error, error_size, "brak pamięci");
            free_candidate(candidate);
            return -1;
        }
    }
    qsort(candidate->stops, candidate->stop_count, sizeof(*candidate->stops),
          stop_compare);
    candidate->from = duplicate_string(candidate->stops[0].station);
    candidate->to =
        duplicate_string(candidate->stops[candidate->stop_count - 1].station);
    candidate->departure = duplicate_string(
        candidate->stops[0].departure != NULL ? candidate->stops[0].departure
                                              : candidate->stops[0].arrival);
    candidate->arrival = duplicate_string(
        candidate->stops[candidate->stop_count - 1].arrival != NULL
            ? candidate->stops[candidate->stop_count - 1].arrival
            : candidate->stops[candidate->stop_count - 1].departure);
    if (candidate->from == NULL || candidate->to == NULL ||
        ((candidate->stops[0].departure != NULL ||
          candidate->stops[0].arrival != NULL) &&
         candidate->departure == NULL) ||
        ((candidate->stops[candidate->stop_count - 1].arrival != NULL ||
          candidate->stops[candidate->stop_count - 1].departure != NULL) &&
         candidate->arrival == NULL)) {
        set_error(error, error_size, "brak pamięci");
        free_candidate(candidate);
        return -1;
    }
    return 1;
}

int open_data_search(OpenDataClient *client, const char *query, const char *date,
                     TrainCandidate **candidates, size_t *count,
                     char *error, size_t error_size) {
    *candidates = NULL;
    *count = 0;
    char url[512];
    snprintf(url, sizeof(url),
             API_URL "/schedules/shortened?dateFrom=%s&dateTo=%s&fullRoute=true&dictionaries=true",
             date, date);
    char *body;
    if (!request(client, url, &body, error, error_size)) {
        return 0;
    }
    JsonDocument document;
    if (!json_parse(&document, body, error, error_size)) {
        free(body);
        return 0;
    }
    size_t routes = object_get_any(&document, 0, "routes", "rt");
    size_t dictionaries = object_get_any(&document, 0, "dictionaries", "dc");
    for (size_t i = 0; i < json_array_size(&document, routes); i++) {
        size_t route = json_array_get(&document, routes, i);
        if (!date_is_operating(&document, route, date)) {
            continue;
        }
        int schedule_id = integer_any(&document, route, "scheduleId", "sid", 0);
        int order_id = integer_any(&document, route, "orderId", "oid", 0);
        if (candidate_seen(*candidates, *count, schedule_id, order_id, date)) {
            continue;
        }
        TrainCandidate candidate;
        int built = build_candidate(&document, route, dictionaries, query, date,
                                    &candidate, error, error_size);
        if (built < 0 ||
            (built > 0 && !append_candidate(candidates, count, &candidate))) {
            free_candidate(&candidate);
            json_free(&document);
            free(body);
            open_data_free_candidates(*candidates, *count);
            *candidates = NULL;
            *count = 0;
            set_error(error, error_size, "brak pamięci");
            return 0;
        }
        free_candidate(&candidate);
    }
    for (size_t i = 1; i < *count; i++) {
        TrainCandidate value = (*candidates)[i];
        size_t j = i;
        while (j > 0) {
            TrainCandidate *previous = &(*candidates)[j - 1];
            int previous_not_exact = strcmp(previous->number, query) != 0;
            int value_not_exact = strcmp(value.number, query) != 0;
            int compare = previous_not_exact - value_not_exact;
            if (compare == 0) {
                compare = strcmp(previous->departure == NULL ? "" : previous->departure,
                                 value.departure == NULL ? "" : value.departure);
            }
            if (compare <= 0) {
                break;
            }
            (*candidates)[j] = (*candidates)[j - 1];
            j--;
        }
        (*candidates)[j] = value;
    }
    json_free(&document);
    free(body);
    if (!resolve_station_names(client, *candidates, *count, error, error_size)) {
        open_data_free_candidates(*candidates, *count);
        *candidates = NULL;
        *count = 0;
        return 0;
    }
    return 1;
}

static char *join_station_ids(const TrainCandidate *candidate) {
    size_t capacity = candidate->stop_count * 16 + 1;
    char *ids = malloc(capacity);
    if (ids == NULL) {
        return NULL;
    }
    size_t length = 0;
    for (size_t i = 0; i < candidate->stop_count; i++) {
        int written = snprintf(ids + length, capacity - length, "%s%d",
                               i == 0 ? "" : ",", candidate->stops[i].station_id);
        if (written < 0 || (size_t)written >= capacity - length) {
            free(ids);
            return NULL;
        }
        length += (size_t)written;
    }
    return ids;
}

static size_t find_operation(const JsonDocument *document, size_t trains,
                             const TrainCandidate *candidate) {
    for (size_t i = 0; i < json_array_size(document, trains); i++) {
        size_t operation = json_array_get(document, trains, i);
        int schedule_id = integer_or(document, operation, "scheduleId", -1);
        int order_id = integer_or(document, operation, "orderId", -1);
        int train_order_id = integer_or(document, operation, "trainOrderId", -1);
        char *date = json_string(document, object_get(document, operation, "operatingDate"));
        int matches_date = date == NULL || strcmp(date, candidate->operating_date) == 0;
        free(date);
        if (schedule_id == candidate->schedule_id && matches_date &&
            (order_id == candidate->order_id ||
             train_order_id == candidate->train_order_id ||
             order_id == candidate->train_order_id)) {
            return operation;
        }
    }
    return JSON_NONE;
}

static size_t find_live_stop(const JsonDocument *document, size_t stations,
                             const PlannedStop *planned) {
    for (size_t i = 0; i < json_array_size(document, stations); i++) {
        size_t live = json_array_get(document, stations, i);
        if (integer_or(document, live, "stationId", -1) != planned->station_id) {
            continue;
        }
        int sequence;
        if (!json_int(document, object_get(document, live, "plannedSequenceNumber"),
                      &sequence) ||
            sequence == planned->order_number) {
            return live;
        }
    }
    return JSON_NONE;
}

static char *actual_time(const JsonDocument *document, size_t object, const char *key) {
    char *value = json_string(document, object_get(document, object, key));
    if (value == NULL) {
        return NULL;
    }
    char *formatted = format_clock(value);
    free(value);
    return formatted;
}

static int read_datetime(const char *value, struct tm *result) {
    int year, month, day, hour, minute, second;
    if (value == NULL ||
        sscanf(value, "%4d-%2d-%2dT%2d:%2d:%2d", &year, &month, &day, &hour,
               &minute, &second) != 6 ||
        month < 1 || month > 12 || day < 1 || day > 31 || hour > 23 ||
        minute > 59 || second > 60) {
        return 0;
    }
    memset(result, 0, sizeof(*result));
    result->tm_year = year - 1900;
    result->tm_mon = month - 1;
    result->tm_mday = day;
    result->tm_hour = hour;
    result->tm_min = minute;
    result->tm_sec = second;
    result->tm_isdst = -1;
    return 1;
}

static int planned_event_time(const TrainCandidate *candidate,
                              const PlannedStop *stop, int departure, int delay,
                              time_t *result) {
    const char *clock = departure ? stop->departure : stop->arrival;
    int day = departure ? stop->departure_day : stop->arrival_day;
    if (clock == NULL) {
        return 0;
    }
    int year, month, date, hour, minute;
    if (sscanf(candidate->operating_date, "%4d-%2d-%2d", &year, &month, &date) != 3 ||
        sscanf(clock, "%2d:%2d", &hour, &minute) != 2) {
        return 0;
    }
    struct tm event = {0};
    event.tm_year = year - 1900;
    event.tm_mon = month - 1;
    event.tm_mday = date + day;
    event.tm_hour = hour;
    event.tm_min = minute;
    event.tm_isdst = -1;
    time_t timestamp = mktime(&event);
    if (timestamp == (time_t)-1) {
        return 0;
    }
    *result = timestamp + (time_t)delay * 60;
    return 1;
}

static int planned_event(const TrainCandidate *candidate, const PlannedStop *stop,
                         int delay, struct tm *result) {
    time_t event;
    if (!planned_event_time(candidate, stop, stop->departure != NULL, delay,
                            &event)) {
        return 0;
    }
    return localtime_r(&event, result) != NULL;
}

static void date_with_offset(time_t now, int offset, char date[11]) {
    struct tm local;
    localtime_r(&now, &local);
    local.tm_mday += offset;
    local.tm_isdst = -1;
    mktime(&local);
    strftime(date, 11, "%Y-%m-%d", &local);
}

static int route_has_station(const JsonDocument *document, size_t route,
                             int station_id) {
    size_t stations = object_get_any(document, route, "stations", "st");
    for (size_t i = 0; i < json_array_size(document, stations); i++) {
        size_t station = json_array_get(document, stations, i);
        if (integer_any(document, station, "stationId", "id", -1) == station_id) {
            return 1;
        }
    }
    return 0;
}

static int append_station_train(StationTrain **trains, size_t *count,
                                StationTrain *train) {
    if (*count == SIZE_MAX / sizeof(**trains)) {
        return 0;
    }
    StationTrain *resized =
        realloc(*trains, (*count + 1) * sizeof(**trains));
    if (resized == NULL) {
        return 0;
    }
    *trains = resized;
    resized[*count] = *train;
    (*count)++;
    memset(train, 0, sizeof(*train));
    return 1;
}

static int station_train_compare(const void *left, const void *right) {
    const StationTrain *a = left;
    const StationTrain *b = right;
    if (a->is_recent != b->is_recent) {
        return a->is_recent - b->is_recent;
    }
    if (a->event_time == b->event_time) {
        return 0;
    }
    if (a->is_recent) {
        return a->event_time > b->event_time ? -1 : 1;
    }
    return a->event_time < b->event_time ? -1 : 1;
}

StationEventVisibility open_data_station_event_visibility(time_t event_time,
                                                           int is_departure,
                                                           time_t now) {
    if (is_departure && event_time < now && event_time >= now - 60 * 60) {
        return STATION_EVENT_RECENT_DEPARTURE;
    }
    if (event_time >= now && event_time <= now + 6 * 60 * 60) {
        return STATION_EVENT_FUTURE;
    }
    return STATION_EVENT_HIDDEN;
}

int open_data_station_board(OpenDataClient *client, int station_id,
                            StationTrain **trains, size_t *count,
                            char *error, size_t error_size) {
    *trains = NULL;
    *count = 0;
    time_t now = time(NULL);
    char dates[3][11];
    date_with_offset(now, -1, dates[0]);
    date_with_offset(now, 0, dates[1]);
    date_with_offset(now, 1, dates[2]);

    char url[512];
    snprintf(url, sizeof(url),
             API_URL "/schedules/shortened?dateFrom=%s&dateTo=%s&stations=%d&fullRoute=true&dictionaries=true",
             dates[0], dates[2], station_id);
    char *body;
    if (!request(client, url, &body, error, error_size)) {
        return 0;
    }
    JsonDocument schedules;
    if (!json_parse(&schedules, body, error, error_size)) {
        free(body);
        return 0;
    }
    TrainCandidate *candidates = NULL;
    size_t candidate_count = 0;
    size_t routes = object_get_any(&schedules, 0, "routes", "rt");
    size_t dictionaries = object_get_any(&schedules, 0, "dictionaries", "dc");
    for (size_t i = 0; i < json_array_size(&schedules, routes); i++) {
        size_t route = json_array_get(&schedules, routes, i);
        if (!route_has_station(&schedules, route, station_id)) {
            continue;
        }
        size_t operating_dates = object_get_any(&schedules, route,
                                                "operatingDates", "od");
        int has_operating_dates = operating_dates != JSON_NONE;
        for (size_t day = 0; day < 3; day++) {
            if (has_operating_dates
                    ? !operating_date_matches(&schedules, operating_dates, dates[day])
                    : day != 1) {
                continue;
            }
            int schedule_id =
                integer_any(&schedules, route, "scheduleId", "sid", 0);
            int order_id = integer_any(&schedules, route, "orderId", "oid", 0);
            if (candidate_seen(candidates, candidate_count, schedule_id,
                               order_id, dates[day])) {
                continue;
            }
            TrainCandidate candidate;
            int built = build_candidate(&schedules, route, dictionaries, "",
                                        dates[day], &candidate, error, error_size);
            if (built < 0 ||
                (built > 0 &&
                 !append_candidate(&candidates, &candidate_count, &candidate))) {
                free_candidate(&candidate);
                json_free(&schedules);
                free(body);
                open_data_free_candidates(candidates, candidate_count);
                set_error(error, error_size, "brak pamięci");
                return 0;
            }
            free_candidate(&candidate);
        }
    }
    json_free(&schedules);
    free(body);
    if (!resolve_station_names(client, candidates, candidate_count, error,
                               error_size)) {
        open_data_free_candidates(candidates, candidate_count);
        return 0;
    }
    if (candidate_count == 0) {
        return 1;
    }

    snprintf(url, sizeof(url),
             API_URL "/operations?stations=%d&fullRoutes=true&withPlanned=true&pageSize=5000",
             station_id);
    if (!request(client, url, &body, error, error_size)) {
        open_data_free_candidates(candidates, candidate_count);
        return 0;
    }
    JsonDocument operations;
    if (!json_parse(&operations, body, error, error_size)) {
        free(body);
        open_data_free_candidates(candidates, candidate_count);
        return 0;
    }

    size_t operation_list = object_get(&operations, 0, "trains");
    now = time(NULL);
    for (size_t i = 0; i < candidate_count; i++) {
        TrainCandidate *candidate = &candidates[i];
        size_t stop_index = candidate->stop_count;
        for (size_t j = 0; j < candidate->stop_count; j++) {
            if (candidate->stops[j].station_id == station_id) {
                stop_index = j;
                break;
            }
        }
        if (stop_index == candidate->stop_count) {
            continue;
        }
        size_t operation = find_operation(&operations, operation_list, candidate);
        bool train_cancelled = false;
        json_bool(&operations, object_get(&operations, operation, "isCancelled"),
                  &train_cancelled);
        if (train_cancelled) {
            continue;
        }
        size_t live_stations = object_get(&operations, operation, "stations");
        size_t live = find_live_stop(&operations, live_stations,
                                     &candidate->stops[stop_index]);
        bool cancelled = false;
        json_bool(&operations, object_get(&operations, live, "isCancelled"),
                  &cancelled);
        if (cancelled) {
            continue;
        }
        PlannedStop *planned = &candidate->stops[stop_index];
        int is_departure = planned->departure != NULL;
        const char *actual_key =
            is_departure ? "actualDeparture" : "actualArrival";
        const char *delay_key =
            is_departure ? "departureDelayMinutes" : "arrivalDelayMinutes";
        char *actual = json_string(&operations, object_get(&operations, live, actual_key));
        struct tm actual_tm;
        time_t event_time = 0;
        int has_actual = actual != NULL && read_datetime(actual, &actual_tm);
        free(actual);
        if (has_actual) {
            event_time = mktime(&actual_tm);
        }
        int delay = 0;
        int has_delay = json_int(&operations,
                                 object_get(&operations, live, delay_key), &delay);
        if (!has_actual &&
            !planned_event_time(candidate, planned, is_departure,
                                has_delay ? delay : 0, &event_time)) {
            continue;
        }
        StationEventVisibility visibility =
            open_data_station_event_visibility(event_time, is_departure, now);
        if (visibility == STATION_EVENT_HIDDEN) {
            continue;
        }
        StationTrain train = {
            .candidate = *candidate,
            .station_stop_index = stop_index,
            .event_time = event_time,
            .delay_minutes = delay,
            .has_delay = has_delay,
            .is_departure = is_departure,
            .is_recent = visibility == STATION_EVENT_RECENT_DEPARTURE,
            .is_estimated = !has_actual,
        };
        memset(candidate, 0, sizeof(*candidate));
        if (!append_station_train(trains, count, &train)) {
            free_candidate(&train.candidate);
            json_free(&operations);
            free(body);
            open_data_free_candidates(candidates, candidate_count);
            open_data_free_station_trains(*trains, *count);
            *trains = NULL;
            *count = 0;
            set_error(error, error_size, "brak pamięci");
            return 0;
        }
    }
    if (*count > 1) {
        qsort(*trains, *count, sizeof(**trains), station_train_compare);
    }
    json_free(&operations);
    free(body);
    open_data_free_candidates(candidates, candidate_count);
    return 1;
}

static char *stop_status(const TrainCandidate *candidate, const PlannedStop *planned,
                         const JsonDocument *document, size_t live) {
    bool cancelled = false;
    json_bool(document, object_get(document, live, "isCancelled"), &cancelled);
    if (cancelled) {
        return duplicate_string("odwołany");
    }
    int delay = integer_or(document, live, "departureDelayMinutes",
                           integer_or(document, live, "arrivalDelayMinutes", 0));
    struct tm event;
    int has_event = 0;
    char *actual = json_string(document, object_get(document, live, "actualDeparture"));
    if (actual == NULL) {
        actual = json_string(document, object_get(document, live, "actualArrival"));
    }
    if (actual != NULL) {
        has_event = read_datetime(actual, &event);
        free(actual);
    }
    if (!has_event) {
        has_event = planned_event(candidate, planned, delay, &event);
    }
    if (!has_event) {
        return duplicate_string("brak danych");
    }
    time_t event_time = mktime(&event);
    time_t now = time(NULL);
    double seconds = difftime(event_time, now);
    return duplicate_string(seconds >= -120 && seconds <= 120
                                ? "teraz"
                                : seconds < 0 ? "minął" : "nadjedzie");
}

static int copy_platforms(TrainStop *result, const PlannedStop *planned) {
    result->arrival_platform = duplicate_string(planned->arrival_platform);
    result->arrival_track = duplicate_string(planned->arrival_track);
    result->departure_platform = duplicate_string(planned->departure_platform);
    result->departure_track = duplicate_string(planned->departure_track);
    return (result->arrival_platform != NULL || planned->arrival_platform == NULL) &&
           (result->arrival_track != NULL || planned->arrival_track == NULL) &&
           (result->departure_platform != NULL || planned->departure_platform == NULL) &&
           (result->departure_track != NULL || planned->departure_track == NULL);
}

static int create_train_stop(TrainStop *result, const TrainCandidate *candidate,
                             const PlannedStop *planned,
                             const JsonDocument *document, size_t live) {
    result->station = duplicate_string(planned->station);
    result->station_id = planned->station_id;
    int platforms_copied = copy_platforms(result, planned);
    result->arrival = actual_time(document, live, "actualArrival");
    result->departure = actual_time(document, live, "actualDeparture");
    if (result->arrival == NULL) {
        result->arrival = duplicate_string(planned->arrival);
    }
    if (result->departure == NULL) {
        result->departure = duplicate_string(planned->departure);
    }
    int delay;
    if (json_int(document, object_get(document, live, "departureDelayMinutes"), &delay) ||
        json_int(document, object_get(document, live, "arrivalDelayMinutes"), &delay)) {
        char text[48];
        snprintf(text, sizeof(text), "%+d min", delay);
        result->delay = duplicate_string(text);
    }
    result->status = stop_status(candidate, planned, document, live);
    return result->station != NULL && result->status != NULL && platforms_copied &&
           (result->arrival != NULL || planned->arrival == NULL) &&
           (result->departure != NULL || planned->departure == NULL) &&
           (result->delay != NULL ||
            (!json_int(document, object_get(document, live, "departureDelayMinutes"), &delay) &&
             !json_int(document, object_get(document, live, "arrivalDelayMinutes"), &delay)));
}

static int create_planned_stop(TrainStop *result, const TrainCandidate *candidate,
                               const PlannedStop *planned) {
    result->station = duplicate_string(planned->station);
    result->station_id = planned->station_id;
    int platforms_copied = copy_platforms(result, planned);
    result->arrival = duplicate_string(planned->arrival);
    result->departure = duplicate_string(planned->departure);
    result->status = duplicate_string("brak danych");
    struct tm event;
    if (planned_event(candidate, planned, 0, &event)) {
        time_t event_time = mktime(&event);
        double seconds = difftime(event_time, time(NULL));
        free(result->status);
        result->status = duplicate_string(seconds >= -120 && seconds <= 120
                                              ? "teraz"
                                              : seconds < 0 ? "minął" : "nadjedzie");
    }
    return result->station != NULL && result->status != NULL && platforms_copied &&
           (result->arrival != NULL || planned->arrival == NULL) &&
           (result->departure != NULL || planned->departure == NULL);
}

void open_data_free_details(TrainDetails *details) {
    free(details->number);
    free(details->from);
    free(details->to);
    for (size_t i = 0; details->stops != NULL && i < details->stop_count; i++) {
        free(details->stops[i].station);
        free(details->stops[i].arrival);
        free(details->stops[i].departure);
        free(details->stops[i].delay);
        free(details->stops[i].status);
        free(details->stops[i].arrival_platform);
        free(details->stops[i].arrival_track);
        free(details->stops[i].departure_platform);
        free(details->stops[i].departure_track);
    }
    free(details->stops);
    memset(details, 0, sizeof(*details));
}

int open_data_details(OpenDataClient *client, const TrainCandidate *candidate,
                      TrainDetails *details, char *error, size_t error_size) {
    memset(details, 0, sizeof(*details));
    char *stations = join_station_ids(candidate);
    if (stations == NULL) {
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    size_t url_size = strlen(API_URL) + strlen(stations) + 96;
    char *url = malloc(url_size);
    if (url == NULL) {
        free(stations);
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    snprintf(url, url_size,
             API_URL "/operations?stations=%s&fullRoutes=true&withPlanned=true&pageSize=5000",
             stations);
    free(stations);
    char *body;
    if (!request(client, url, &body, error, error_size)) {
        free(url);
        return 0;
    }
    free(url);
    JsonDocument document;
    if (!json_parse(&document, body, error, error_size)) {
        free(body);
        return 0;
    }
    size_t trains = object_get(&document, 0, "trains");
    size_t operation = find_operation(&document, trains, candidate);
    size_t live_stations = object_get(&document, operation, "stations");
    details->number = duplicate_string(candidate->number);
    details->from = duplicate_string(candidate->from);
    details->to = duplicate_string(candidate->to);
    details->stop_count = candidate->stop_count;
    details->stops = calloc(details->stop_count, sizeof(*details->stops));
    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    strftime(details->refreshed_at, sizeof(details->refreshed_at), "%H:%M:%S", &local);
    if (details->number == NULL || details->from == NULL || details->to == NULL ||
        details->stops == NULL) {
        json_free(&document);
        free(body);
        open_data_free_details(details);
        set_error(error, error_size, "brak pamięci");
        return 0;
    }
    for (size_t i = 0; i < candidate->stop_count; i++) {
        size_t live = find_live_stop(&document, live_stations, &candidate->stops[i]);
        int success = operation == JSON_NONE
                          ? create_planned_stop(&details->stops[i], candidate,
                                                &candidate->stops[i])
                          : live == JSON_NONE
                                ? create_planned_stop(&details->stops[i], candidate,
                                                      &candidate->stops[i])
                                : create_train_stop(&details->stops[i], candidate,
                                                    &candidate->stops[i], &document, live);
        if (!success) {
            json_free(&document);
            free(body);
            open_data_free_details(details);
            set_error(error, error_size, "brak pamięci");
            return 0;
        }
    }
    json_free(&document);
    free(body);
    return 1;
}
