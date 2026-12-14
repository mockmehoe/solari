#define _XOPEN_SOURCE 700
#define _DARWIN_C_SOURCE

#include "open_data.h"

#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

typedef enum {
    SCREEN_SEARCH,
    SCREEN_CANDIDATES,
    SCREEN_DETAILS,
    SCREEN_STATION_BOARD
} Screen;

typedef enum {
    STYLE_NONE,
    STYLE_BOLD,
    STYLE_LAVENDER,
    STYLE_RED,
    STYLE_GREEN,
    STYLE_DIM,
    STYLE_DEFAULT,
    STYLE_SELECTED
} TextStyle;

typedef struct NavigationFrame {
    Screen screen;
    TrainDetails details;
    int has_details;
    size_t selected;
    size_t candidate_index;
    StationTrain *station_trains;
    size_t station_train_count;
    int station_board_recent;
    int station_id;
    char station_name[256];
    const TrainCandidate *current_route;
    struct NavigationFrame *previous;
} NavigationFrame;

typedef enum {
    API_JOB_NONE,
    API_JOB_SEARCH,
    API_JOB_OPEN_CANDIDATE,
    API_JOB_OPEN_STATION_BOARD,
    API_JOB_OPEN_STATION_TRAIN,
    API_JOB_REFRESH_DETAILS,
    API_JOB_REFRESH_STATION_BOARD
} ApiJobKind;

typedef struct {
    pthread_t thread;
    atomic_bool complete;
    atomic_bool cancel;
    int active;
    ApiJobKind kind;
    OpenDataClient *client;
    const TrainCandidate *candidate;
    int station_id;
    char query[64];
    char date[11];
    char station_name[256];
    int success;
    TrainCandidate *candidates;
    size_t candidate_count;
    TrainDetails details;
    StationTrain *station_trains;
    size_t station_train_count;
    char error[512];
} ApiJob;

typedef struct {
    OpenDataClient api;
    Screen screen;
    char query[64];
    size_t requested_candidate;
    TrainCandidate *candidates;
    size_t candidate_count;
    size_t selected;
    size_t candidate_index;
    TrainDetails details;
    int has_details;
    StationTrain *station_trains;
    size_t station_train_count;
    int station_board_recent;
    int station_id;
    char station_name[256];
    const TrainCandidate *current_route;
    NavigationFrame *history;
    NavigationFrame *forward_history;
    ApiJob job;
    int loading;
    unsigned int loading_phase;
    char message[512];
} App;

enum {
    KEY_UP = 1000,
    KEY_DOWN,
    KEY_LEFT,
    KEY_RIGHT,
    KEY_TAB,
    KEY_TICK,
    KEY_ENTER,
    KEY_ESCAPE,
    KEY_BACKSPACE,
    KEY_INTERRUPTED
};

static int use_color;
static int terminal_active;
static int loading_active;
static volatile sig_atomic_t caught_signal;
static struct termios saved_terminal;
static struct sigaction saved_sigint;
static struct sigaction saved_sigterm;
static const int logo_colors[] = {
    183, 177, 171, 165, 135, 129, 93, 57, 54, 57, 93, 129, 135, 165, 171, 177, 183,
};
static size_t logo_phase;

static void terminal_size(int *rows, int *columns);

static int text_width(const char *text) {
    mbstate_t state = {0};
    int width = 0;
    size_t remaining = strlen(text);
    while (remaining > 0) {
        wchar_t character;
        size_t length = mbrtowc(&character, text, remaining, &state);
        if (length == (size_t)-1 || length == (size_t)-2 || length == 0) {
            memset(&state, 0, sizeof(state));
            width++;
            text++;
            remaining--;
            continue;
        }
        int character_width = wcwidth(character);
        width += character_width < 0 ? 1 : character_width;
        text += length;
        remaining -= length;
    }
    return width;
}

static int fitted_width(const char *text, int columns) {
    if (columns <= 0) {
        return 0;
    }
    int width = text_width(text);
    return width < columns ? width : columns;
}

static void print_fitted_text(const char *text, int columns) {
    if (columns <= 0) {
        return;
    }
    int width = text_width(text);
    if (width <= columns) {
        fputs(text, stdout);
        return;
    }

    int remaining_width = columns - 1;
    mbstate_t state = {0};
    size_t remaining = strlen(text);
    while (remaining > 0) {
        wchar_t character;
        size_t length = mbrtowc(&character, text, remaining, &state);
        if (length == (size_t)-1 || length == (size_t)-2 || length == 0) {
            memset(&state, 0, sizeof(state));
            if (remaining_width <= 0) {
                break;
            }
            fputc((unsigned char)*text, stdout);
            text++;
            remaining--;
            remaining_width--;
            continue;
        }
        int character_width = wcwidth(character);
        character_width = character_width < 0 ? 1 : character_width;
        if (character_width > remaining_width) {
            break;
        }
        fwrite(text, 1, length, stdout);
        remaining_width -= character_width;
        text += length;
        remaining -= length;
    }
    fputs("…", stdout);
}

static const char *style_code(TextStyle style) {
    switch (style) {
    case STYLE_BOLD: return "\033[1;38;5;183m";
    case STYLE_LAVENDER: return "\033[1;38;5;183m";
    case STYLE_RED: return "\033[1;31m";
    case STYLE_GREEN: return "\033[1;32m";
    case STYLE_DIM: return "\033[38;5;141m";
    case STYLE_DEFAULT: return "\033[39m";
    case STYLE_SELECTED: return "\033[1;30;48;5;183m";
    case STYLE_NONE: return "";
    }
    return "";
}

static void print_gradient(const char *text) {
    size_t length = strlen(text);
    if (!use_color || length == 0) {
        fputs(text, stdout);
        return;
    }
    size_t color_count = sizeof(logo_colors) / sizeof(logo_colors[0]);
    for (size_t i = 0; i < length; i++) {
        size_t color = (i + logo_phase) % color_count;
        printf("\033[3;38;5;%dm%c", logo_colors[color], text[i]);
    }
    fputs("\033[0m", stdout);
}

static void print_logo(void) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    if (columns < 27) {
        print_fitted_text("solari", columns);
        return;
    }
    print_gradient("solari");
    fputs("  ·  ", stdout);
    if (use_color) {
        fputs(style_code(STYLE_DEFAULT), stdout);
    }
    fputs("otwarte dane PLK", stdout);
    if (use_color) {
        fputs("\033[0m", stdout);
    }
}

static void animate_logo(void) {
    if (!use_color) {
        return;
    }
    size_t color_count = sizeof(logo_colors) / sizeof(logo_colors[0]);
    logo_phase = (logo_phase + 1) % color_count;
    fputs("\033[1;1H", stdout);
    print_logo();
    fputs("\033[K", stdout);
    fflush(stdout);
}

static void print_styled_fitted(const char *text, TextStyle style, int columns) {
    if (use_color && style != STYLE_NONE) {
        fputs(style_code(style), stdout);
    }
    print_fitted_text(text, columns);
    if (use_color && style != STYLE_NONE) {
        fputs("\033[0m", stdout);
    }
}

static void set_message(App *app, const char *message) {
    snprintf(app->message, sizeof(app->message), "%s", message == NULL ? "" : message);
}

static void record_signal(int signal_number) {
    caught_signal = signal_number;
}

static void set_error_text(char *error, size_t size, const char *message) {
    if (size > 0) {
        snprintf(error, size, "%s", message);
    }
}

static int home_path(char *path, size_t size, const char *home,
                     const char *relative, char *error, size_t error_size) {
    int written = snprintf(path, size, "%s/%s", home, relative);
    if (written < 0 || (size_t)written >= size) {
        set_error_text(error, error_size, "ścieżka konfiguracji jest za długa");
        return 0;
    }
    return 1;
}

static int ensure_directory(const char *path, mode_t mode,
                           char *error, size_t error_size) {
    if (mkdir(path, mode) != 0 && errno != EEXIST) {
        snprintf(error, error_size, "nie można utworzyć katalogu %s: %s",
                 path, strerror(errno));
        return 0;
    }
    struct stat status;
    if (stat(path, &status) != 0 || !S_ISDIR(status.st_mode)) {
        snprintf(error, error_size, "%s nie jest katalogiem", path);
        return 0;
    }
    return 1;
}

