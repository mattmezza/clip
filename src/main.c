#include "protocol.h"

#include <ctype.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

static void usage(FILE *file)
{
    fputs("usage: clip                       copy piped stdin or print CLIPBOARD\n"
          "       clip daemon\n"
          "       clip push [--type MIME]\n"
          "       clip copy [--type MIME]\n"
          "       clip list [--json|--menu]\n"
          "       clip get ID --type MIME\n"
          "       clip restore ID|--from-menu\n"
          "       clip clear [-y|--yes]\n"
          "       clip delete ID [-y|--yes]\n"
          "       clip --help|--version\n", file);
}

static bool write_all(int fd, const void *data, size_t size)
{
    const unsigned char *p = data;
    while (size) {
        ssize_t done = write(fd, p, size);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0)
            return false;
        p += done;
        size -= (size_t)done;
    }
    return true;
}

static bool read_all(int fd, void *data, size_t size)
{
    unsigned char *p = data;
    while (size) {
        ssize_t done = read(fd, p, size);
        if (done < 0 && errno == EINTR)
            continue;
        if (done <= 0) {
            if (!done)
                errno = ECONNRESET;
            return false;
        }
        p += done;
        size -= (size_t)done;
    }
    return true;
}

static int connect_daemon(const Config *config)
{
    struct sockaddr_un address;
    if (!socket_address(config->socket, &address)) {
        fputs("clip: socket path is too long\n", stderr);
        return -1;
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct timeval timeout = {.tv_sec = 90};
    if (fd >= 0 &&
        setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0 &&
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout) == 0 &&
        connect(fd, (struct sockaddr *)&address, sizeof address) == 0)
        return fd;
    perror("clip: connect to daemon");
    if (fd >= 0)
        close(fd);
    return -1;
}

static bool read_input(Buffer *body, size_t limit)
{
    unsigned char chunk[65536];
    ssize_t got;
    while ((got = read(STDIN_FILENO, chunk, sizeof chunk)) != 0) {
        if (got < 0) {
            if (errno == EINTR)
                continue;
            perror("clip: read stdin");
            return false;
        }
        if (!buf_add(body, chunk, (size_t)got, limit)) {
            fputs("clip: stdin exceeds the entry size limit\n", stderr);
            return false;
        }
    }
    return true;
}

static bool parse_id(const char *text, uint64_t *id)
{
    return parse_uint(text, id) && *id && *id <= INT64_MAX;
}

/* An empty picker result is cancellation. Always drain the picker pipe. */
static int read_menu(uint64_t *id)
{
    char key[32] = {0};
    size_t len = 0;
    bool tail = false, newline = false, invalid = false;
    int ch;
    while ((ch = getchar()) != EOF) {
        if (newline) {
            invalid |= !isspace((unsigned char)ch);
        } else if (ch == '\n' || ch == '\r') {
            newline = true;
        } else if (ch == '\t') {
            tail = true;
        } else if (!tail) {
            if (len == 0 && ch == ' ')
                continue;
            if (len == sizeof key - 1 || !ch) {
                invalid = true;
            } else {
                key[len++] = (char)ch;
            }
        }
    }
    if (ferror(stdin)) {
        perror("clip: read menu selection");
        return -1;
    }
    if (!invalid && !len && !tail)
        return 0;
    if (!invalid && parse_id(key, id))
        return 1;
    fputs("clip: invalid menu selection\n", stderr);
    return -1;
}

static bool stdin_is_input(void)
{
    struct stat st, null;
    if (isatty(STDIN_FILENO) || fstat(STDIN_FILENO, &st) < 0)
        return false;
    return !S_ISCHR(st.st_mode) || stat("/dev/null", &null) < 0 || st.st_rdev != null.st_rdev;
}

static int confirm_delete(uint64_t id)
{
    if (!isatty(STDIN_FILENO)) {
        fprintf(stderr, "clip: %s requires -y or --yes without a terminal\n",
                id ? "delete" : "clear");
        return -1;
    }
    if (id)
        fprintf(stderr, "Delete saved clip %" PRIu64 "? [y/N] ", id);
    else
        fputs("Delete all saved clips? [y/N] ", stderr);
    fflush(stderr);
    char answer[16];
    if (!fgets(answer, sizeof answer, stdin)) {
        if (ferror(stdin)) {
            perror("clip: read confirmation");
            return -1;
        }
        return 0;
    }
    char *newline = strchr(answer, '\n');
    if (!newline)
        return 0;
    *newline = 0;
    return !strcasecmp(answer, "y") || !strcasecmp(answer, "yes");
}

static bool stream_response(int fd, int output, uint64_t size)
{
    unsigned char chunk[65536];
    while (size) {
        size_t len = size < sizeof chunk ? (size_t)size : sizeof chunk;
        if (!read_all(fd, chunk, len)) {
            perror("clip: read response");
            return false;
        }
        if (!write_all(output, chunk, len)) {
            perror("clip: write output");
            return false;
        }
        size -= len;
    }
    return true;
}

