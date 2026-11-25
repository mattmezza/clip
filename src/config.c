#include "clip.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *join(const char *base, const char *suffix)
{
    char *path = xmalloc(strlen(base) + strlen(suffix) + 1);
    strcpy(path, base);
    strcat(path, suffix);
    return path;
}

static const char *absolute_env(const char *key)
{
    const char *value = getenv(key);
    return value && value[0] == '/' ? value : NULL;
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = 0;
    return s;
}

static bool boolean(const char *value, bool *out)
{
    if (!strcmp(value, "true") || !strcmp(value, "false")) {
        *out = !strcmp(value, "true");
        return true;
    }
    return false;
}

static bool size_value(const char *value, size_t max, size_t *out)
{
    uint64_t n;
    if (!parse_uint(value, &n) || !n || n > max)
        return false;
    *out = (size_t)n;
    return true;
}

static bool setting(Config *c, const char *section, const char *key, const char *value)
{
    if (!strcmp(section, "history")) {
        if (!strcmp(key, "max_entries"))
            return size_value(value, 100000, &c->max_entries);
        if (!strcmp(key, "max_bytes"))
            return size_value(value, INT64_MAX < SIZE_MAX ? INT64_MAX : SIZE_MAX, &c->max_bytes);
    }
    if (!strcmp(section, "capture")) {
        if (!strcmp(key, "clipboard"))
            return boolean(value, &c->clipboard);
        if (!strcmp(key, "primary"))
            return boolean(value, &c->primary);
        if (!strcmp(key, "max_entry_bytes"))
            return size_value(value, CLIP_BYTES_MAX, &c->max_entry_bytes);
        if (!strcmp(key, "timeout_ms")) {
            size_t n;
            if (!size_value(value, 60000, &n))
                return false;
            c->timeout_ms = (unsigned)n;
            return true;
        }
        char **dst = NULL;
        if (!strcmp(key, "exclude_formats"))
            dst = &c->exclude_formats;
        if (!strcmp(key, "exclude_offers"))
            dst = &c->exclude_offers;
        if (dst) {
            free(*dst);
            *dst = xstrdup(value);
            return true;
        }
    }
    if (!strcmp(section, "paths") && value[0] == '/') {
        char **dst = NULL;
        if (!strcmp(key, "database"))
            dst = &c->database;
        if (!strcmp(key, "socket"))
            dst = &c->socket;
        if (dst) {
            free(*dst);
            *dst = xstrdup(value);
            return true;
        }
    }
    return false;
}

static int read_ini(Config *c, const char *path)
{
    FILE *file = fopen(path, "r");
    if (!file) {
        if (errno == ENOENT)
            return 0;
        perror("clip: open config");
        return -1;
    }
    char *line = NULL;
    size_t cap = 0, number = 0;
    char section[32] = "";
    int result = 0;
    while (getline(&line, &cap, file) >= 0) {
        number++;
        char *line_start = trim(line);
        if (!*line_start || *line_start == '#' || *line_start == ';')
            continue;
        if (*line_start == '[') {
            char *end = strchr(line_start, ']');
            if (end && !end[1] && (size_t)(end - line_start) < sizeof section) {
                *end = 0;
                strcpy(section, line_start + 1);
                if (!strcmp(section, "history") || !strcmp(section, "capture") ||
                    !strcmp(section, "paths"))
                    continue;
            }
        } else {
            char *eq = strchr(line_start, '=');
            if (eq) {
                *eq = 0;
                if (setting(c, section, trim(line_start), trim(eq + 1)))
                    continue;
            }
        }
        fprintf(stderr, "clip: invalid config at line %zu\n", number);
        result = -1;
        break;
    }
    if (ferror(file)) {
        perror("clip: read config");
        result = -1;
    }
    free(line);
    fclose(file);
    return result;
}

int config_load(Config *c)
{
    *c = (Config){.max_entries = 500, .max_bytes = 128u * 1024 * 1024,
                  .max_entry_bytes = 64u * 1024 * 1024, .timeout_ms = 5000,
                  .clipboard = true};
    const char *home = absolute_env("HOME");
    const char *config = absolute_env("XDG_CONFIG_HOME");
    const char *state = absolute_env("XDG_STATE_HOME");
    const char *runtime = absolute_env("XDG_RUNTIME_DIR");
    char *path = config ? join(config, "/clip/config.ini") :
                 home ? join(home, "/.config/clip/config.ini") : NULL;
    if (state || home)
        c->database = state ? join(state, "/clip/history.sqlite3") :
                      join(home, "/.local/state/clip/history.sqlite3");
    if (runtime)
        c->socket = join(runtime, "/clip/clip.sock");
    int result = path ? read_ini(c, path) : 0;
    free(path);
    if (result == 0 && (!c->socket || !c->database)) {
        fputs("clip: set XDG_RUNTIME_DIR and HOME or configure absolute database and socket paths\n",
              stderr);
        result = -1;
    }
    if (c->max_entry_bytes > c->max_bytes)
        c->max_entry_bytes = c->max_bytes;
    return result;
}

void config_free(Config *c)
{
    free(c->database);
    free(c->socket);
    free(c->exclude_formats);
    free(c->exclude_offers);
}

int private_parent(const char *path)
{
    char *parent = xstrdup(path);
    char *end = strrchr(parent, '/');
    if (!end || end == parent || !end[1]) {
        free(parent);
        errno = EINVAL;
        return -1;
    }
    *end = 0;
    for (char *p = parent + 1; *p; p++) {
        if (*p == '/') {
            *p = 0;
            int result = mkdir(parent, 0700);
            *p = '/';
            if (result < 0 && errno != EEXIST) {
                free(parent);
                return -1;
            }
        }
    }
    if (mkdir(parent, 0700) < 0 && errno != EEXIST) {
        free(parent);
        return -1;
    }
    struct stat st;
    int result = stat(parent, &st);
    free(parent);
    if (result < 0)
        return -1;
    if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) {
        errno = EACCES;
        return -1;
    }
    return 0;
}
