#include "backend.h"

#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xfixes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct {
    Atom atom;
    char *name;
} Target;

typedef struct {
    Window window, owner;
    Atom selection, requested, wire;
    Time time;
    uint64_t deadline;
    Target *targets;
    size_t index, count;
    Buffer bytes;
    Offer offer;
    unsigned unit;
    bool incremental, probing, done, checked;
    const char *error;
} Capture;

typedef struct {
    Atom target, type;
    const Format *format;
} PublishedTarget;

typedef struct {
    Offer offer;
    Time time;
    PublishedTarget *targets;
    size_t count, refs;
} Publication;

typedef struct Outgoing {
    struct Outgoing *next;
    Window requestor;
    Atom property;
    const PublishedTarget *target;
    Publication *publication;
    size_t offset;
    uint64_t deadline;
} Outgoing;

typedef struct {
    Atom type;
    int unit;
    unsigned long items, remaining;
    unsigned char *data;
} Property;

struct Backend {
    Display *display;
    Window window;
    Atom clipboard, targets, incr, multiple, timestamp, atom_pair, property, clock;
    int fixes_event;
    size_t chunk;
    Capture captures[2], live;
    Publication *publication;
    Outgoing *outgoing;
    size_t outgoing_count;
    BackendOptions options;
    CaptureCallback on_capture;
    ReadCallback on_read;
    void *context, *read_context;
};

static int x_error(Display *display, XErrorEvent *event)
{
    (void)display;
    /* Requestors and owners may destroy their windows during a transfer. */
    if (event->error_code != BadWindow && event->error_code != BadAtom &&
        event->error_code != BadMatch)
        fprintf(stderr, "clip: X11 request failed (code %u)\n", event->error_code);
    return 0;
}

static Window make_window(Backend *b)
{
    return XCreateWindow(b->display, DefaultRootWindow(b->display), 0, 0, 1, 1, 0,
                         0, InputOnly, CopyFromParent, 0, NULL);
}

static Property get_property(Backend *b, Window window, Atom property, size_t limit, bool erase)
{
    Property p = {0};
    if (XGetWindowProperty(b->display, window, property, 0, (long)((limit + 3) / 4),
                           erase, AnyPropertyType, &p.type, &p.unit, &p.items,
                           &p.remaining, &p.data) != Success)
        p.type = None;
    return p;
}

static uint32_t unpack(const unsigned char *data, unsigned unit)
{
    uint32_t result = 0;
    for (unsigned i = 0; i < unit / 8; i++)
        result |= (uint32_t)data[i] << (8 * i);
    return result;
}

static bool append_property(Buffer *bytes, const Property *p, size_t limit)
{
    if (p->remaining || (p->unit != 8 && p->unit != 16 && p->unit != 32))
        return false;
    size_t width = (unsigned)p->unit / 8;
    if (bytes->len > limit || p->items > (limit - bytes->len) / width)
        return false;
    if (p->unit == 8)
        return buf_add(bytes, p->data, p->items, limit);

    /* Xlib expands 32-bit properties to unsigned long. Keep packed little-endian
       elements in the store so data is independent of the daemon architecture. */
    for (size_t i = 0; i < p->items; i++) {
        unsigned long item = p->unit == 16 ? ((const unsigned short *)p->data)[i] :
                                            ((const unsigned long *)p->data)[i];
        unsigned char packed[4];
        for (size_t j = 0; j < width; j++)
            packed[j] = (unsigned char)(item >> (8 * j));
        buf_add(bytes, packed, width, limit);
    }
    return true;
}

static void capture_reset(Backend *b, Capture *c)
{
    if (c->window)
        XDestroyWindow(b->display, c->window);
    for (size_t i = 0; i < c->count; i++)
        free(c->targets[i].name);
    free(c->targets);
    offer_free(&c->offer);
    buf_free(&c->bytes);
    *c = (Capture){0};
}