static int read_saved_api_key(const char *path, char **key,
                              char *error, size_t error_size) {
    *key = NULL;
    int descriptor = open(path, O_RDONLY | O_NOFOLLOW);
    if (descriptor < 0) {
        if (errno == ENOENT) {
            return 1;
        }
        snprintf(error, error_size, "nie można odczytać klucza z %s: %s",
                 path, strerror(errno));
        return 0;
    }
    struct stat status;
    if (fstat(descriptor, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != geteuid() || (status.st_mode & 077) != 0) {
        close(descriptor);
        set_error_text(error, error_size,
                       "zapisany klucz musi być prywatnym plikiem użytkownika");
        return 0;
    }
    FILE *file = fdopen(descriptor, "r");
    if (file == NULL) {
        int saved_errno = errno;
        close(descriptor);
        snprintf(error, error_size, "nie można odczytać klucza: %s",
                 strerror(saved_errno));
        return 0;
    }
    size_t capacity = 0;
    ssize_t length = getline(key, &capacity, file);
    int read_error = ferror(file);
    fclose(file);
    if (length < 0 || read_error) {
        free(*key);
        *key = NULL;
        set_error_text(error, error_size, "nie można odczytać zapisanego klucza api");
        return 0;
    }
    while (length > 0 && ((*key)[length - 1] == '\n' || (*key)[length - 1] == '\r')) {
        (*key)[--length] = '\0';
    }
    if (length == 0 || strchr(*key, '\n') != NULL || strchr(*key, '\r') != NULL) {
        free(*key);
        *key = NULL;
        set_error_text(error, error_size, "zapisany klucz api jest pusty lub nieprawidłowy");
        return 0;
    }
    return 1;
}

static int save_api_key(const char *path, const char *key,
                        char *error, size_t error_size) {
    int descriptor = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW,
                          S_IRUSR | S_IWUSR);
    if (descriptor < 0) {
        snprintf(error, error_size, "nie można zapisać klucza w %s: %s",
                 path, strerror(errno));
        return 0;
    }
    if (fchmod(descriptor, S_IRUSR | S_IWUSR) != 0) {
        snprintf(error, error_size, "nie można zabezpieczyć pliku klucza: %s",
                 strerror(errno));
        close(descriptor);
        return 0;
    }
    size_t remaining = strlen(key);
    const char *cursor = key;
    while (remaining > 0) {
        ssize_t written = write(descriptor, cursor, remaining);
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written <= 0) {
            snprintf(error, error_size, "nie można zapisać klucza: %s",
                     strerror(errno));
            close(descriptor);
            return 0;
        }
        cursor += written;
        remaining -= (size_t)written;
    }
    if (write(descriptor, "\n", 1) != 1 || fsync(descriptor) != 0) {
        snprintf(error, error_size, "nie można zatwierdzić zapisu klucza: %s",
                 strerror(errno));
        close(descriptor);
        return 0;
    }
    if (close(descriptor) != 0) {
        snprintf(error, error_size, "nie można zamknąć pliku klucza: %s",
                 strerror(errno));
        return 0;
    }
    return 1;
}

