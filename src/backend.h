#ifndef CLIP_BACKEND_H
#define CLIP_BACKEND_H

#include "clip.h"

typedef struct Backend Backend;

typedef struct {
    size_t max_bytes;
    unsigned timeout_ms;
    bool clipboard, primary;
    const char *exclude_formats, *exclude_offers;
} BackendOptions;

typedef void (*CaptureCallback)(void *, const char *source, const Offer *);
typedef void (*ReadCallback)(void *, const Format *, const char *error);

Backend *backend_open(const BackendOptions *, CaptureCallback, void *);
void backend_close(Backend *);
int backend_fd(const Backend *);
void backend_dispatch(Backend *);
int backend_timeout(const Backend *);
void backend_cancel_captures(Backend *);
bool backend_publish(Backend *, Offer *); /* Takes ownership on success. */
bool backend_read(Backend *, ReadCallback, void *);
void backend_cancel_read(Backend *, void *);

#endif