static void request(Backend *b, Capture *c, Atom target)
{
    c->requested = target;
    c->incremental = false;
    c->wire = None;
    c->unit = 0;
    buf_free(&c->bytes);
    XConvertSelection(b->display, c->selection, target, b->property, c->window, c->time);
    XFlush(b->display);
}

static void begin_capture(Backend *b, Capture *c, Atom selection, Window owner, Time time)
{
    capture_reset(b, c);
    c->window = make_window(b);
    c->owner = owner;
    c->selection = selection;
    c->time = time;
    c->deadline = now_ms() + b->options.timeout_ms;
    c->probing = true;
    XSelectInput(b->display, c->window, PropertyChangeMask);
    request(b, c, b->targets);
}

/* These targets control selection transfer, modify the owner, or return XIDs
   whose meaning is limited to the current display or owner's lifetime. */
static bool reserved_target(const char *name)
{
    static const char *const reserved[] = {
        "TARGETS", "TIMESTAMP", "MULTIPLE", "INCR", "SAVE_TARGETS", "DELETE",
        "INSERT_SELECTION", "INSERT_PROPERTY", "PIXMAP", "BITMAP", "DRAWABLE",
        "WINDOW", "COLORMAP", "ATOM_PAIR", "NULL", "LENGTH", "LIST_LENGTH",
        "CHARACTER_POSITION", "LINE_NUMBER", "SPAN", "OWNER_OS", "CLIENT_WINDOW",
        "PROCESS", "HOST_NAME", "USER", "CLASS", "NAME", "_NET_MAX_SELECTION_SIZE",
        "XdndDirectSave0", "application/x-qt-image"
    };
    for (size_t i = 0; i < sizeof reserved / sizeof *reserved; i++)
        if (!strcmp(name, reserved[i]))
            return true;
    return false;
}

static bool portable_type(const char *name)
{
    static const char *const local[] = {
        "ATOM", "ATOM_PAIR", "WINDOW", "DRAWABLE", "PIXMAP", "BITMAP", "COLORMAP",
        "CURSOR", "FONT", "VISUALID", "GCONTEXT", "RESOURCE_MANAGER"
    };
    for (size_t i = 0; i < sizeof local / sizeof *local; i++)
        if (!strcmp(name, local[i]))
            return false;
    return true;
}

static bool add_target(Backend *b, Capture *c, Atom atom)
{
    if (!atom)
        return true;
    for (size_t i = 0; i < c->count; i++)
        if (c->targets[i].atom == atom)
            return true;
    char *name = XGetAtomName(b->display, atom);
    if (!name)
        return true;
    bool live = c == &b->live;
    bool denied = sensitive(name) || (!live && matches(b->options.exclude_offers, name));
    if (!denied && valid_name(name, strlen(name)) && !reserved_target(name) &&
        (live || !matches(b->options.exclude_formats, name)))
        c->targets[c->count++] = (Target){atom, xstrdup(name)};
    XFree(name);
    return !denied;
}

static unsigned priority(const char *name)
{
    static const char *const order[] = {
        CLIP_TEXT, "UTF8_STRING", "text/plain", "TEXT", "STRING", "COMPOUND_TEXT", "text/uri-list"
    };
    for (size_t i = 0; i < sizeof order / sizeof *order; i++)
        if (!strcasecmp(name, order[i]))
            return (unsigned)i;
    return (unsigned)(sizeof order / sizeof *order);
}

static void prefer_text(Capture *c)
{
    /* Promote the few recognized text types while preserving offer order otherwise. */
    size_t pos = 0;
    for (unsigned rank = 0; rank < 7; rank++) {
        for (size_t i = pos; i < c->count; i++) {
            if (priority(c->targets[i].name) != rank)
                continue;
            Target target = c->targets[i];
            memmove(c->targets + pos + 1, c->targets + pos, (i - pos) * sizeof target);
            c->targets[pos++] = target;
        }
    }
}