static int append_startup_line(const char *path, const char *line,
                               char *error, size_t error_size) {
    FILE *file = fopen(path, "a+");
    if (file == NULL) {
        snprintf(error, error_size, "nie można zaktualizować %s: %s",
                 path, strerror(errno));
        return 0;
    }
    if (fseek(file, 0, SEEK_SET) != 0) {
        snprintf(error, error_size, "nie można odczytać %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    char *existing = NULL;
    size_t capacity = 0;
    ssize_t length;
    int already_present = 0;
    while ((length = getline(&existing, &capacity, file)) >= 0) {
        while (length > 0 &&
               (existing[length - 1] == '\n' || existing[length - 1] == '\r')) {
            existing[--length] = '\0';
        }
        if (strcmp(existing, line) == 0) {
            already_present = 1;
            break;
        }
    }
    free(existing);
    if (already_present) {
        fclose(file);
        return 1;
    }
    if (ferror(file) || fseek(file, 0, SEEK_END) != 0) {
        snprintf(error, error_size, "nie można odczytać %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    long end = ftell(file);
    if (end < 0 || (end > 0 && fseek(file, -1, SEEK_END) != 0)) {
        snprintf(error, error_size, "nie można zaktualizować %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    int last = end > 0 ? fgetc(file) : '\n';
    if (end > 0 && last == EOF) {
        snprintf(error, error_size, "nie można odczytać końca pliku %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        snprintf(error, error_size, "nie można zaktualizować %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    if (end > 0 && last != '\n' && fputc('\n', file) == EOF) {
        snprintf(error, error_size, "nie można zaktualizować %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    if (fprintf(file, "%s\n", line) < 0 || fflush(file) != 0) {
        snprintf(error, error_size, "nie można zapisać w %s: %s",
                 path, strerror(errno));
        fclose(file);
        return 0;
    }
    if (fclose(file) != 0) {
        snprintf(error, error_size, "nie można zamknąć %s: %s",
                 path, strerror(errno));
        return 0;
    }
    return 1;
}

static int add_shell_startup_entry(const char *home, const char *relative,
                                   const char *line,
                                   char *error, size_t error_size) {
    char path[4096];
    return home_path(path, sizeof(path), home, relative, error, error_size) &&
           append_startup_line(path, line, error, error_size);
}

static int configure_shell_startup(const char *home,
                                   char *error, size_t error_size) {
    const char *shell = getenv("SHELL");
    const char *name = shell == NULL ? "" : strrchr(shell, '/');
    name = name == NULL ? shell : name + 1;
    const char *sh_line =
        "if [ -r \"$HOME/.config/solari/api-key\" ]; then SOLARI_API_KEY=$(cat \"$HOME/.config/solari/api-key\"); export SOLARI_API_KEY; fi";
    if (strcmp(name, "fish") == 0) {
        char fish_dir[4096];
        char conf_dir[4096];
        char conf_file[4096];
        if (!home_path(fish_dir, sizeof(fish_dir), home, ".config/fish",
                       error, error_size) ||
            !ensure_directory(fish_dir, 0700, error, error_size) ||
            !home_path(conf_dir, sizeof(conf_dir), home, ".config/fish/conf.d",
                       error, error_size) ||
            !ensure_directory(conf_dir, 0700, error, error_size) ||
            !home_path(conf_file, sizeof(conf_file), home,
                       ".config/fish/conf.d/solari.fish", error, error_size)) {
            return 0;
        }
        return append_startup_line(
            conf_file,
            "if test -r \"$HOME/.config/solari/api-key\"; set -gx SOLARI_API_KEY (cat \"$HOME/.config/solari/api-key\"); end",
            error, error_size);
    }

    const char *profiles[3];
    size_t profile_count;
    if (strcmp(name, "zsh") == 0) {
        profiles[0] = ".zprofile";
        profiles[1] = ".zshrc";
        profile_count = 2;
    } else if (strcmp(name, "bash") == 0) {
        profiles[0] = ".profile";
        profiles[1] = ".bash_profile";
        profiles[2] = ".bashrc";
        profile_count = 3;
    } else if (strcmp(name, "ash") == 0) {
        profiles[0] = ".profile";
        profiles[1] = ".ashrc";
        profile_count = 2;
    } else {
        profiles[0] = ".profile";
        profile_count = 1;
    }
    for (size_t i = 0; i < profile_count; i++) {
        if (!add_shell_startup_entry(home, profiles[i], sh_line,
                                     error, error_size)) {
            return 0;
        }
    }
    return 1;
}

static char *prompt_api_key(char *error, size_t error_size) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    const char *prompt =
        columns < 48 ? "wklej klucz api: "
                     : "klucz api PLK nie jest ustawiony. wklej go, aby zapisać na stałe: ";
    print_fitted_text(prompt, columns);
    fflush(stdout);
    struct termios original;
    if (tcgetattr(STDIN_FILENO, &original) != 0) {
        snprintf(error, error_size, "nie można ustawić bezpiecznego odczytu klucza: %s",
                 strerror(errno));
        return NULL;
    }
    struct sigaction action = {0};
    struct sigaction previous_int;
    struct sigaction previous_term;
    action.sa_handler = record_signal;
    sigemptyset(&action.sa_mask);
    caught_signal = 0;
    if (sigaction(SIGINT, &action, &previous_int) != 0) {
        snprintf(error, error_size, "nie można obsłużyć SIGINT: %s", strerror(errno));
        return NULL;
    }
    if (sigaction(SIGTERM, &action, &previous_term) != 0) {
        int saved_errno = errno;
        sigaction(SIGINT, &previous_int, NULL);
        snprintf(error, error_size, "nie można obsłużyć SIGTERM: %s",
                 strerror(saved_errno));
        return NULL;
    }
    struct termios hidden = original;
    hidden.c_lflag &= (tcflag_t)~ECHO;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &hidden) != 0) {
        int saved_errno = errno;
        sigaction(SIGINT, &previous_int, NULL);
        sigaction(SIGTERM, &previous_term, NULL);
        snprintf(error, error_size, "nie można ukryć klucza podczas wpisywania: %s",
                 strerror(saved_errno));
        return NULL;
    }
    char *key = NULL;
    size_t capacity = 0;
    ssize_t length = getline(&key, &capacity, stdin);
    int saved_errno = errno;
    int signal_number = caught_signal;
    int terminal_restore_failed =
        tcsetattr(STDIN_FILENO, TCSAFLUSH, &original) != 0;
    sigaction(SIGINT, &previous_int, NULL);
    sigaction(SIGTERM, &previous_term, NULL);
    putchar('\n');
    if (terminal_restore_failed) {
        free(key);
        snprintf(error, error_size, "nie można przywrócić ustawień terminala: %s",
                 strerror(errno));
        return NULL;
    }
    if (signal_number != 0) {
        free(key);
        set_error_text(error, error_size, "przerwano wpisywanie klucza api");
        return NULL;
    }
    if (length < 0) {
        free(key);
        snprintf(error, error_size, "nie można odczytać klucza api: %s",
                 strerror(saved_errno));
        return NULL;
    }
    while (length > 0 && (key[length - 1] == '\n' || key[length - 1] == '\r')) {
        key[--length] = '\0';
    }
    if (length == 0 || strchr(key, '\n') != NULL || strchr(key, '\r') != NULL) {
        free(key);
        set_error_text(error, error_size, "klucz api nie może być pusty ani zawierać nowej linii");
        return NULL;
    }
    return key;
}

static int prepare_api_key(char *error, size_t error_size) {
    const char *current = getenv("SOLARI_API_KEY");
    if (current != NULL && current[0] != '\0') {
        return 1;
    }
    const char *home = getenv("HOME");
    if (home == NULL || home[0] == '\0') {
        set_error_text(error, error_size, "brak zmiennej HOME");
        return 0;
    }
    char config_dir[4096];
    char key_dir[4096];
    char key_path[4096];
    if (!home_path(config_dir, sizeof(config_dir), home, ".config",
                   error, error_size) ||
        !ensure_directory(config_dir, 0700, error, error_size) ||
        !home_path(key_dir, sizeof(key_dir), home, ".config/solari",
                   error, error_size) ||
        !ensure_directory(key_dir, 0700, error, error_size) ||
        chmod(key_dir, 0700) != 0 ||
        !home_path(key_path, sizeof(key_path), home, ".config/solari/api-key",
                   error, error_size)) {
        if (error[0] == '\0') {
            snprintf(error, error_size, "nie można zabezpieczyć katalogu klucza: %s",
                     strerror(errno));
        }
        return 0;
    }
    char *key = NULL;
    if (!read_saved_api_key(key_path, &key, error, error_size)) {
        return 0;
    }
    if (key == NULL) {
        key = prompt_api_key(error, error_size);
        if (key == NULL) {
            return 0;
        }
        if (!save_api_key(key_path, key, error, error_size)) {
            free(key);
            return 0;
        }
    }
    if (setenv("SOLARI_API_KEY", key, 1) != 0) {
        snprintf(error, error_size, "nie można ustawić zmiennej SOLARI_API_KEY: %s",
                 strerror(errno));
        free(key);
        return 0;
    }
    free(key);
    return configure_shell_startup(home, error, error_size);
}

static int terminal_start(void) {
    if (tcgetattr(STDIN_FILENO, &saved_terminal) != 0) {
        perror("nie można odczytać ustawień terminala");
        return 0;
    }
    struct sigaction action = {0};
    action.sa_handler = record_signal;
    sigemptyset(&action.sa_mask);
    caught_signal = 0;
    if (sigaction(SIGINT, &action, &saved_sigint) != 0) {
        perror("nie można obsłużyć SIGINT");
        return 0;
    }
    if (sigaction(SIGTERM, &action, &saved_sigterm) != 0) {
        perror("nie można obsłużyć SIGTERM");
        sigaction(SIGINT, &saved_sigint, NULL);
        return 0;
    }

    struct termios raw = saved_terminal;
    raw.c_lflag &= (tcflag_t)~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw) != 0) {
        perror("nie można ustawić trybu interaktywnego");
        sigaction(SIGINT, &saved_sigint, NULL);
        sigaction(SIGTERM, &saved_sigterm, NULL);
        return 0;
    }
    terminal_active = 1;
    fputs("\033[?25l", stdout);
    return 1;
}

static void terminal_stop(void) {
    if (!terminal_active) {
        return;
    }
    if (tcsetattr(STDIN_FILENO, TCSAFLUSH, &saved_terminal) != 0) {
        perror("nie można przywrócić ustawień terminala");
    }
    sigaction(SIGINT, &saved_sigint, NULL);
    sigaction(SIGTERM, &saved_sigterm, NULL);
    terminal_active = 0;
    fputs("\033[0m\033[?25h\n", stdout);
    fflush(stdout);
}

static int read_byte(unsigned char *byte) {
    while (!caught_signal) {
        ssize_t result = read(STDIN_FILENO, byte, 1);
        if (result == 1) {
            return 1;
        }
        if (result == 0) {
            return 0;
        }
        if (errno != EINTR) {
            return 0;
        }
    }
    return 0;
}

static int read_escape_byte(unsigned char *byte) {
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    int ready;
    do {
        ready = poll(&input, 1, 150);
    } while (ready < 0 && errno == EINTR && !caught_signal);
    if (caught_signal) {
        return KEY_INTERRUPTED;
    }
    if (ready <= 0 || (input.revents & POLLIN) == 0) {
        return KEY_ESCAPE;
    }
    return read_byte(byte) ? 1 : caught_signal ? KEY_INTERRUPTED : KEY_ESCAPE;
}

static int read_key(void) {
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    int ready;
    do {
        ready = poll(&input, 1, use_color || loading_active ? 125 : -1);
    } while (ready < 0 && errno == EINTR && !caught_signal);
    if (caught_signal) {
        return KEY_INTERRUPTED;
    }
    if (ready == 0) {
        return KEY_TICK;
    }
    if (ready < 0) {
        return 'q';
    }
    if ((input.revents & (POLLIN | POLLHUP)) == 0) {
        return KEY_TICK;
    }
    unsigned char byte;
    if (!read_byte(&byte)) {
        return caught_signal ? KEY_INTERRUPTED : 'q';
    }
    if (byte == '\n' || byte == '\r') {
        return KEY_ENTER;
    }
    if (byte == '\t') {
        return KEY_TAB;
    }
    if (byte == 8 || byte == 127) {
        return KEY_BACKSPACE;
    }
    if (byte != '\033') {
        return byte;
    }

    unsigned char sequence[2];
    int result = read_escape_byte(&sequence[0]);
    if (result != 1) {
        return result;
    }
    if (sequence[0] != '[' && sequence[0] != 'O') {
        return KEY_ESCAPE;
    }
    result = read_escape_byte(&sequence[1]);
    if (result != 1) {
        return result == KEY_INTERRUPTED ? KEY_INTERRUPTED : KEY_ESCAPE;
    }
    if (sequence[1] == 'A') {
        return KEY_UP;
    }
    if (sequence[1] == 'B') {
        return KEY_DOWN;
    }
    if (sequence[1] == 'D') {
        return KEY_LEFT;
    }
    if (sequence[1] == 'C') {
        return KEY_RIGHT;
    }
    return KEY_ESCAPE;
}

static void terminal_size(int *rows, int *columns) {
    struct winsize size;
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &size) == 0 &&
        size.ws_row > 0 && size.ws_col > 0) {
        *rows = size.ws_row;
        *columns = size.ws_col;
    } else {
        *rows = 24;
        *columns = 80;
    }
}

static void clear_screen(void) {
    fputs("\033[2J\033[H", stdout);
    print_logo();
    putchar('\n');
}

static void tree_item(const char *prefix, int last, const char *text,
                      TextStyle style) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    int remaining = columns;
    int prefix_width = fitted_width(prefix, remaining);
    print_fitted_text(prefix, remaining);
    remaining -= prefix_width;
    const char *connector = last ? "└── " : "├── ";
    int connector_width = fitted_width(connector, remaining);
    print_fitted_text(connector, remaining);
    remaining -= connector_width;
    print_styled_fitted(text, style, remaining);
    putchar('\n');
}

static void draw_footer(const App *app) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)columns;
    if (app->message[0] != '\0') {
        printf("\033[%d;1H\033[2K", rows > 1 ? rows - 1 : 1);
        char loading_message[sizeof(app->message) + 2];
        const char *message = app->message;
        if (app->loading) {
            static const char spinner[] = "|/-\\";
            snprintf(loading_message, sizeof(loading_message), "%s %c",
                     app->message,
                     spinner[app->loading_phase % (sizeof(spinner) - 1)]);
            message = loading_message;
        }
        print_styled_fitted(message,
                            app->loading ? STYLE_LAVENDER : STYLE_RED,
                            columns);
    }
    printf("\033[%d;1H\033[2K", rows > 0 ? rows : 1);
    const char *footer = app->screen == SCREEN_SEARCH
                             ? "wpisz numer · enter szukaj · q wyjście"
                         : app->screen == SCREEN_CANDIDATES
                             ? "wybierz kurs · enter szczegóły · esc wstecz · n nowy numer · q wyjście"
                         : app->screen == SCREEN_STATION_BOARD
                             ? "tab sekcja · wybierz pociąg · enter trasa · esc wstecz · r odśwież · n nowy numer · q wyjście"
                             : "wybierz stację · enter tablica stacji · esc wstecz · r odśwież · n nowy numer · q wyjście";
    print_styled_fitted(footer, STYLE_DIM, columns);
    fflush(stdout);
}

