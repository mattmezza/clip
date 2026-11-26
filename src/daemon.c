#include "backend.h"
#include "protocol.h"
#include "store.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define CLIENT_COUNT 16
#define CLIENT_TIMEOUT 15000
#define IO_CHUNK 65536

enum Phase { REQUEST_HEADER, REQUEST_NAME, REQUEST_BODY, WAITING, RESPONSE_HEADER, RESPONSE_BODY };

typedef struct {
    int fd;
    enum Phase phase;
    Header request;
    unsigned char header[HEADER_SIZE];
    char name[CLIP_NAME_MAX + 1];
    Buffer body;
    size_t offset;
    uint64_t deadline;
} Client;

typedef struct {
    Backend *backend;
    Store store;
    const Config *config;
} Daemon;

static volatile sig_atomic_t stopping;

static void stop(int signal)
{
    (void)signal;
    stopping = 1;
}

static void captured(void *context, const char *source, const Offer *offer)
{
    Daemon *d = context;
    uint64_t id;
    if (!store_save(&d->store, offer, source, &id))
        fputs("clip: could not save clipboard offer\n", stderr);
}

static void reply(Client *c, enum Status status, enum Body kind, uint64_t id, Buffer body)
{
    buf_free(&c->body);
    c->body = body;
    c->phase = RESPONSE_HEADER;
    c->offset = 0;
    c->deadline = now_ms() + CLIENT_TIMEOUT;
    encode_header(c->header, (Header){.code = status, .kind = kind, .id = id, .size = body.len});
}

static void error_reply(Client *c, enum Status status, const char *message)
{
    Buffer body = {0};
    buf_puts(&body, message);
    reply(c, status, ERROR_TEXT, 0, body);
}

static void live_reply(void *context, const Format *format, const char *error)
{
    Client *c = context;
    if (error) {
        error_reply(c, UNAVAILABLE, error);
        return;
    }
    Buffer body = {0};
    if (format->bytes.len) {
        body = (Buffer){.data = xmalloc(format->bytes.len), .len = format->bytes.len,
                        .cap = format->bytes.len};
        memcpy(body.data, format->bytes.data, body.len);
    }
    reply(c, OK, BINARY, 0, body);
}

static void save_request(Daemon *d, Client *c)
{
    Offer offer = {0};
    Format format = {.name = xstrdup(c->name), .unit = 8, .bytes = c->body};
    c->body = (Buffer){0};
    offer_add(&offer, format);
    bool copy = c->request.code == COPY;
    uint64_t id;
    if (!store_save(&d->store, &offer, copy ? "copy" : "push", &id))
        error_reply(c, FAILED, "could not save clip");
    else if (copy && !backend_publish(d->backend, &offer))
        error_reply(c, FAILED, "clip was saved but could not be published");
    else
        reply(c, OK, NO_BODY, id, (Buffer){0});
    offer_free(&offer);
}

static void load_request(Daemon *d, Client *c)
{
    bool get = c->request.code == GET;
    Offer offer = {0};
    int result = store_load(&d->store, c->request.id, get ? c->name : NULL, &offer);
    if (result < 0) {
        error_reply(c, FAILED, "could not load clip");
    } else if (result == 0) {
        error_reply(c, NOT_FOUND, get ? "clip or format not found" : "clip not found");
    } else if (get) {
        Buffer body = offer.formats[0].bytes;
        offer.formats[0].bytes = (Buffer){0};
        reply(c, OK, BINARY, c->request.id, body);
    } else if (backend_publish(d->backend, &offer)) {
        reply(c, OK, NO_BODY, c->request.id, (Buffer){0});
    } else {
        error_reply(c, FAILED, "could not publish clip");
    }
    offer_free(&offer);
}

static void handle_request(Daemon *d, Client *c)
{
    switch (c->request.code) {
    case PUSH:
    case COPY:
        save_request(d, c);
        break;
    case LIST:
    case MENU: {
        bool menu = c->request.code == MENU;
        Buffer body = {0};
        if (store_list(&d->store, menu, &body)) {
            reply(c, OK, menu ? MENU_LINES : JSON, 0, body);
        } else {
            buf_free(&body);
            error_reply(c, FAILED, "could not list history");
        }
        break;
    }
    case GET:
    case RESTORE:
        load_request(d, c);
        break;
    case READ:
        c->phase = WAITING;
        c->deadline = now_ms() + d->config->timeout_ms + CLIENT_TIMEOUT;
        if (!backend_read(d->backend, live_reply, c))
            error_reply(c, UNAVAILABLE, "clipboard read already in progress");
        break;
    case CLEAR:
        if (store_clear(&d->store)) {
            backend_cancel_captures(d->backend);
            reply(c, OK, NO_BODY, 0, (Buffer){0});
        } else {
            error_reply(c, FAILED, "could not clear history");
        }
        break;
    case DELETE: {
        int result = store_delete(&d->store, c->request.id);
        if (result < 0)
            error_reply(c, FAILED, "could not delete clip");
        else if (result == 0)
            error_reply(c, NOT_FOUND, "clip not found");
        else
            reply(c, OK, NO_BODY, c->request.id, (Buffer){0});
        break;
    }
    }
}

