#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    Atom target, type;
    unsigned char *data;
    size_t length;
    int width;
} Item;

static void fail(const char *message)
{
    fprintf(stderr, "x11-fixture: %s\n", message);
    exit(1);
}

static unsigned char *load(const char *path, size_t *size)
{
    FILE *file = fopen(path, "rb");
    if (!file || fseek(file, 0, SEEK_END))
        fail("cannot open payload");
    long length = ftell(file);
    if (length < 0 || fseek(file, 0, SEEK_SET))
        fail("cannot size payload");
    *size = (size_t)length;
    unsigned char *data = malloc(*size + 1);
    if (!data || fread(data, 1, *size, file) != *size)
        fail("cannot read payload");
    fclose(file);
    return data;
}

static void notify(Display *d, XSelectionRequestEvent r, Atom property)
{
    XEvent e = {.xselection = {.type = SelectionNotify, .display = d, .requestor = r.requestor,
                 .selection = r.selection, .target = r.target, .property = property, .time = r.time}};
    XSendEvent(d, r.requestor, False, NoEventMask, &e);
    XFlush(d);
}

static void increment(Display *d, const XSelectionRequestEvent *r, Atom property,
                      Atom incr, const Item *item)
{
    unsigned long size = item->length;
    XSelectInput(d, r->requestor, PropertyChangeMask);
    XChangeProperty(d, r->requestor, property, incr, 32, PropModeReplace,
                    (const unsigned char *)&size, 1);
    notify(d, *r, property);
    size_t offset = 0;
    for (;;) {
        XEvent event;
        XNextEvent(d, &event);
        if (event.type == SelectionClear)
            return;
        if (event.type != PropertyNotify || event.xproperty.window != r->requestor ||
            event.xproperty.atom != property || event.xproperty.state != PropertyDelete)
            continue;
        size_t count = item->length - offset;
        if (count > 65536)
            count = 65536;
        XChangeProperty(d, r->requestor, property, item->type, 8, PropModeReplace,
                        item->data + offset, (int)count);
        XFlush(d);
        if (!count)
            return;
        offset += count;
    }
}

static void owner(Display *d, Window window, int argc, char **argv)
{
    if (argc < 4 || argc % 2)
        fail("owner requires SELECTION MODE [FORMAT PATH]...");
    Atom selection = XInternAtom(d, argv[0], False);
    int count = (argc - 2) / 2;
    Atom targets = XInternAtom(d, "TARGETS", False);
    Atom incr = XInternAtom(d, "INCR", False);
    Atom *names = calloc((size_t)count + 1, sizeof *names);
    Item *items = calloc((size_t)count, sizeof *items);
    if (!names || !items)
        fail("allocation failed");
    names[0] = targets;
    for (int i = 0; i < count; i++) {
        const char *name = argv[2 + i * 2];
        Item *item = &items[i];
        names[i + 1] = item->target = XInternAtom(d, name, False);
        item->type = item->target;
        item->width = 8;
        item->data = load(argv[3 + i * 2], &item->length);
        if (!strcmp(name, "application/x-clip-test-u32")) {
            if (item->length != 4)
                fail("invalid 32-bit fixture");
            unsigned long value = 0;
            for (unsigned j = 0; j < 4; j++)
                value |= (unsigned long)item->data[j] << (8 * j);
            free(item->data);
            item->data = malloc(sizeof value);
            if (!item->data)
                fail("allocation failed");
            memcpy(item->data, &value, sizeof value);
            item->type = XA_CARDINAL;
            item->width = 32;
        }
    }
    XSetSelectionOwner(d, selection, window, CurrentTime);
    if (XGetSelectionOwner(d, selection) != window)
        fail("cannot own selection");
    puts("ready");
    fflush(stdout);
    Window held = None;
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == SelectionClear)
            break;
        if (e.type == DestroyNotify && e.xdestroywindow.window == held) {
            puts("cancelled");
            fflush(stdout);
            held = None;
        }
        if (e.type != SelectionRequest)
            continue;
        XSelectionRequestEvent r = e.xselectionrequest;
        Atom property = r.property ? r.property : r.target;
        if (r.target == targets) {
            XChangeProperty(d, r.requestor, property, XA_ATOM, 32, PropModeReplace,
                            (const unsigned char *)names, count + 1);
            notify(d, r, property);
            continue;
        }
        const Item *item = NULL;
        for (int i = 0; i < count; i++)
            if (items[i].target == r.target)
                item = &items[i];
        if (!item) {
            notify(d, r, None);
            continue;
        }
        if (!strcmp(argv[1], "hold") && item == &items[count - 1]) {
            held = r.requestor;
            XSelectInput(d, held, StructureNotifyMask);
            XSync(d, False);
            puts("reading");
            fflush(stdout);
            continue;
        }
        if (item->length > 65536 && item->width == 8) {
            increment(d, &r, property, incr, item);
            continue;
        }
        XChangeProperty(d, r.requestor, property, item->type, item->width, PropModeReplace,
                        item->data, (int)(item->length / (unsigned)(item->width / 8)));
        notify(d, r, property);
    }
    for (int i = 0; i < count; i++)
        free(items[i].data);
    free(items);
    free(names);
}