static void draw_search(const App *app) {
    tree_item("", 1, "wyszukaj pociąg", STYLE_BOLD);
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    int remaining = columns;
    const char *prefix = "    └── ";
    int prefix_width = fitted_width(prefix, remaining);
    print_fitted_text(prefix, remaining);
    remaining -= prefix_width;
    const char *label = columns < 32 ? "numer: " : "numer pociągu: ";
    int label_width = fitted_width(label, remaining);
    print_styled_fitted(label, STYLE_LAVENDER, remaining);
    remaining -= label_width;
    int query_width = remaining > 1 ? remaining - 1 : 0;
    print_styled_fitted(app->query, STYLE_DEFAULT, query_width);
    remaining -= query_width;
    print_styled_fitted("_", STYLE_DEFAULT, remaining);
    putchar('\n');
    if (app->message[0] == '\0') {
        putchar('\n');
        print_styled_fitted("wpisz numer pociągu i naciśnij enter.",
                            STYLE_LAVENDER, columns);
        putchar('\n');
    }
}

static void draw_candidates(const App *app) {
    char heading[128];
    snprintf(heading, sizeof(heading), "wyniki dla pociągu %s (%zu)",
             app->query, app->candidate_count);
    tree_item("", 1, heading, STYLE_BOLD);
    if (app->candidate_count == 0) {
        tree_item("    ", 1, "brak pasujących kursów.", STYLE_LAVENDER);
        return;
    }

    int rows, columns;
    terminal_size(&rows, &columns);
    (void)columns;
    size_t visible = rows > 9 ? (size_t)(rows - 9) / 2 : 1;
    if (visible == 0) {
        visible = 1;
    }
    size_t offset = app->selected >= visible ? app->selected - visible + 1 : 0;
    size_t end = offset + visible < app->candidate_count
                     ? offset + visible
                     : app->candidate_count;
    if (offset > 0) {
        tree_item("    ", 0, "więcej kursów powyżej", STYLE_DIM);
    }
    for (size_t i = offset; i < end; i++) {
        const TrainCandidate *candidate = &app->candidates[i];
        char item[192];
        snprintf(item, sizeof(item), "%s[%zu] pociąg %s%s%s",
                 i == app->selected ? "› " : "  ",
                 i + 1, candidate->number,
                 candidate->carrier[0] == '\0' ? "" : " · ",
                 candidate->carrier);
        int is_last = i + 1 == end && end == app->candidate_count;
        tree_item("    ", is_last, item,
                  i == app->selected ? STYLE_SELECTED : STYLE_LAVENDER);

        char route[512];
        snprintf(route, sizeof(route), "%s %s → %s %s",
                 candidate->from,
                 candidate->departure == NULL ? "--:--" : candidate->departure,
                 candidate->to,
                 candidate->arrival == NULL ? "--:--" : candidate->arrival);
        tree_item(is_last ? "        " : "    │   ", 1, route, STYLE_DIM);
    }
    if (end < app->candidate_count) {
        tree_item("    ", 1, "więcej kursów poniżej", STYLE_DIM);
    }
}

static TextStyle delay_style(const char *delay) {
    if (delay == NULL) {
        return STYLE_DIM;
    }
    if (delay[0] == '+') {
        return STYLE_RED;
    }
    if (delay[0] == '-') {
        return STYLE_GREEN;
    }
    return STYLE_NONE;
}

static int same_value(const char *left, const char *right) {
    if (left == NULL || right == NULL) {
        return left == right;
    }
    return strcmp(left, right) == 0;
}

static int has_platform_info(const TrainStop *stop) {
    return stop->arrival_platform != NULL || stop->arrival_track != NULL ||
           stop->departure_platform != NULL || stop->departure_track != NULL;
}

static int platforms_match(const TrainStop *stop) {
    return same_value(stop->arrival_platform, stop->departure_platform) &&
           same_value(stop->arrival_track, stop->departure_track);
}

static size_t platform_line_count(const TrainStop *stop) {
    if (!has_platform_info(stop) || platforms_match(stop)) {
        return 1;
    }
    return 2;
}

static void format_platform(char *buffer, size_t size, const char *platform,
                            const char *track) {
    if (platform != NULL || track != NULL) {
        snprintf(buffer, size, "peron %s, tor %s",
                 platform == NULL ? "—" : platform,
                 track == NULL ? "—" : track);
    } else {
        snprintf(buffer, size, "brak danych");
    }
}

static void print_platform_line(const char *prefix, int last, const char *label,
                                const char *platform, const char *track) {
    char location[192];
    char line[256];
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    format_platform(location, sizeof(location), platform, track);
    const char *compact_label =
        columns < 72 && strcmp(label, "przyjazd/odjazd") == 0 ? "oba" : label;
    snprintf(line, sizeof(line), "%s: %s", compact_label, location);
    tree_item(prefix, last, line, STYLE_DEFAULT);
}

static void print_station_item(const char *prefix, int last,
                               const TrainStop *stop, int selected) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    const char *connector = last ? "└── " : "├── ";
    const char *marker = selected ? "› " : "  ";
    char times[64];
    snprintf(times, sizeof(times), "%s/%s",
             stop->arrival == NULL ? "—" : stop->arrival,
             stop->departure == NULL ? "—" : stop->departure);
    const char *delay = stop->delay == NULL ? "-" : stop->delay;

    if (columns < 72) {
        int remaining = columns;
        int prefix_width = fitted_width(prefix, remaining);
        print_fitted_text(prefix, remaining);
        remaining -= prefix_width;
        int connector_width = fitted_width(connector, remaining);
        print_fitted_text(connector, remaining);
        remaining -= connector_width;
        int marker_width = fitted_width(marker, remaining);
        print_fitted_text(marker, remaining);
        remaining -= marker_width;
        print_styled_fitted(stop->station,
                            selected ? STYLE_SELECTED : STYLE_LAVENDER,
                            remaining);
        putchar('\n');

        const char *continuation = last ? "            " : "        │   ";
        remaining = columns;
        int continuation_width = fitted_width(continuation, remaining);
        print_fitted_text(continuation, remaining);
        remaining -= continuation_width;
        int time_width = text_width(times);
        int delay_width = text_width(delay);
        int status_width = text_width(stop->status);
        int total_width = time_width + delay_width + status_width + 6;
        int separator_width = total_width <= remaining
                                  ? 3
                                  : remaining >= 4 ? 1 : 0;
        int content_width = remaining - (separator_width * 2);
        if (content_width < 0) {
            content_width = 0;
        }
        int delay_budget;
        int time_budget;
        if (total_width <= remaining) {
            delay_budget = delay_width;
            time_budget = time_width;
        } else {
            int status_budget = status_width < content_width / 4
                                    ? status_width
                                    : content_width / 4;
            delay_budget = delay_width < content_width / 4
                               ? delay_width
                               : content_width / 4;
            time_budget = content_width - status_budget - delay_budget;
        }
        if (time_budget < 0) {
            time_budget = 0;
        }
        print_fitted_text(times, time_budget);
        if (remaining > time_budget) {
            print_fitted_text(separator_width == 3 ? " · " : " ",
                              separator_width);
        }
        remaining -= time_budget + separator_width;
        print_styled_fitted(delay,
                            stop->delay == NULL ? STYLE_DEFAULT
                                                : delay_style(stop->delay),
                            delay_budget);
        if (remaining > delay_budget) {
            print_fitted_text(separator_width == 3 ? " · " : " ",
                              separator_width);
        }
        remaining -= delay_budget + separator_width;
        print_styled_fitted(stop->status, STYLE_DEFAULT, remaining);
        putchar('\n');
        return;
    }

    int remaining = columns;
    int prefix_width = fitted_width(prefix, remaining);
    print_fitted_text(prefix, remaining);
    remaining -= prefix_width;
    int connector_width = fitted_width(connector, remaining);
    print_fitted_text(connector, remaining);
    remaining -= connector_width;
    int marker_width = fitted_width(marker, remaining);
    print_fitted_text(marker, remaining);
    remaining -= marker_width;
    int fixed_width = text_width(times) + text_width(delay) +
                      text_width(stop->status) + 15;
    print_styled_fitted(stop->station, selected ? STYLE_SELECTED : STYLE_LAVENDER,
                        remaining - fixed_width);
    print_fitted_text("  ·  ", remaining);
    remaining -= 5;
    print_fitted_text(times, remaining);
    remaining -= text_width(times);
    print_fitted_text("  ·  ", remaining);
    remaining -= 5;
    print_styled_fitted(delay,
                        stop->delay == NULL ? STYLE_DEFAULT
                                            : delay_style(stop->delay),
                        remaining);
    remaining -= text_width(delay);
    print_fitted_text("  ·  ", remaining);
    remaining -= 5;
    print_styled_fitted(stop->status, STYLE_DEFAULT, remaining);
    putchar('\n');
}