static bool receive_client(Daemon *d, Client *c)
{
    if (c->phase == REQUEST_BODY) {
        unsigned char chunk[IO_CHUNK];
        size_t remaining = (size_t)c->request.size - c->body.len;
        ssize_t got = read(c->fd, chunk, remaining < sizeof chunk ? remaining : sizeof chunk);
        if (got <= 0)
            return got < 0 && (errno == EAGAIN || errno == EINTR);
        c->deadline = now_ms() + CLIENT_TIMEOUT;
        buf_add(&c->body, chunk, (size_t)got, (size_t)c->request.size);
        if (c->body.len == c->request.size)
            handle_request(d, c);
        return true;
    }

    void *data = c->phase == REQUEST_HEADER ? (void *)c->header : c->name;
    size_t len = c->phase == REQUEST_HEADER ? HEADER_SIZE : c->request.name_len;
    ssize_t got = read(c->fd, (unsigned char *)data + c->offset, len - c->offset);
    if (got <= 0)
        return got < 0 && (errno == EAGAIN || errno == EINTR);
    c->deadline = now_ms() + CLIENT_TIMEOUT;
    c->offset += (size_t)got;
    if (c->offset != len)
        return true;
    c->offset = 0;
    if (c->phase == REQUEST_HEADER) {
        if (!decode_header(c->header, &c->request) || !valid_request(c->request)) {
            error_reply(c, INVALID, "invalid request or protocol version");
        } else if (c->request.size > d->config->max_entry_bytes) {
            error_reply(c, INVALID, "clip exceeds the entry size limit");
        } else if (c->request.name_len) {
            c->phase = REQUEST_NAME;
        } else {
            handle_request(d, c);
        }
    } else {
        c->name[len] = 0;
        if (!valid_name(c->name, len) || ((c->request.code == COPY || c->request.code == PUSH) &&
                                         sensitive(c->name))) {
            error_reply(c, INVALID, "invalid or sensitive format");
        } else if (c->request.size) {
            c->phase = REQUEST_BODY;
        } else {
            handle_request(d, c);
        }
    }
    return true;
}

static bool send_client(Client *c)
{
    bool header = c->phase == RESPONSE_HEADER;
    const unsigned char *data = header ? c->header : c->body.data;
    size_t len = (header ? HEADER_SIZE : c->body.len) - c->offset;
    ssize_t sent = write(c->fd, data + c->offset, len < IO_CHUNK ? len : IO_CHUNK);
    if (sent <= 0)
        return sent < 0 && (errno == EAGAIN || errno == EINTR);
    c->deadline = now_ms() + CLIENT_TIMEOUT;
    c->offset += (size_t)sent;
    if ((size_t)sent != len)
        return true;
    if (header && c->body.len) {
        c->phase = RESPONSE_BODY;
        c->offset = 0;
        return true;
    }
    return false;
}

static void close_client(Daemon *d, Client *c)
{
    if (c->phase == WAITING)
        backend_cancel_read(d->backend, c);
    close(c->fd);
    c->fd = -1;
    buf_free(&c->body);
}

static void accept_client(int listener, Client clients[CLIENT_COUNT])
{
    int fd = accept4(listener, NULL, NULL, SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0)
        return;
    struct ucred peer;
    socklen_t len = sizeof peer;
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 && peer.uid == geteuid()) {
        for (size_t i = 0; i < CLIENT_COUNT; i++) {
            if (clients[i].fd < 0) {
                clients[i] = (Client){.fd = fd, .deadline = now_ms() + CLIENT_TIMEOUT};
                return;
            }
        }
    }
    close(fd);
}