static void multiple(Display *d, Window window, int argc, char **argv)
{
    if (argc != 4)
        fail("multiple requires two FORMAT PATH pairs");
    Atom selection = XInternAtom(d, "CLIPBOARD", False);
    Atom target = XInternAtom(d, "MULTIPLE", False);
    Atom property = XInternAtom(d, "_CLIP_FIXTURE_PAIRS", False);
    Atom pair = XInternAtom(d, "ATOM_PAIR", False);
    Atom requested[] = {XInternAtom(d, argv[0], False), XInternAtom(d, "_CLIP_FIXTURE_0", False),
                        XInternAtom(d, argv[2], False), XInternAtom(d, "_CLIP_FIXTURE_1", False)};
    XChangeProperty(d, window, property, pair, 32, PropModeReplace,
                    (const unsigned char *)requested, 4);
    XConvertSelection(d, selection, target, property, window, CurrentTime);
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type != SelectionNotify)
            continue;
        if (e.xselection.property != property)
            fail("MULTIPLE request failed");
        break;
    }
    for (size_t i = 0; i < 4; i += 2) {
        Atom type;
        int width;
        unsigned long count, remaining;
        unsigned char *data;
        size_t expected_size;
        unsigned char *expected = load(argv[i + 1], &expected_size);
        if (XGetWindowProperty(d, window, requested[i + 1], 0, 4096, True, AnyPropertyType,
                               &type, &width, &count, &remaining, &data) != Success || remaining)
            fail("cannot read MULTIPLE property");
        if (!strcmp(argv[i], "application/x-clip-test-u32")) {
            unsigned long value = 0;
            for (unsigned j = 0; j < 4; j++)
                value |= (unsigned long)expected[j] << (8 * j);
            if (type != XA_CARDINAL || width != 32 || count != 1 ||
                (uint32_t)((unsigned long *)data)[0] != value)
                fail("wrong 32-bit MULTIPLE property");
        } else if (width != 8 || count != expected_size || memcmp(data, expected, count)) {
            fail("wrong MULTIPLE property");
        }
        free(expected);
        XFree(data);
    }
}

int main(int argc, char **argv)
{
    if (argc < 2)
        fail("expected owner or multiple");
    Display *d = XOpenDisplay(NULL);
    if (!d)
        fail("cannot open X11 display");
    Window window = XCreateSimpleWindow(d, DefaultRootWindow(d), 0, 0, 1, 1, 0, 0, 0);
    if (!strcmp(argv[1], "owner"))
        owner(d, window, argc - 2, argv + 2);
    else if (!strcmp(argv[1], "multiple"))
        multiple(d, window, argc - 2, argv + 2);
    else
        fail("unknown command");
    XCloseDisplay(d);
    return 0;
}