static void print_selected_platforms(const TrainStop *stop, int last_station) {
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    const char *prefix = columns < 48
                             ? "    "
                             : last_station ? "            " : "        │   ";
    if (!has_platform_info(stop)) {
        print_platform_line(prefix, 1, "peron/tor", NULL, NULL);
    } else if (platforms_match(stop)) {
        print_platform_line(prefix, 1, "przyjazd/odjazd",
                            stop->arrival_platform, stop->arrival_track);
    } else {
        print_platform_line(prefix, 0, "przyjazd",
                            stop->arrival_platform, stop->arrival_track);
        print_platform_line(prefix, 1, "odjazd",
                            stop->departure_platform, stop->departure_track);
    }
}

static void draw_details(const App *app) {
    if (!app->has_details || app->details.stop_count == 0) {
        return;
    }
    char heading[128];
    snprintf(heading, sizeof(heading), "pociąg %s", app->details.number);
    tree_item("", 1, heading, STYLE_BOLD);
    tree_item("    ", 0, "relacja", STYLE_DIM);
    char route[512];
    snprintf(route, sizeof(route), "%s → %s", app->details.from, app->details.to);
    tree_item("    │   ", 1, route, STYLE_DIM);
    char refreshed[96];
    snprintf(refreshed, sizeof(refreshed), "dane pobrane: %s",
             app->details.refreshed_at);
    tree_item("    ", 0, refreshed, STYLE_DIM);

    char stops_label[128];
    snprintf(stops_label, sizeof(stops_label),
             "stacje (%zu) · przyjazd/odjazd · opóźnienie · status",
             app->details.stop_count);
    tree_item("    ", 1, stops_label, STYLE_BOLD);
    int rows, columns;
    terminal_size(&rows, &columns);
    size_t budget = rows > 9 ? (size_t)(rows - 9) : 1;
    size_t row_height = columns < 72 ? 2 : 1;
    size_t extra = platform_line_count(&app->details.stops[app->selected]);
    size_t available = budget > extra ? budget - extra : 0;
    size_t visible = available / row_height;
    if (visible == 0) {
        visible = 1;
    }
    size_t offset = 0;
    size_t end = 0;
    for (int attempt = 0; attempt < 3; attempt++) {
        offset = app->selected >= visible ? app->selected - visible + 1 : 0;
        end = offset + visible < app->details.stop_count
                  ? offset + visible
                  : app->details.stop_count;
        size_t markers = (offset > 0) + (end < app->details.stop_count);
        size_t adjusted_rows =
            budget > extra + markers ? budget - extra - markers : 0;
        size_t adjusted = adjusted_rows / row_height;
        if (adjusted == 0) {
            adjusted = 1;
        }
        if (adjusted == visible) {
            break;
        }
        visible = adjusted;
    }
    if (offset > 0) {
        tree_item("        ", 0, "więcej stacji powyżej", STYLE_DIM);
    }
    for (size_t i = offset; i < end; i++) {
        int is_last_station = i + 1 == app->details.stop_count;
        print_station_item("        ", i + 1 == app->details.stop_count,
                           &app->details.stops[i], i == app->selected);
        if (i == app->selected) {
            print_selected_platforms(&app->details.stops[i], is_last_station);
        }
    }
    if (end < app->details.stop_count) {
        tree_item("        ", 1, "więcej stacji poniżej", STYLE_DIM);
    }
}

static void print_station_train(const StationTrain *train, int selected, int last) {
    char time_text[8] = "--:--";
    struct tm local;
    if (localtime_r(&train->event_time, &local) != NULL) {
        strftime(time_text, sizeof(time_text), "%H:%M", &local);
    }
    const char *prefix = "        ";
    const char *connector = last ? "└── " : "├── ";
    const char *marker = selected ? "› " : "  ";
    int rows, columns;
    terminal_size(&rows, &columns);
    (void)rows;
    int remaining = columns;
    int prefix_width = fitted_width(prefix, remaining);
    print_fitted_text(prefix, remaining);
    remaining -= prefix_width;
    int connector_width = fitted_width(connector, remaining);
    print_fitted_text(connector, remaining);
    remaining -= connector_width;
    int marker_width = fitted_width(marker, remaining);
    print_fitted_text(marker, remaining);
    remaining -= marker_width;

    char delay[48];
    if (train->has_delay) {
        snprintf(delay, sizeof(delay), "%+d min", train->delay_minutes);
    } else {
        snprintf(delay, sizeof(delay), "-");
    }
    if (selected && use_color) {
        fputs(style_code(STYLE_SELECTED), stdout);
    }

    if (columns < 72) {
        const char *event_label =
            train->is_recent ? "minął"
                             : train->is_departure ? "odjazd" : "przyjazd";
        char compact_delay[24];
        if (train->has_delay) {
            snprintf(compact_delay, sizeof(compact_delay), "%+dm",
                     train->delay_minutes);
        } else {
            snprintf(compact_delay, sizeof(compact_delay), "-");
        }
        char label[128];
        snprintf(label, sizeof(label), "%s %s %s", time_text,
                 train->candidate.number, event_label);
        int delay_width = text_width(compact_delay);
        int delay_budget = delay_width < remaining ? delay_width : remaining;
        int separator_width = remaining > delay_budget ? 1 : 0;
        int label_budget = remaining - delay_budget - separator_width;
        print_fitted_text(label, label_budget);
        remaining -= label_budget;
        if (separator_width > 0) {
            print_fitted_text(" ", separator_width);
            remaining -= separator_width;
        }
        if (selected) {
            print_fitted_text(compact_delay, remaining);
        } else {
            print_styled_fitted(compact_delay,
                                train->has_delay
                                    ? delay_style(compact_delay)
                                    : STYLE_DEFAULT,
                                remaining);
        }
    } else {
        const char *event_label =
            train->is_recent
                ? train->is_estimated ? "plan minął" : "odjechał"
                : train->is_departure ? "odjazd" : "przyjazd";
        int fixed_width = text_width(time_text) + 2 +
                          text_width(train->candidate.number) + 10 +
                          text_width(event_label) + text_width(delay);
        int carrier_separator = train->candidate.carrier[0] == '\0' ? 0 : 3;
        int carrier_budget = train->candidate.carrier[0] == '\0'
                                 ? 0
                                 : remaining - fixed_width - carrier_separator;
        if (carrier_budget < 4) {
            carrier_budget = 0;
        }

        print_fitted_text(time_text, remaining);
        remaining -= fitted_width(time_text, remaining);
        print_fitted_text("  ", remaining);
        remaining -= fitted_width("  ", remaining);
        print_fitted_text(train->candidate.number, remaining);
        remaining -= fitted_width(train->candidate.number, remaining);
        if (carrier_budget > 0) {
            print_fitted_text(" · ", remaining);
            remaining -= fitted_width(" · ", remaining);
            print_fitted_text(train->candidate.carrier, carrier_budget);
            remaining -= carrier_budget;
        }
        print_fitted_text("  ·  ", remaining);
        remaining -= fitted_width("  ·  ", remaining);
        print_fitted_text(event_label, remaining);
        remaining -= fitted_width(event_label, remaining);
        print_fitted_text("  ·  ", remaining);
        remaining -= fitted_width("  ·  ", remaining);
        if (selected) {
            print_fitted_text(delay, remaining);
        } else {
            print_styled_fitted(delay,
                                train->has_delay ? delay_style(delay)
                                                 : STYLE_DEFAULT,
                                remaining);
        }
    }
    if (selected && use_color) {
        fputs("\033[0m", stdout);
    }
    putchar('\n');

    char route[512];
    snprintf(route, sizeof(route), "%s → %s", train->candidate.from,
             train->candidate.to);
    tree_item("            ", last, route, STYLE_DIM);
    if (selected) {
        const PlannedStop *planned =
            &train->candidate.stops[train->station_stop_index];
        TrainStop stop = {
            .arrival_platform = planned->arrival_platform,
            .arrival_track = planned->arrival_track,
            .departure_platform = planned->departure_platform,
            .departure_track = planned->departure_track,
        };
        print_selected_platforms(&stop, 1);
    }
}

