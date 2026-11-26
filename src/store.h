#ifndef CLIP_STORE_H
#define CLIP_STORE_H

#include "clip.h"
#include <sqlite3.h>

typedef struct {
    sqlite3 *db;
    size_t max_entries, max_bytes;
} Store;

bool store_open(Store *store, const Config *config);
void store_close(Store *store);
bool store_save(Store *store, const Offer *offer, const char *source, uint64_t *id);
bool store_clear(Store *store);
/* 1 = deleted, 0 = missing, -1 = error. */
int store_delete(Store *store, uint64_t id);
bool store_list(Store *store, bool menu, Buffer *out);
/* 1 = found, 0 = missing, -1 = error. NULL name loads the whole offer. */
int store_load(Store *store, uint64_t id, const char *name, Offer *offer);

#endif
