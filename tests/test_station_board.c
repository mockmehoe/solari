#include "../src/open_data.h"

#include <assert.h>

int main(void) {
    const time_t now = (time_t)1700000000;
    assert(open_data_station_event_visibility(now + 1, 1, now) ==
           STATION_EVENT_FUTURE);
    assert(open_data_station_event_visibility(now + 6 * 60 * 60, 1, now) ==
           STATION_EVENT_FUTURE);
    assert(open_data_station_event_visibility(now + 6 * 60 * 60 + 1, 1, now) ==
           STATION_EVENT_HIDDEN);
    assert(open_data_station_event_visibility(now - 60 * 60, 1, now) ==
           STATION_EVENT_RECENT_DEPARTURE);
    assert(open_data_station_event_visibility(now - 60 * 60 - 1, 1, now) ==
           STATION_EVENT_HIDDEN);
    assert(open_data_station_event_visibility(now - 1, 0, now) ==
           STATION_EVENT_HIDDEN);
    return 0;
}