static size_t station_recent_start(const App *app) {
    for (size_t i = 0; i < app->station_train_count; i++) {
        if (app->station_trains[i].is_recent) {
            return i;
        }
    }
    return app->station_train_count;
}

static void draw_station_board(const App *app) {
    char heading[320];
    snprintf(heading, sizeof(heading), "tablica stacji: %s · najbliższe 6 h",
             app->station_name);
    tree_item("", 1, heading, STYLE_BOLD);
    if (app->station_train_count == 0) {
        tree_item("    ", 1, "brak pociągów w wybranym zakresie.", STYLE_LAVENDER);
        return;
    }

    size_t recent_start = station_recent_start(app);
    size_t section_start = app->station_board_recent ? recent_start : 0;
    size_t section_end =
        app->station_board_recent ? app->station_train_count : recent_start;
    size_t section_count = section_end - section_start;
    char section[128];
    if (app->station_board_recent) {
        snprintf(section, sizeof(section),
                 "odjazdy z ostatniej godziny (%zu)", section_count);
    } else {
        snprintf(section, sizeof(section), "najbliższe 6 godzin (%zu)",
                 section_count);
    }
    tree_item("    ", 1, section, STYLE_LAVENDER);
    if (section_count == 0) {
        tree_item("        ", 1,
                  app->station_board_recent
                      ? "brak odjazdów w ostatniej godzinie."
                      : "brak pociągów w najbliższych 6 godzinach.",
                  STYLE_LAVENDER);
        return;
    }

    int rows, columns;
    terminal_size(&rows, &columns);
    (void)columns;
    size_t visible = rows > 12 ? (size_t)(rows - 12) / 3 : 1;
    if (visible == 0) {
        visible = 1;
    }
    size_t position = app->selected >= section_start
                          ? app->selected - section_start
                          : 0;
    size_t offset = position >= visible ? position - visible + 1 : 0;
    size_t end = offset + visible < section_count ? offset + visible
                                                   : section_count;
    if (offset > 0) {
        tree_item("        ", 1, "więcej pociągów powyżej", STYLE_DIM);
    }
    for (size_t i = offset; i < end; i++) {
        size_t train_index = section_start + i;
        print_station_train(&app->station_trains[train_index],
                            train_index == app->selected, i + 1 == end);
    }
    if (end < section_count) {
        tree_item("        ", 1, "więcej pociągów poniżej", STYLE_DIM);
    }
}

static void draw_app(const App *app) {
    clear_screen();
    switch (app->screen) {
    case SCREEN_SEARCH:
        draw_search(app);
        break;
    case SCREEN_CANDIDATES:
        draw_candidates(app);
        break;
    case SCREEN_DETAILS:
        draw_details(app);
        break;
    case SCREEN_STATION_BOARD:
        draw_station_board(app);
        break;
    }
    draw_footer(app);
}

static void free_current_view(App *app) {
    if (app->has_details) {
        open_data_free_details(&app->details);
        app->has_details = 0;
    }
    open_data_free_station_trains(app->station_trains,
                                  app->station_train_count);
    app->station_trains = NULL;
    app->station_train_count = 0;
}

static void clear_navigation_stack(NavigationFrame **stack) {
    while (*stack != NULL) {
        NavigationFrame *frame = *stack;
        *stack = frame->previous;
        if (frame->has_details) {
            open_data_free_details(&frame->details);
        }
        open_data_free_station_trains(frame->station_trains,
                                      frame->station_train_count);
        free(frame);
    }
}

static int push_current_view(App *app) {
    NavigationFrame *frame = calloc(1, sizeof(*frame));
    if (frame == NULL) {
        set_message(app, "brak pamięci na zapisanie poprzedniego widoku.");
        return 0;
    }
    frame->screen = app->screen;
    frame->details = app->details;
    frame->has_details = app->has_details;
    frame->selected = app->selected;
    frame->candidate_index = app->candidate_index;
    frame->station_trains = app->station_trains;
    frame->station_train_count = app->station_train_count;
    frame->station_board_recent = app->station_board_recent;
    frame->station_id = app->station_id;
    snprintf(frame->station_name, sizeof(frame->station_name), "%s",
             app->station_name);
    frame->current_route = app->current_route;
    frame->previous = app->history;
    app->history = frame;
    clear_navigation_stack(&app->forward_history);
    memset(&app->details, 0, sizeof(app->details));
    app->has_details = 0;
    app->station_trains = NULL;
    app->station_train_count = 0;
    app->current_route = NULL;
    return 1;
}

static int navigate_history(App *app, NavigationFrame **from,
                            NavigationFrame **to) {
    NavigationFrame *target = *from;
    if (target == NULL) {
        return 0;
    }
    NavigationFrame *current = calloc(1, sizeof(*current));
    if (current == NULL) {
        set_message(app, "brak pamięci na zmianę widoku.");
        return 0;
    }
    current->screen = app->screen;
    current->details = app->details;
    current->has_details = app->has_details;
    current->selected = app->selected;
    current->candidate_index = app->candidate_index;
    current->station_trains = app->station_trains;
    current->station_train_count = app->station_train_count;
    current->station_board_recent = app->station_board_recent;
    current->station_id = app->station_id;
    snprintf(current->station_name, sizeof(current->station_name), "%s",
             app->station_name);
    current->current_route = app->current_route;
    current->previous = *to;
    *to = current;
    *from = target->previous;

    app->screen = target->screen;
    app->details = target->details;
    app->has_details = target->has_details;
    app->selected = target->selected;
    app->candidate_index = target->candidate_index;
    app->station_trains = target->station_trains;
    app->station_train_count = target->station_train_count;
    app->station_board_recent = target->station_board_recent;
    app->station_id = target->station_id;
    snprintf(app->station_name, sizeof(app->station_name), "%s",
             target->station_name);
    app->current_route = target->current_route;
    free(target);
    set_message(app, "");
    return 1;
}

static void clear_navigation_history(App *app) {
    clear_navigation_stack(&app->history);
    clear_navigation_stack(&app->forward_history);
}

static int valid_train_number(const char *number) {
    if (number[0] == '\0') {
        return 0;
    }
    for (const char *character = number; *character != '\0'; character++) {
        if (*character < '0' || *character > '9') {
            return 0;
        }
    }
    return 1;
}

static int parse_positive_number(const char *text, size_t *value) {
    char *end;
    unsigned long parsed = strtoul(text, &end, 10);
    if (text[0] == '\0' || *end != '\0' || parsed == 0 ||
        parsed > (unsigned long)SIZE_MAX) {
        return 0;
    }
    *value = (size_t)parsed;
    return 1;
}

static void free_job_results(ApiJob *job) {
    open_data_free_candidates(job->candidates, job->candidate_count);
    job->candidates = NULL;
    job->candidate_count = 0;
    open_data_free_details(&job->details);
    open_data_free_station_trains(job->station_trains,
                                  job->station_train_count);
    job->station_trains = NULL;
    job->station_train_count = 0;
}

static void open_selected(App *app);

