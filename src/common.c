#include "clip.h"

#include <errno.h>
#include <fnmatch.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

void *xrealloc(void *ptr, size_t size)
{
    ptr = realloc(ptr, size ? size : 1);
    if (!ptr) {
        fputs("clip: out of memory\n", stderr);
        exit(1);
    }
    return ptr;
}

void *xmalloc(size_t size)
{
    return xrealloc(NULL, size);
}

char *xstrdup(const char *s)
{
    size_t len = strlen(s) + 1;
    return memcpy(xmalloc(len), s, len);
}

uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000 + (uint64_t)ts.tv_nsec / 1000000;
}

bool parse_uint(const char *s, uint64_t *out)
{
    if (*s < '0' || *s > '9')
        return false;
    char *end;
    errno = 0;
    unsigned long long value = strtoull(s, &end, 10);
    if (errno || *end)
        return false;
    *out = value;
    return true;
}

void buf_free(Buffer *b)
{
    free(b->data);
    *b = (Buffer){0};
}

bool buf_add(Buffer *b, const void *data, size_t len, size_t limit)
{
    if (b->len > limit || len > limit - b->len)
        return false;
    size_t needed = b->len + len;
    if (needed > b->cap) {
        size_t capacity = b->cap ? b->cap : 256;
        while (capacity < needed)
            capacity *= 2;
        b->cap = capacity < limit ? capacity : limit;
        b->data = xrealloc(b->data, b->cap);
    }
    if (len)
        memcpy(b->data + b->len, data, len);
    b->len = needed;
    return true;
}

bool buf_puts(Buffer *b, const char *s)
{
    return buf_add(b, s, strlen(s), CLIP_LIST_MAX);
}