static void advance_capture(Backend *b, Capture *c)
{
    if (c->index < c->count && !(c == &b->live && c->offer.count))
        request(b, c, c->targets[c->index].atom);
    else
        c->done = true;
}

static void finish_targets(Backend *b, Capture *c, bool available)
{
    c->probing = false;
    if (!available) {
        static const char *const fallback[] = {"UTF8_STRING", "text/plain", "STRING"};
        c->targets = xmalloc(sizeof fallback / sizeof *fallback * sizeof *c->targets);
        for (size_t i = 0; i < sizeof fallback / sizeof *fallback; i++)
            if (!add_target(b, c, XInternAtom(b->display, fallback[i], False)))
                goto excluded;
    } else {
        if (c->wire != XA_ATOM || c->unit != 32) {
            c->error = "invalid clipboard target list";
            c->done = true;
            return;
        }
        size_t count = c->bytes.len / 4;
        c->targets = xmalloc(count * sizeof *c->targets);
        for (size_t i = 0; i < count; i++)
            if (!add_target(b, c, unpack(c->bytes.data + i * 4, 32)))
                goto excluded;
    }
    if (c == &b->live)
        prefer_text(c);
    advance_capture(b, c);
    return;

excluded:
    c->error = "clipboard offer is excluded";
    c->done = true;
}

static void finish_representation(Backend *b, Capture *c, bool available)
{
    if (c->probing) {
        finish_targets(b, c, available);
        return;
    }
    if (available) {
        char *wire = XGetAtomName(b->display, c->wire);
        if (wire && valid_name(wire, strlen(wire)) && portable_type(wire)) {
            Format format = {.name = xstrdup(c->targets[c->index].name),
                             .wire_type = xstrdup(wire), .unit = c->unit, .bytes = c->bytes};
            offer_add(&c->offer, format);
            c->bytes = (Buffer){0};
        }
        if (wire)
            XFree(wire);
    }
    c->index++;
    advance_capture(b, c);
}

static void receive_property(Backend *b, Capture *c, bool initial)
{
    size_t limit = c->probing ? CLIP_FORMATS_MAX * 4u : b->options.max_bytes - c->offer.size;
    size_t remaining = limit - c->bytes.len;
    /* Even a zero-byte data budget must be able to read the INCR header. */
    Property p = get_property(b, c->window, b->property, remaining < 4 ? 4 : remaining, true);
    if (p.type == None) {
        XFree(p.data);
        return;
    }
    if (initial && p.type == b->incr) {
        c->incremental = p.unit == 32 && p.items == 1 && !p.remaining &&
                         ((unsigned long *)p.data)[0] <= remaining;
        if (!c->incremental) {
            c->done = true;
            c->error = "clipboard transfer exceeds its limit or is invalid";
        }
    } else if (p.type == b->incr ||
               (c->wire && (c->wire != p.type || c->unit != (unsigned)p.unit)) ||
               !append_property(&c->bytes, &p, limit)) {
        c->done = true;
        c->error = "clipboard transfer exceeds its limit or is invalid";
    } else {
        c->wire = p.type;
        c->unit = (unsigned)p.unit;
        if (initial || p.items == 0)
            finish_representation(b, c, true);
    }
    XFree(p.data);
}

static void selection_notify(Backend *b, Capture *c, const XSelectionEvent *e)
{
    if (e->target != c->requested || e->selection != c->selection || c->incremental)
        return;
    if (e->property == None)
        finish_representation(b, c, false);
    else if (e->property == b->property)
        receive_property(b, c, true);
}

static void release_publication(Publication *p)
{
    if (p && --p->refs == 0) {
        free(p->targets);
        offer_free(&p->offer);
        free(p);
    }
}

static void add_published_target(Publication *p, Atom target, Atom type, const Format *f)
{
    for (size_t i = 0; i < p->count; i++)
        if (p->targets[i].target == target)
            return;
    p->targets[p->count++] = (PublishedTarget){target, type, f};
}

