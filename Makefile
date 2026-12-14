CC = clang
CFLAGS ?= -O2 -Wall -Wextra -Wpedantic
CPPFLAGS ?= -Isrc
THREAD_FLAGS ?= -pthread
LDLIBS ?= -lcurl

SOURCES = src/main.c src/open_data.c src/json.c
OBJECTS = $(SOURCES:.c=.o)

.PHONY: all clean test

all: solari

solari: $(OBJECTS)
	$(CC) $(LDFLAGS) $(THREAD_FLAGS) -o $@ $(OBJECTS) $(LDLIBS)

src/%.o: src/%.c
	$(CC) $(CPPFLAGS) $(CFLAGS) $(THREAD_FLAGS) -std=c11 -c -o $@ $<

test: tests/test_json tests/test_station_board
	./tests/test_json
	./tests/test_station_board

tests/test_json: tests/test_json.c src/json.c src/json.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -o $@ tests/test_json.c src/json.c

tests/test_station_board: tests/test_station_board.c src/open_data.c src/open_data.h src/json.c src/json.h
	$(CC) $(CPPFLAGS) $(CFLAGS) -std=c11 -o $@ tests/test_station_board.c src/open_data.c src/json.c $(LDLIBS)

clean:
	rm -f $(OBJECTS) solari tests/test_json tests/test_station_board