static void *run_api_job(void *context) {
    ApiJob *job = context;
    switch (job->kind) {
    case API_JOB_SEARCH:
        job->success = open_data_search(job->client, job->query, job->date,
                                        &job->candidates,
                                        &job->candidate_count, job->error,
                                        sizeof(job->error));
        break;
    case API_JOB_OPEN_CANDIDATE:
    case API_JOB_OPEN_STATION_TRAIN:
    case API_JOB_REFRESH_DETAILS:
        job->success = open_data_details(job->client, job->candidate,
                                         &job->details, job->error,
                                         sizeof(job->error));
        break;
    case API_JOB_OPEN_STATION_BOARD:
    case API_JOB_REFRESH_STATION_BOARD:
        job->success =
            open_data_station_board(job->client, job->station_id,
                                    &job->station_trains,
                                    &job->station_train_count, job->error,
                                    sizeof(job->error));
        break;
    case API_JOB_NONE:
        snprintf(job->error, sizeof(job->error), "nieznane zadanie api.");
        break;
    }
    atomic_store_explicit(&job->complete, true, memory_order_release);
    return NULL;
}

static int begin_api_job(App *app, ApiJobKind kind, const char *query,
                         const char *date, const TrainCandidate *candidate,
                         int station_id, const char *station_name) {
    ApiJob *job = &app->job;
    if (job->active) {
        set_message(app, "trwa już pobieranie danych.");
        return 0;
    }
    job->kind = kind;
    job->client = &app->api;
    job->candidate = candidate;
    job->station_id = station_id;
    snprintf(job->query, sizeof(job->query), "%s", query == NULL ? "" : query);
    snprintf(job->date, sizeof(job->date), "%s", date == NULL ? "" : date);
    snprintf(job->station_name, sizeof(job->station_name), "%s",
             station_name == NULL ? "" : station_name);
    job->success = 0;
    job->error[0] = '\0';
    atomic_init(&job->complete, false);
    atomic_init(&job->cancel, false);
    app->api.cancel_requested = &job->cancel;
    int result = pthread_create(&job->thread, NULL, run_api_job, job);
    if (result != 0) {
        app->api.cancel_requested = NULL;
        snprintf(app->message, sizeof(app->message),
                 "nie można uruchomić pobierania w tle: %s", strerror(result));
        return 0;
    }
    job->active = 1;
    app->loading = 1;
    app->loading_phase = 0;
    loading_active = 1;
    return 1;
}

static int finish_api_job(App *app) {
    ApiJob *job = &app->job;
    if (!job->active ||
        !atomic_load_explicit(&job->complete, memory_order_acquire)) {
        return 0;
    }
    int result = pthread_join(job->thread, NULL);
    if (result != 0) {
        snprintf(app->message, sizeof(app->message),
                 "nie można zakończyć zadania w tle: %s", strerror(result));
        return 0;
    }
    job->active = 0;
    app->api.cancel_requested = NULL;
    app->loading = 0;
    loading_active = 0;

    if (!job->success) {
        if (job->kind == API_JOB_SEARCH) {
            app->requested_candidate = 0;
        }
        set_message(app, job->error[0] == '\0'
                             ? "nie udało się pobrać danych."
                             : job->error);
        free_job_results(job);
        return 1;
    }

    switch (job->kind) {
    case API_JOB_SEARCH:
        app->candidates = job->candidates;
        app->candidate_count = job->candidate_count;
        job->candidates = NULL;
        job->candidate_count = 0;
        size_t requested = app->requested_candidate;
        app->requested_candidate = 0;
        if (app->candidate_count == 0) {
            set_message(app, "nie znaleziono pociągów o podanym numerze.");
            break;
        }
        if (!push_current_view(app)) {
            open_data_free_candidates(app->candidates, app->candidate_count);
            app->candidates = NULL;
            app->candidate_count = 0;
            break;
        }
        app->screen = SCREEN_CANDIDATES;
        if (requested > 0) {
            if (requested <= app->candidate_count) {
                app->selected = requested - 1;
                open_selected(app);
            } else {
                snprintf(app->message, sizeof(app->message),
                         "brak kursu o pozycji %zu.", requested);
            }
        } else {
            set_message(app, "");
        }
        break;
    case API_JOB_OPEN_CANDIDATE:
    case API_JOB_OPEN_STATION_TRAIN:
        if (!push_current_view(app)) {
            open_data_free_details(&job->details);
            break;
        }
        app->details = job->details;
        memset(&job->details, 0, sizeof(job->details));
        app->has_details = 1;
        app->current_route = job->candidate;
        if (job->kind == API_JOB_OPEN_CANDIDATE) {
            app->candidate_index = app->selected;
        }
        app->selected = 0;
        app->screen = SCREEN_DETAILS;
        set_message(app, "");
        break;
    case API_JOB_OPEN_STATION_BOARD:
        if (!push_current_view(app)) {
            open_data_free_station_trains(job->station_trains,
                                          job->station_train_count);
            job->station_trains = NULL;
            job->station_train_count = 0;
            break;
        }
        app->station_trains = job->station_trains;
        app->station_train_count = job->station_train_count;
        job->station_trains = NULL;
        job->station_train_count = 0;
        app->station_board_recent = 0;
        app->station_id = job->station_id;
        snprintf(app->station_name, sizeof(app->station_name), "%s",
                 job->station_name);
        app->selected = 0;
        app->screen = SCREEN_STATION_BOARD;
        set_message(app, "");
        break;
    case API_JOB_REFRESH_DETAILS:
        clear_navigation_stack(&app->forward_history);
        open_data_free_details(&app->details);
        app->details = job->details;
        memset(&job->details, 0, sizeof(job->details));
        if (app->selected >= app->details.stop_count) {
            app->selected =
                app->details.stop_count == 0 ? 0 : app->details.stop_count - 1;
        }
        set_message(app, "");
        break;
    case API_JOB_REFRESH_STATION_BOARD:
        clear_navigation_stack(&app->forward_history);
        open_data_free_station_trains(app->station_trains,
                                      app->station_train_count);
        app->station_trains = job->station_trains;
        app->station_train_count = job->station_train_count;
        job->station_trains = NULL;
        job->station_train_count = 0;
        {
            size_t recent_start = station_recent_start(app);
            size_t section_start =
                app->station_board_recent ? recent_start : 0;
            size_t section_end = app->station_board_recent
                                     ? app->station_train_count
                                     : recent_start;
            if (app->selected < section_start || app->selected >= section_end) {
                app->selected = section_start;
            }
        }
        set_message(app, "");
        break;
    case API_JOB_NONE:
        set_message(app, "nieznane zadanie api.");
        break;
    }
    return 1;
}

static int cancel_api_job(App *app) {
    ApiJob *job = &app->job;
    if (!job->active) {
        return 1;
    }
    atomic_store_explicit(&job->cancel, true, memory_order_relaxed);
    int result = pthread_join(job->thread, NULL);
    if (result != 0) {
        snprintf(app->message, sizeof(app->message),
                 "nie można anulować pobierania: %s", strerror(result));
        return 0;
    }
    job->active = 0;
    app->api.cancel_requested = NULL;
    app->loading = 0;
    loading_active = 0;
    free_job_results(job);
    return 1;
}

static void start_search(App *app) {
    if (!valid_train_number(app->query)) {
        set_message(app, "numer pociągu musi zawierać wyłącznie cyfry.");
        return;
    }
    free_current_view(app);
    clear_navigation_history(app);
    open_data_free_candidates(app->candidates, app->candidate_count);
    app->candidates = NULL;
    app->candidate_count = 0;
    app->current_route = NULL;
    app->selected = 0;
    set_message(app, "pobieranie rozkładu i nazw stacji...");

    time_t now = time(NULL);
    struct tm local;
    localtime_r(&now, &local);
    char date[11];
    strftime(date, sizeof(date), "%Y-%m-%d", &local);
    begin_api_job(app, API_JOB_SEARCH, app->query, date, NULL, 0, NULL);
}

static void open_selected(App *app) {
    if (app->selected >= app->candidate_count) {
        return;
    }
    set_message(app, "pobieranie wykonania pociągu...");
    begin_api_job(app, API_JOB_OPEN_CANDIDATE, NULL, NULL,
                  &app->candidates[app->selected], 0, NULL);
}

static void open_station_board(App *app) {
    if (!app->has_details || app->selected >= app->details.stop_count) {
        return;
    }
    const TrainStop *stop = &app->details.stops[app->selected];
    if (stop->station_id <= 0) {
        set_message(app, "brak identyfikatora zaznaczonej stacji.");
        return;
    }
    set_message(app, "pobieranie tablicy stacji...");
    begin_api_job(app, API_JOB_OPEN_STATION_BOARD, NULL, NULL, NULL,
                  stop->station_id, stop->station);
}