static Bool is_clock_event(Display *display, XEvent *event, XPointer context)
{
    (void)display;
    Backend *b = (Backend *)context;
    return event->type == PropertyNotify && event->xproperty.window == b->window &&
           event->xproperty.atom == b->clock && event->xproperty.state == PropertyNewValue;
}

static Time server_time(Backend *b)
{
    XEvent e;
    XChangeProperty(b->display, b->window, b->clock, XA_INTEGER, 8, PropModeReplace, NULL, 0);
    XIfEvent(b->display, &e, is_clock_event, (XPointer)b);
    return e.xproperty.time;
}

bool backend_publish(Backend *b, Offer *offer)
{
    Publication *p = xmalloc(sizeof *p);
    *p = (Publication){.refs = 1, .offer = *offer,
                       .targets = xmalloc((offer->count + 4) * sizeof *p->targets)};
    const Format *utf = NULL;
    for (size_t i = 0; i < offer->count; i++) {
        const Format *f = &offer->formats[i];
        if (reserved_target(f->name) || sensitive(f->name))
            continue;
        Atom target = XInternAtom(b->display, f->name, False);
        Atom type = f->wire_type ? XInternAtom(b->display, f->wire_type, False) : target;
        add_published_target(p, target, type, f);
        if (!utf && text_kind(f) == UTF8_TEXT)
            utf = f;
    }
    if (utf) {
        Atom utf8 = XInternAtom(b->display, "UTF8_STRING", False);
        add_published_target(p, utf8, utf8, utf);
        add_published_target(p, XInternAtom(b->display, CLIP_TEXT, False),
                             XInternAtom(b->display, CLIP_TEXT, False), utf);
        Atom plain = XInternAtom(b->display, "text/plain", False);
        add_published_target(p, plain, plain, utf);
        add_published_target(p, XInternAtom(b->display, "TEXT", False), utf8, utf);
    }
    if (p->count) {
        p->time = server_time(b);
        XSetSelectionOwner(b->display, b->clipboard, b->window, p->time);
        if (XGetSelectionOwner(b->display, b->clipboard) == b->window) {
            release_publication(b->publication);
            b->publication = p;
            *offer = (Offer){0};
            return true;
        }
    }
    p->offer = (Offer){0};
    release_publication(p);
    return false;
}

static void write_data(Backend *b, Window window, Atom property, const PublishedTarget *target,
                       size_t offset, size_t len)
{
    const Format *f = target->format;
    const unsigned char *data = len ? f->bytes.data + offset : NULL;
    size_t count = len / (f->unit / 8);
    void *wide = NULL;
    if (f->unit == 16 && len) {
        unsigned short *items = wide = xmalloc(count * sizeof *items);
        for (size_t i = 0; i < count; i++)
            items[i] = (unsigned short)unpack(data + i * 2, 16);
    } else if (f->unit == 32 && len) {
        unsigned long *items = wide = xmalloc(count * sizeof *items);
        for (size_t i = 0; i < count; i++)
            items[i] = unpack(data + i * 4, 32);
    }
    XChangeProperty(b->display, window, property, target->type, (int)f->unit,
                    PropModeReplace, wide ? wide : data, (int)count);
    free(wide);
}

static void remove_outgoing(Backend *b, Outgoing **link, bool destroyed)
{
    Outgoing *old = *link;
    Window window = old->requestor;
    *link = old->next;
    b->outgoing_count--;
    release_publication(old->publication);
    free(old);
    if (destroyed)
        return;
    for (const Outgoing *it = b->outgoing; it; it = it->next)
        if (it->requestor == window)
            return;
    XSelectInput(b->display, window, NoEventMask);
}