static int exchange(const Config *config, Header request, const char *name)
{
    Buffer body = {0};
    if ((request.code == COPY || request.code == PUSH) &&
        !read_input(&body, config->max_entry_bytes)) {
        buf_free(&body);
        return 1;
    }
    request.size = body.len;
    int fd = connect_daemon(config);
    if (fd < 0) {
        buf_free(&body);
        return 1;
    }
    unsigned char header[HEADER_SIZE];
    encode_header(header, request);
    bool sent = write_all(fd, header, sizeof header) &&
                write_all(fd, name, request.name_len) && write_all(fd, body.data, body.len);
    buf_free(&body);
    int result = 1;
    Header h;
    if (!sent || !read_all(fd, header, sizeof header)) {
        perror("clip: exchange with daemon");
        goto done;
    }
    unsigned expected = request.code == MENU ? MENU_LINES : request.code == LIST ? JSON :
                        request.code == GET || request.code == READ ? BINARY : NO_BODY;
    if (!decode_header(header, &h) || h.name_len || h.code > UNAVAILABLE ||
        h.kind != (h.code ? ERROR_TEXT : expected) ||
        h.size > (h.code ? 1024 : expected == BINARY ? CLIP_BYTES_MAX : CLIP_LIST_MAX) ||
        (!h.code && expected == NO_BODY && h.size) ||
        (!h.code && (request.code == PUSH || request.code == COPY) && !h.id)) {
        fputs("clip: invalid daemon response\n", stderr);
        goto done;
    }
    if (h.code) {
        fputs("clip: ", stderr);
        fflush(stderr);
        stream_response(fd, STDERR_FILENO, h.size);
        fputc('\n', stderr);
    } else if (request.code == PUSH) {
        char id[32];
        int len = snprintf(id, sizeof id, "%" PRIu64 "\n", h.id);
        if (write_all(STDOUT_FILENO, id, (size_t)len))
            result = 0;
        else
            perror("clip: write ID");
    } else if (stream_response(fd, STDOUT_FILENO, h.size)) {
        result = 0;
    }
done:
    close(fd);
    return result;
}

int main(int argc, char **argv)
{
    signal(SIGPIPE, SIG_IGN);
    Header h = {0};
    const char *name = NULL;
    bool daemon = false;
    if (argc == 1) {
        h.code = stdin_is_input() ? COPY : READ;
        if (h.code == COPY)
            name = CLIP_TEXT;
    } else if (argc == 2 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
        usage(stdout);
        return 0;
    } else if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("clip " CLIP_VERSION);
        return 0;
    } else if (argc == 2 && !strcmp(argv[1], "daemon")) {
        daemon = true;
    } else if (!strcmp(argv[1], "push") || !strcmp(argv[1], "copy")) {
        h.code = !strcmp(argv[1], "push") ? PUSH : COPY;
        if (argc == 2)
            name = CLIP_TEXT;
        else if (argc == 4 && !strcmp(argv[2], "--type"))
            name = argv[3];
    } else if (!strcmp(argv[1], "list")) {
        if (argc == 2 || (argc == 3 && !strcmp(argv[2], "--json")))
            h.code = LIST;
        else if (argc == 3 && !strcmp(argv[2], "--menu"))
            h.code = MENU;
    } else if (!strcmp(argv[1], "get") && argc == 5 &&
               !strcmp(argv[3], "--type") && parse_id(argv[2], &h.id)) {
        h.code = GET;
        name = argv[4];
    } else if (!strcmp(argv[1], "restore") && argc == 3) {
        h.code = RESTORE;
        if (!strcmp(argv[2], "--from-menu")) {
            int menu = read_menu(&h.id);
            if (menu <= 0)
                return menu < 0;
        } else {
            parse_id(argv[2], &h.id);
        }
    } else if (!strcmp(argv[1], "clear")) {
        h.code = CLEAR;
    } else if (!strcmp(argv[1], "delete") && argc >= 3 && parse_id(argv[2], &h.id)) {
        h.code = DELETE;
    }
    if (name) {
        size_t len = strlen(name);
        if (!valid_name(name, len)) {
            fputs("clip: invalid format name\n", stderr);
            return 1;
        }
        h.name_len = (unsigned)len;
    }
    if (!daemon && !valid_request(h)) {
        usage(stderr);
        return 1;
    }
    if (h.code == CLEAR || h.code == DELETE) {
        int positional = h.code == CLEAR ? 2 : 3;
        if (argc == positional) {
            int confirmed = confirm_delete(h.id);
            if (confirmed <= 0)
                return confirmed < 0;
        } else if (argc != positional + 1 ||
                   (strcmp(argv[positional], "-y") && strcmp(argv[positional], "--yes"))) {
            usage(stderr);
            return 1;
        }
    }
    Config config;
    int result = 1;
    if (config_load(&config) == 0)
        result = daemon ? daemon_run(&config) : exchange(&config, h, name);
    config_free(&config);
    return result;
}
