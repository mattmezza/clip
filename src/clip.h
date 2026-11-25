#ifndef CLIP_H
#define CLIP_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define CLIP_TEXT "text/plain;charset=utf-8"
#define CLIP_NAME_MAX 1024
#define CLIP_FORMATS_MAX 4096
#define CLIP_BYTES_MAX (512u * 1024 * 1024)
#define CLIP_LIST_MAX (128u * 1024 * 1024)

typedef struct {
    unsigned char *data;
    size_t len, cap;
} Buffer;

typedef struct {
    char *name;
    char *wire_type;
    unsigned unit;
    Buffer bytes;
} Format;

typedef struct {
    Format *formats;
    size_t count, cap, size;
} Offer;

typedef struct {
    char *database, *socket;
    char *exclude_formats, *exclude_offers;
    size_t max_entries, max_bytes, max_entry_bytes;
    unsigned timeout_ms;
    bool clipboard, primary;
} Config;

enum TextKind { NOT_TEXT, UTF8_TEXT, LATIN1_TEXT, OTHER_TEXT };

void *xmalloc(size_t size);
void *xrealloc(void *ptr, size_t size);
char *xstrdup(const char *s);
uint64_t now_ms(void);
bool parse_uint(const char *s, uint64_t *out);
bool valid_name(const char *s, size_t len);
void buf_free(Buffer *b);
bool buf_add(Buffer *b, const void *data, size_t len, size_t limit);
bool buf_puts(Buffer *b, const char *s);
bool buf_json(Buffer *b, const char *s);
void offer_free(Offer *offer);
void offer_add(Offer *offer, Format format);
const Format *offer_find(const Offer *offer, const char *name);
const Format *offer_preferred(const Offer *offer);
enum TextKind text_kind(const Format *f);
char *offer_preview(const Offer *offer);
bool matches(const char *patterns, const char *name);
bool sensitive(const char *name);
int config_load(Config *config);
void config_free(Config *config);
int private_parent(const char *path);
int daemon_run(const Config *config);

#endif