static bool serve_target(Backend *b, Window window, Atom target, Atom property)
{
    if (!property || window == b->window)
        return false;
    for (const Outgoing *it = b->outgoing; it; it = it->next)
        if (it->requestor == window && it->property == property)
            return false;

    Publication *p = b->publication;
    if (target == b->targets) {
        Atom *atoms = xmalloc((p->count + 3) * sizeof *atoms);
        atoms[0] = b->targets;
        atoms[1] = b->multiple;
        atoms[2] = b->timestamp;
        for (size_t i = 0; i < p->count; i++)
            atoms[i + 3] = p->targets[i].target;
        XChangeProperty(b->display, window, property, XA_ATOM, 32, PropModeReplace,
                        (const unsigned char *)atoms, (int)p->count + 3);
        free(atoms);
        return true;
    }
    if (target == b->timestamp) {
        XChangeProperty(b->display, window, property, XA_INTEGER, 32, PropModeReplace,
                        (const unsigned char *)&p->time, 1);
        return true;
    }
    for (size_t i = 0; i < p->count; i++) {
        const PublishedTarget *f = &p->targets[i];
        if (f->target != target)
            continue;
        size_t len = f->format->bytes.len;
        if (len <= b->chunk) {
            write_data(b, window, property, f, 0, len);
            return true;
        }
        if (b->outgoing_count >= 64)
            return false;
        Outgoing *transfer = xmalloc(sizeof *transfer);
        *transfer = (Outgoing){.next = b->outgoing, .requestor = window, .property = property,
                               .target = f, .publication = p,
                               .deadline = now_ms() + b->options.timeout_ms};
        p->refs++;
        b->outgoing = transfer;
        b->outgoing_count++;
        XSelectInput(b->display, window, PropertyChangeMask | StructureNotifyMask);
        unsigned long length = len;
        XChangeProperty(b->display, window, property, b->incr, 32, PropModeReplace,
                        (const unsigned char *)&length, 1);
        return true;
    }
    return false;
}

static bool serve_multiple(Backend *b, Window window, Atom property)
{
    Property p = get_property(b, window, property, CLIP_FORMATS_MAX * 8u, false);
    bool ok = (p.type == b->atom_pair || p.type == XA_ATOM) && p.unit == 32 &&
              !p.remaining && p.items % 2 == 0;
    if (ok) {
        Atom *pairs = (Atom *)p.data;
        for (size_t i = 0; i < p.items; i += 2)
            if (pairs[i + 1] == property || !serve_target(b, window, pairs[i], pairs[i + 1]))
                pairs[i + 1] = None;
        XChangeProperty(b->display, window, property, b->atom_pair, 32, PropModeReplace,
                        p.data, (int)p.items);
    }
    XFree(p.data);
    return ok;
}

static void selection_request(Backend *b, const XSelectionRequestEvent *e)
{
    Atom property = e->property ? e->property : e->target;
    bool ok = false;
    if (b->publication && e->selection == b->clipboard && e->owner == b->window &&
        (!e->time || (int32_t)(e->time - b->publication->time) >= 0)) {
        ok = e->target == b->multiple ? e->property && serve_multiple(b, e->requestor, property) :
                                        serve_target(b, e->requestor, e->target, property);
    }
    XEvent notify = {.xselection = {.type = SelectionNotify, .display = b->display,
                     .requestor = e->requestor, .selection = e->selection,
                     .target = e->target, .time = e->time, .property = ok ? property : None}};
    XSendEvent(b->display, e->requestor, False, NoEventMask, &notify);
}

static void outgoing_next(Backend *b, const XPropertyEvent *event)
{
    for (Outgoing **link = &b->outgoing; *link; link = &(*link)->next) {
        Outgoing *out = *link;
        if (out->requestor != event->window || out->property != event->atom)
            continue;
        size_t len = out->target->format->bytes.len - out->offset;
        if (len > b->chunk)
            len = b->chunk;
        write_data(b, out->requestor, out->property, out->target, out->offset, len);
        if (len) {
            out->offset += len;
            out->deadline = now_ms() + b->options.timeout_ms;
        } else {
            remove_outgoing(b, link, false);
        }
        return;
    }
}