static int service_loop(Daemon *d, int listener)
{
    Client clients[CLIENT_COUNT] = {0};
    struct pollfd fds[CLIENT_COUNT + 2] = {{.fd = listener, .events = POLLIN},
                                          {.fd = backend_fd(d->backend), .events = POLLIN}};
    for (size_t i = 0; i < CLIENT_COUNT; i++)
        clients[i].fd = -1;
    int result = 0;
    while (!stopping) {
        backend_dispatch(d->backend);
        int delay = backend_timeout(d->backend);
        if (delay < 0 || delay > 1000)
            delay = 1000;
        uint64_t now = now_ms();
        for (size_t i = 0; i < CLIENT_COUNT; i++) {
            Client *c = &clients[i];
            fds[i + 2] = (struct pollfd){.fd = c->fd};
            if (c->fd < 0)
                continue;
            fds[i + 2].events = c->phase < WAITING ? POLLIN : c->phase > WAITING ? POLLOUT : 0;
            uint64_t ms = c->deadline > now ? c->deadline - now : 0;
            if (ms < (unsigned)delay)
                delay = (int)ms;
        }
        if (poll(fds, CLIENT_COUNT + 2, delay) < 0) {
            if (errno == EINTR)
                continue;
            perror("clip: poll");
            result = 1;
            break;
        }
        if ((fds[0].revents | fds[1].revents) & (POLLERR | POLLHUP | POLLNVAL)) {
            fputs("clip: service connection closed\n", stderr);
            result = 1;
            break;
        }
        if (fds[1].revents & POLLIN)
            backend_dispatch(d->backend);
        now = now_ms();
        for (size_t i = 0; i < CLIENT_COUNT; i++) {
            Client *c = &clients[i];
            short events = fds[i + 2].revents;
            if (c->fd < 0)
                continue;
            if (now >= c->deadline || (events & (POLLERR | POLLNVAL)) ||
                ((events & POLLIN) && c->phase < WAITING && !receive_client(d, c)) ||
                ((events & POLLOUT) && c->phase > WAITING && !send_client(c)) ||
                (events & POLLHUP))
                close_client(d, c);
        }
        if (fds[0].revents & POLLIN)
            accept_client(listener, clients);
    }
    for (size_t i = 0; i < CLIENT_COUNT; i++)
        if (clients[i].fd >= 0)
            close_client(d, &clients[i]);
    return result;
}

static int lock_socket(const char *path)
{
    size_t len = strlen(path);
    char *name = xmalloc(len + sizeof ".lock");
    memcpy(name, path, len);
    memcpy(name + len, ".lock", sizeof ".lock");
    int fd = open(name, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    free(name);
    if (fd < 0)
        return -1;
    struct stat st;
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        (st.st_mode & 0077)) {
        close(fd);
        errno = EACCES;
        return -1;
    }
    if (flock(fd, LOCK_EX | LOCK_NB) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int remove_stale_socket(const struct sockaddr_un *address)
{
    struct stat st;
    if (lstat(address->sun_path, &st) < 0)
        return errno == ENOENT ? 0 : -1;
    if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid()) {
        errno = EACCES;
        return -1;
    }
    int probe = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (probe < 0)
        return -1;
    int connected = connect(probe, (const struct sockaddr *)address, sizeof *address);
    int error = errno;
    close(probe);
    if (connected == 0 || error != ECONNREFUSED) {
        errno = EADDRINUSE;
        return -1;
    }
    return unlink(address->sun_path);
}

int daemon_run(const Config *config)
{
    umask(0077);
    struct sockaddr_un address;
    if (!socket_address(config->socket, &address)) {
        fputs("clip: socket path is too long\n", stderr);
        return 1;
    }
    if (private_parent(config->socket) < 0) {
        perror("clip: socket directory");
        return 1;
    }
    int lock = lock_socket(config->socket);
    if (lock < 0) {
        perror("clip: lock socket (is the daemon already running?)");
        return 1;
    }

    Daemon d = {.config = config};
    int listener = -1, result = 1;
    bool bound = false;
    BackendOptions options = {.max_bytes = config->max_entry_bytes,
                              .timeout_ms = config->timeout_ms,
                              .clipboard = config->clipboard, .primary = config->primary,
                              .exclude_formats = config->exclude_formats,
                              .exclude_offers = config->exclude_offers};
    d.backend = backend_open(&options, captured, &d);
    if (!d.backend)
        goto done;
    if (!store_open(&d.store, config)) {
        fputs("clip: could not initialize the history database\n", stderr);
        goto done;
    }
    listener = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (listener < 0 || remove_stale_socket(&address) < 0 ||
        bind(listener, (struct sockaddr *)&address, sizeof address) < 0) {
        perror("clip: bind socket");
        goto done;
    }
    bound = true;
    if (chmod(config->socket, 0600) < 0 || listen(listener, CLIENT_COUNT) < 0) {
        perror("clip: listen on socket");
        goto done;
    }
    struct sigaction action = {.sa_handler = stop};
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, NULL);
    sigaction(SIGTERM, &action, NULL);
    result = service_loop(&d, listener);

done:
    if (listener >= 0)
        close(listener);
    if (bound)
        unlink(config->socket);
    close(lock);
    backend_close(d.backend);
    store_close(&d.store);
    return result;
}