static void open_station_train(App *app) {
    if (app->selected >= app->station_train_count) {
        return;
    }
    set_message(app, "pobieranie trasy wybranego pociągu...");
    begin_api_job(app, API_JOB_OPEN_STATION_TRAIN, NULL, NULL,
                  &app->station_trains[app->selected].candidate, 0, NULL);
}

static void refresh_details(App *app) {
    if (!app->has_details || app->current_route == NULL) {
        return;
    }
    set_message(app, "odświeżanie danych...");
    begin_api_job(app, API_JOB_REFRESH_DETAILS, NULL, NULL,
                  app->current_route, 0, NULL);
}

static void refresh_station_board(App *app) {
    set_message(app, "odświeżanie tablicy stacji...");
    begin_api_job(app, API_JOB_REFRESH_STATION_BOARD, NULL, NULL, NULL,
                  app->station_id, NULL);
}

static void new_search(App *app) {
    free_current_view(app);
    clear_navigation_history(app);
    open_data_free_candidates(app->candidates, app->candidate_count);
    app->candidates = NULL;
    app->candidate_count = 0;
    app->current_route = NULL;
    app->selected = 0;
    app->candidate_index = 0;
    app->query[0] = '\0';
    app->screen = SCREEN_SEARCH;
    set_message(app, "");
}

static void print_usage(const char *program) {
    printf("użycie: %s [numer_pociągu] [--candidate pozycja]\n", program);
    puts("aplikacja wymaga interaktywnego terminala. q kończy działanie.");
}

int main(int argc, char **argv) {
    setlocale(LC_ALL, "");
    use_color = isatty(STDOUT_FILENO) && getenv("NO_COLOR") == NULL;
    char initial_query[64] = "";
    size_t requested_candidate = 0;
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            print_usage(argv[0]);
            return EXIT_SUCCESS;
        }
        if (strcmp(argv[i], "--candidate") == 0) {
            if (++i >= argc || !parse_positive_number(argv[i], &requested_candidate)) {
                print_usage(argv[0]);
                return EXIT_FAILURE;
            }
        } else if (initial_query[0] == '\0' && valid_train_number(argv[i]) &&
                   strlen(argv[i]) < sizeof(initial_query)) {
            snprintf(initial_query, sizeof(initial_query), "%s", argv[i]);
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }
    if (requested_candidate > 0 && initial_query[0] == '\0') {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }
    if (!isatty(STDIN_FILENO) || !isatty(STDOUT_FILENO)) {
        fprintf(stderr, "solari wymaga interaktywnego terminala.\n");
        return EXIT_FAILURE;
    }

    char error[512] = "";
    if (!prepare_api_key(error, sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        return caught_signal == 0 ? EXIT_FAILURE : 128 + caught_signal;
    }

    App app = {0};
    app.screen = SCREEN_SEARCH;
    snprintf(app.query, sizeof(app.query), "%s", initial_query);
    if (!open_data_init(&app.api, error, sizeof(error))) {
        fprintf(stderr, "%s\n", error);
        return EXIT_FAILURE;
    }
    if (!terminal_start()) {
        open_data_destroy(&app.api);
        return EXIT_FAILURE;
    }

    if (app.query[0] != '\0') {
        app.requested_candidate = requested_candidate;
        start_search(&app);
    }

    int exit_code = EXIT_SUCCESS;
    int quit = 0;
    int needs_draw = 1;
    while (!quit) {
        if (app.job.active &&
            atomic_load_explicit(&app.job.complete, memory_order_acquire)) {
            finish_api_job(&app);
            needs_draw = 1;
        }
        if (needs_draw) {
            draw_app(&app);
            needs_draw = 0;
        }
        int key = read_key();
        if (key == KEY_TICK) {
            if (use_color) {
                animate_logo();
            }
            if (app.loading) {
                app.loading_phase++;
                draw_footer(&app);
            }
            continue;
        }
        if (key == KEY_INTERRUPTED) {
            exit_code = caught_signal == 0 ? EXIT_FAILURE : 128 + caught_signal;
            if (!cancel_api_job(&app)) {
                exit_code = EXIT_FAILURE;
            }
            break;
        }
        if (key == 'q' || key == 'Q') {
            if (!cancel_api_job(&app)) {
                needs_draw = 1;
                continue;
            }
            break;
        }
        if (app.loading) {
            continue;
        }
        if (key == KEY_LEFT) {
            navigate_history(&app, &app.history, &app.forward_history);
            needs_draw = 1;
            continue;
        }
        if (key == KEY_RIGHT) {
            navigate_history(&app, &app.forward_history, &app.history);
            needs_draw = 1;
            continue;
        }

        if (app.screen == SCREEN_SEARCH) {
            if (key >= '0' && key <= '9' &&
                strlen(app.query) < sizeof(app.query) - 1) {
                clear_navigation_stack(&app.forward_history);
                size_t length = strlen(app.query);
                app.query[length] = (char)key;
                app.query[length + 1] = '\0';
                set_message(&app, "");
            } else if (key == KEY_BACKSPACE) {
                size_t length = strlen(app.query);
                if (length > 0) {
                    clear_navigation_stack(&app.forward_history);
                    app.query[length - 1] = '\0';
                }
                set_message(&app, "");
            } else if (key == KEY_ENTER) {
                start_search(&app);
            }
        } else if (app.screen == SCREEN_CANDIDATES) {
            if (key == KEY_UP && app.selected > 0) {
                clear_navigation_stack(&app.forward_history);
                app.selected--;
                set_message(&app, "");
            } else if (key == KEY_DOWN && app.selected + 1 < app.candidate_count) {
                clear_navigation_stack(&app.forward_history);
                app.selected++;
                set_message(&app, "");
            } else if (key == KEY_ENTER) {
                open_selected(&app);
            } else if (key == KEY_ESCAPE || key == KEY_BACKSPACE) {
                navigate_history(&app, &app.history, &app.forward_history);
            } else if (key == 'n' || key == 'N') {
                new_search(&app);
            }
        } else if (app.screen == SCREEN_DETAILS) {
            if (key == KEY_UP && app.selected > 0) {
                clear_navigation_stack(&app.forward_history);
                app.selected--;
            } else if (key == KEY_DOWN &&
                       app.selected + 1 < app.details.stop_count) {
                clear_navigation_stack(&app.forward_history);
                app.selected++;
            } else if (key == KEY_ENTER) {
                open_station_board(&app);
            } else if (key == KEY_ESCAPE || key == KEY_BACKSPACE) {
                if (!navigate_history(&app, &app.history,
                                      &app.forward_history)) {
                    app.screen = SCREEN_CANDIDATES;
                    app.selected = app.candidate_index;
                    set_message(&app, "");
                }
            } else if (key == 'r' || key == 'R') {
                refresh_details(&app);
            } else if (key == 'n' || key == 'N') {
                new_search(&app);
            }
        } else if (app.screen == SCREEN_STATION_BOARD) {
            size_t recent_start = station_recent_start(&app);
            size_t section_start =
                app.station_board_recent ? recent_start : 0;
            size_t section_end = app.station_board_recent
                                     ? app.station_train_count
                                     : recent_start;
            if (key == KEY_TAB) {
                clear_navigation_stack(&app.forward_history);
                app.station_board_recent = !app.station_board_recent;
                app.selected = app.station_board_recent
                                   ? recent_start
                                   : 0;
                set_message(&app, "");
            } else if (key == KEY_UP && app.selected > section_start) {
                clear_navigation_stack(&app.forward_history);
                app.selected--;
                set_message(&app, "");
            } else if (key == KEY_DOWN &&
                       app.selected + 1 < section_end) {
                clear_navigation_stack(&app.forward_history);
                app.selected++;
                set_message(&app, "");
            } else if (key == KEY_ENTER) {
                open_station_train(&app);
            } else if (key == KEY_ESCAPE || key == KEY_BACKSPACE) {
                navigate_history(&app, &app.history,
                                 &app.forward_history);
            } else if (key == 'r' || key == 'R') {
                refresh_station_board(&app);
            } else if (key == 'n' || key == 'N') {
                new_search(&app);
            }
        }
        needs_draw = 1;
    }

    if (app.job.active && !cancel_api_job(&app)) {
        exit_code = EXIT_FAILURE;
    }
    terminal_stop();
    free_current_view(&app);
    clear_navigation_history(&app);
    open_data_free_candidates(app.candidates, app.candidate_count);
    open_data_destroy(&app.api);
    return exit_code;
}