static void owner_changed(Backend *b, const XFixesSelectionNotifyEvent *e)
{
    if (b->live.window && b->live.selection == e->selection) {
        b->live.error = "clipboard changed during read";
        b->live.done = true;
    }
    bool clipboard = e->selection == b->clipboard;
    if (clipboard && e->owner != b->window && b->publication &&
        XGetSelectionOwner(b->display, b->clipboard) != b->window) {
        release_publication(b->publication);
        b->publication = NULL;
    }
    Capture *c = &b->captures[clipboard ? 0 : 1];
    capture_reset(b, c);
    if (e->owner && e->owner != b->window &&
        (clipboard ? b->options.clipboard : b->options.primary))
        begin_capture(b, c, e->selection, e->owner, e->timestamp);
}

static void capture_event(Backend *b, Capture *c, const XEvent *event)
{
    if (!c->window || c->done)
        return;
    if (event->type == SelectionNotify && event->xselection.requestor == c->window)
        selection_notify(b, c, &event->xselection);
    if (event->type == PropertyNotify && event->xproperty.window == c->window &&
        event->xproperty.atom == b->property && event->xproperty.state == PropertyNewValue &&
        c->incremental)
        receive_property(b, c, false);
}

static void process_event(Backend *b, const XEvent *event)
{
    if (event->type == b->fixes_event + XFixesSelectionNotify) {
        owner_changed(b, (const XFixesSelectionNotifyEvent *)event);
    } else if (event->type == SelectionRequest) {
        selection_request(b, &event->xselectionrequest);
    } else if (event->type == PropertyNotify && event->xproperty.state == PropertyDelete) {
        outgoing_next(b, &event->xproperty);
    } else if (event->type == DestroyNotify) {
        Outgoing **link = &b->outgoing;
        while (*link) {
            if ((*link)->requestor == event->xdestroywindow.window)
                remove_outgoing(b, link, true);
            else
                link = &(*link)->next;
        }
    } else {
        capture_event(b, &b->captures[0], event);
        capture_event(b, &b->captures[1], event);
        capture_event(b, &b->live, event);
    }
}

static void check_capture(Backend *b, Capture *c, uint64_t now)
{
    if (!c->window)
        return;
    if (!c->done && now >= c->deadline) {
        c->done = true;
        c->error = "clipboard transfer timed out";
    }
    if (c->done && !c->checked && !c->error) {
        /* The round trip also queues XFixes notifications for same-owner recopy.
           Dispatch those before committing the finished offer. */
        c->checked = true;
        if (XGetSelectionOwner(b->display, c->selection) != c->owner)
            c->error = "clipboard changed during read";
    }
}

void backend_dispatch(Backend *b)
{
    uint64_t now;
    do {
        while (XPending(b->display)) {
            XEvent event;
            XNextEvent(b->display, &event);
            process_event(b, &event);
        }
        now = now_ms();
        check_capture(b, &b->captures[0], now);
        check_capture(b, &b->captures[1], now);
        check_capture(b, &b->live, now);
    } while (XPending(b->display));

    for (size_t i = 0; i < 2; i++) {
        Capture *c = &b->captures[i];
        if (c->done) {
            if (!c->error && c->offer.count)
                b->on_capture(b->context, i == 0 ? "clipboard" : "primary", &c->offer);
            capture_reset(b, c);
        }
    }
    if (b->live.done) {
        const Format *format = offer_preferred(&b->live.offer);
        const char *error = b->live.error;
        if (!format && !error)
            error = "clipboard has no supported data";
        b->on_read(b->read_context, error ? NULL : format, error);
        capture_reset(b, &b->live);
    }

    Outgoing **link = &b->outgoing;
    while (*link) {
        if (now >= (*link)->deadline)
            remove_outgoing(b, link, false);
        else
            link = &(*link)->next;
    }
    XFlush(b->display);
}