static size_t utf8(const unsigned char *s, size_t left, uint32_t *code)
{
    uint32_t lead = s[0];
    if (lead < 0x80) {
        *code = lead;
        return 1;
    }
    if (lead < 0xc2 || lead > 0xf4)
        return 0;
    size_t width = lead < 0xe0 ? 2 : lead < 0xf0 ? 3 : 4;
    if (left < width)
        return 0;
    uint32_t value = lead & (0x7f >> width);
    for (size_t i = 1; i < width; i++) {
        if ((s[i] & 0xc0) != 0x80)
            return 0;
        value = (value << 6) | (s[i] & 0x3f);
    }
    if ((width == 3 && value < 0x800) || (width == 4 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        return 0;
    *code = value;
    return width;
}

static bool control(uint32_t code)
{
    return code < 0x20 || (code >= 0x7f && code <= 0x9f) ||
           code == 0x061c || (code >= 0x200e && code <= 0x200f) ||
           (code >= 0x2028 && code <= 0x202e) || (code >= 0x2066 && code <= 0x2069);
}

bool valid_name(const char *s, size_t len)
{
    if (!len || len > CLIP_NAME_MAX)
        return false;
    for (size_t i = 0; i < len;) {
        uint32_t code;
        size_t width = utf8((const unsigned char *)s + i, len - i, &code);
        if (!width || control(code))
            return false;
        i += width;
    }
    return true;
}

bool buf_json(Buffer *b, const char *s)
{
    if (!buf_puts(b, "\""))
        return false;
    for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
        if (*p == '"' || *p == '\\') {
            unsigned char escaped[] = {'\\', *p};
            if (!buf_add(b, escaped, sizeof escaped, CLIP_LIST_MAX))
                return false;
        } else if (*p < 0x20) {
            char escaped[7];
            snprintf(escaped, sizeof escaped, "\\u%04x", (unsigned)*p);
            if (!buf_puts(b, escaped))
                return false;
        } else if (!buf_add(b, p, 1, CLIP_LIST_MAX)) {
            return false;
        }
    }
    return buf_puts(b, "\"");
}

void offer_free(Offer *offer)
{
    for (size_t i = 0; i < offer->count; i++) {
        free(offer->formats[i].name);
        free(offer->formats[i].wire_type);
        buf_free(&offer->formats[i].bytes);
    }
    free(offer->formats);
    *offer = (Offer){0};
}

void offer_add(Offer *offer, Format format)
{
    if (offer->count == offer->cap) {
        offer->cap = offer->cap ? offer->cap * 2 : 8;
        offer->formats = xrealloc(offer->formats, offer->cap * sizeof format);
    }
    offer->formats[offer->count++] = format;
    offer->size += format.bytes.len;
}

enum TextKind text_kind(const Format *f)
{
    if (f->unit != 8)
        return NOT_TEXT;
    const char *type = f->wire_type ? f->wire_type : f->name;
    if (!strcmp(type, "STRING"))
        return LATIN1_TEXT;
    if (!strcmp(type, "COMPOUND_TEXT"))
        return OTHER_TEXT;
    if (!strcasecmp(type, "text/plain;charset=iso-8859-1"))
        return LATIN1_TEXT;
    if (!strcmp(type, "UTF8_STRING") || !strcasecmp(type, CLIP_TEXT) ||
        !strcasecmp(type, "text/plain; charset=utf-8") ||
        !strcasecmp(type, "text/plain") || !strcmp(type, "TEXT"))
        return UTF8_TEXT;
    return NOT_TEXT;
}

unsigned format_priority(const char *name)
{
    static const char *const targets[] = {
        CLIP_TEXT, "UTF8_STRING", "text/plain; charset=utf-8", "text/plain",
        "TEXT", "STRING", "COMPOUND_TEXT", "text/uri-list"
    };
    for (unsigned i = 0; i < sizeof targets / sizeof *targets; i++)
        if (!strcasecmp(name, targets[i]))
            return i;
    return (unsigned)(sizeof targets / sizeof *targets);
}

const Format *offer_preferred(const Offer *offer)
{
    const Format *preferred = NULL;
    unsigned rank = UINT32_MAX;
    for (size_t i = 0; i < offer->count; i++) {
        const Format *f = &offer->formats[i];
        unsigned priority = format_priority(f->name);
        if (priority < rank) {
            rank = priority;
            preferred = f;
        }
    }
    return preferred;
}

char *offer_preview(const Offer *offer)
{
    const Format *f = offer_preferred(offer);
    if (!f)
        return xstrdup("");
    enum TextKind kind = text_kind(f);
    if (kind == NOT_TEXT && !strcmp(f->name, "text/uri-list"))
        kind = UTF8_TEXT;
    if (kind == NOT_TEXT || kind == OTHER_TEXT)
        return xstrdup(f->name);

    unsigned char result[100 * 5 + 4];
    size_t len = 0, cursor = 0;
    bool pending_space = false;
    for (unsigned chars = 0; cursor < f->bytes.len && chars < 100;) {
        const unsigned char *data = f->bytes.data + cursor;
        uint32_t code = *data;
        size_t width = kind == LATIN1_TEXT ? 1 : utf8(data, f->bytes.len - cursor, &code);
        cursor += width ? width : 1;
        if (width && (control(code) || code == ' ')) {
            pending_space = len > 0;
        } else {
            if (pending_space)
                result[len++] = ' ';
            pending_space = false;
            if (!width) {
                memcpy(result + len, "\xef\xbf\xbd", 3);
                len += 3;
            } else if (kind == LATIN1_TEXT && code >= 0x80) {
                result[len++] = (unsigned char)(0xc0 | (code >> 6));
                result[len++] = (unsigned char)(0x80 | (code & 0x3f));
            } else {
                memcpy(result + len, data, width);
                len += width;
            }
            chars++;
        }
        /* Preview work stays bounded even for huge all-whitespace clips. */
        if (cursor >= 4096)
            break;
    }
    if (cursor < f->bytes.len) {
        memcpy(result + len, "\xe2\x80\xa6", 3);
        len += 3;
    }
    result[len] = 0;
    return xstrdup((const char *)result);
}

bool matches(const char *patterns, const char *name)
{
    if (!patterns)
        return false;
    const char *start = patterns;
    while (*start) {
        size_t len = strcspn(start, ",");
        const char *next = start + len;
        while (len && (*start == ' ' || *start == '\t')) {
            start++;
            len--;
        }
        while (len && (start[len - 1] == ' ' || start[len - 1] == '\t'))
            len--;
        if (len && len <= CLIP_NAME_MAX) {
            char glob[CLIP_NAME_MAX + 1];
            memcpy(glob, start, len);
            glob[len] = 0;
            if (!fnmatch(glob, name, 0))
                return true;
        }
        start = *next ? next + 1 : next;
    }
    return false;
}

bool sensitive(const char *name)
{
    static const char *const hints[] = {
        "x-kde-passwordManagerHint", "application/x-keepassxc",
        "org.nspasteboard.ConcealedType", "ExcludeClipboardContentFromMonitorProcessing"
    };
    for (size_t i = 0; i < sizeof hints / sizeof *hints; i++)
        if (!strcasecmp(name, hints[i]))
            return true;
    return false;
}
