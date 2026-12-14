#ifndef SOLARI_OPEN_DATA_H
#define SOLARI_OPEN_DATA_H

#include <stddef.h>
#include <stdatomic.h>
#include <time.h>

typedef struct {
    int station_id;
    int order_number;
    char *station;
    char *arrival;
    char *departure;
    char *arrival_platform;
    char *arrival_track;
    char *departure_platform;
    char *departure_track;
    int arrival_day;
    int departure_day;
    int has_arrival_day;
    int has_departure_day;
} PlannedStop;

typedef struct {
    char *number;
    char *carrier;
    char *from;
    char *to;
    char *departure;
    char *arrival;
    int schedule_id;
    int order_id;
    int train_order_id;
    char operating_date[11];
    PlannedStop *stops;
    size_t stop_count;
} TrainCandidate;

typedef struct {
    char *station;
    int station_id;
    char *arrival;
    char *departure;
    char *delay;
    char *status;
    char *arrival_platform;
    char *arrival_track;
    char *departure_platform;
    char *departure_track;
} TrainStop;

typedef struct {
    char *number;
    char *from;
    char *to;
    TrainStop *stops;
    size_t stop_count;
    char refreshed_at[9];
} TrainDetails;

typedef struct {
    TrainCandidate candidate;
    size_t station_stop_index;
    time_t event_time;
    int delay_minutes;
    int has_delay;
    int is_departure;
    int is_recent;
    int is_estimated;
} StationTrain;

typedef enum {
    STATION_EVENT_HIDDEN,
    STATION_EVENT_FUTURE,
    STATION_EVENT_RECENT_DEPARTURE
} StationEventVisibility;

typedef struct {
    int id;
    char *name;
} StationName;

typedef struct {
    char *api_key;
    StationName *stations;
    size_t station_count;
    int station_dictionary_loaded;
    void *http_handle;
    atomic_bool *cancel_requested;
} OpenDataClient;

int open_data_init(OpenDataClient *client, char *error, size_t error_size);
void open_data_destroy(OpenDataClient *client);
int open_data_search(OpenDataClient *client, const char *query, const char *date,
                     TrainCandidate **candidates, size_t *count,
                     char *error, size_t error_size);
int open_data_details(OpenDataClient *client, const TrainCandidate *candidate,
                      TrainDetails *details, char *error, size_t error_size);
int open_data_station_board(OpenDataClient *client, int station_id,
                            StationTrain **trains, size_t *count,
                            char *error, size_t error_size);
StationEventVisibility open_data_station_event_visibility(time_t event_time,
                                                           int is_departure,
                                                           time_t now);
void open_data_free_candidates(TrainCandidate *candidates, size_t count);
void open_data_free_station_trains(StationTrain *trains, size_t count);
void open_data_free_details(TrainDetails *details);

#endif