int backend_timeout(const Backend *b)
{
    const Capture *captures[] = {&b->captures[0], &b->captures[1], &b->live};
    uint64_t deadline = UINT64_MAX;
    for (size_t i = 0; i < sizeof captures / sizeof *captures; i++)
        if (captures[i]->window && captures[i]->deadline < deadline)
            deadline = captures[i]->deadline;
    for (const Outgoing *out = b->outgoing; out; out = out->next)
        if (out->deadline < deadline)
            deadline = out->deadline;
    uint64_t now = now_ms();
    return deadline == UINT64_MAX ? -1 : deadline <= now ? 0 : (int)(deadline - now);
}

bool backend_read(Backend *b, ReadCallback callback, void *context)
{
    if (b->live.window)
        return false;
    Window owner = XGetSelectionOwner(b->display, b->clipboard);
    if (!owner) {
        callback(context, NULL, "clipboard is empty");
    } else if (owner == b->window && b->publication) {
        callback(context, offer_preferred(&b->publication->offer), NULL);
    } else {
        b->on_read = callback;
        b->read_context = context;
        begin_capture(b, &b->live, b->clipboard, owner, CurrentTime);
    }
    return true;
}

void backend_cancel_read(Backend *b, void *context)
{
    if (b->live.window && b->read_context == context)
        capture_reset(b, &b->live);
}

Backend *backend_open(const BackendOptions *options, CaptureCallback callback, void *context)
{
    Display *display = XOpenDisplay(NULL);
    if (!display) {
        fputs("clip: cannot open X11 display\n", stderr);
        return NULL;
    }
    int event, error, major = 2, minor = 0;
    if (!XFixesQueryExtension(display, &event, &error) ||
        !XFixesQueryVersion(display, &major, &minor) || major < 2) {
        fputs("clip: XFixes 2 or later is required\n", stderr);
        XCloseDisplay(display);
        return NULL;
    }
    XSetErrorHandler(x_error);
    Backend *b = xmalloc(sizeof *b);
    *b = (Backend){.display = display, .fixes_event = event, .options = *options,
                   .on_capture = callback, .context = context};
    b->window = make_window(b);
    XSelectInput(display, b->window, PropertyChangeMask);
    const char *names[] = {"CLIPBOARD", "TARGETS", "INCR", "MULTIPLE", "TIMESTAMP", "ATOM_PAIR",
                           "_CLIP_DATA", "_CLIP_CLOCK"};
    Atom atoms[sizeof names / sizeof *names];
    XInternAtoms(display, (char **)names, (int)(sizeof atoms / sizeof *atoms), False, atoms);
    b->clipboard = atoms[0];
    b->targets = atoms[1];
    b->incr = atoms[2];
    b->multiple = atoms[3];
    b->timestamp = atoms[4];
    b->atom_pair = atoms[5];
    b->property = atoms[6];
    b->clock = atoms[7];
    size_t limit = (size_t)(XMaxRequestSize(display) - 32) * 4;
    b->chunk = (limit < 65536 ? limit : 65536) & ~(size_t)3;
    unsigned mask = XFixesSetSelectionOwnerNotifyMask | XFixesSelectionWindowDestroyNotifyMask |
                    XFixesSelectionClientCloseNotifyMask;
    XFixesSelectSelectionInput(display, b->window, b->clipboard, mask);
    if (options->primary)
        XFixesSelectSelectionInput(display, b->window, XA_PRIMARY, mask);
    XSync(display, False);
    return b;
}

int backend_fd(const Backend *b)
{
    return ConnectionNumber(b->display);
}

void backend_close(Backend *b)
{
    if (!b)
        return;
    while (b->outgoing)
        remove_outgoing(b, &b->outgoing, true);
    release_publication(b->publication);
    capture_reset(b, &b->captures[0]);
    capture_reset(b, &b->captures[1]);
    capture_reset(b, &b->live);
    XCloseDisplay(b->display);
    free(b);
}
