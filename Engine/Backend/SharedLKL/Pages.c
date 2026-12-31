/* SPDX-License-Identifier: GPL-2.0-only OR GPL-3.0-only */
#include "Pages.h"
#include <pthread.h>
#include <stdlib.h>

enum { INVALID = -22, BUSY = -16, STALE = -116, FULL = -28, NO_MEMORY = -12, DENIED = -13, AGAIN = -11, UNSUPPORTED = -95 };

typedef struct {
    uint64_t token; /* 0: not in use */
    const void *writer, *reader;
    uint32_t encoding;
    struct { RKScanoutImage image; RKScanoutFiles kept; } images[RK_PAGE_IMAGES];
    uint32_t count, newest, held; /* images by number, 0 for none */
    uint64_t serial;
} Stream;

struct RKPages {
    pthread_mutex_t lock;
    RKScanoutForget forget;
    void *context;
    Stream streams[RK_PAGE_STREAMS];
};

RKPages *rk_pages_create(RKScanoutForget forget, void *context)
{
    RKPages *p = calloc(1, sizeof(*p));
    if (p) *p = (RKPages){.lock = PTHREAD_MUTEX_INITIALIZER, .forget = forget, .context = context};
    return p;
}

void rk_pages_destroy(RKPages *p) { free(p); }

/* With the lock. Another program's stream is as unknown as one that never was. */
static Stream *find(RKPages *p, uint64_t token)
{
    for (unsigned i = 0; token && i < RK_PAGE_STREAMS; ++i) if (p->streams[i].token == token) return &p->streams[i];
    return NULL;
}
static Stream *written(RKPages *p, const void *who, uint64_t token)
{
    Stream *s = find(p, token);
    return s && s->writer == who ? s : NULL;
}

static void end(RKPages *p, Stream *s)
{
    for (unsigned i = 0; i < s->count; ++i) if (p->forget) p->forget(p->context, &s->images[i].kept);
    *s = (Stream){0};
}

static int open_stream(RKPages *p, const void *who, uint64_t *token, uint32_t encoding)
{
    Stream *room = NULL;
    unsigned mine = 0;
    pthread_mutex_lock(&p->lock);
    for (unsigned i = 0; i < RK_PAGE_STREAMS; ++i) {
        Stream *s = &p->streams[i];
        if (!s->token) room = room ? room : s;
        else mine += s->writer == who;
    }
    const int rc = !room || mine >= RK_PAGE_STREAMS_EACH ? FULL : 0;
    if (!rc) {
        do arc4random_buf(token, sizeof(*token)); while (!*token || find(p, *token));
        *room = (Stream){.token = *token, .writer = who, .encoding = encoding};
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int rk_page_open(RKPages *p, const void *who, uint64_t *token) { return open_stream(p, who, token, 0); }
int rk_page_open_hdr(RKPages *p, const void *who, uint64_t *token) { return open_stream(p, who, token, RK_PAGE_HDR); }
int rk_page_open_sdr10(RKPages *p, const void *who, uint64_t *token) { return open_stream(p, who, token, RK_PAGE_SDR10); }

int rk_page_add(RKPages *p, const void *who, uint64_t token, const RKScanoutImage *image, const RKScanoutFiles *files, uint32_t *buffer)
{
    pthread_mutex_lock(&p->lock);
    Stream *s = written(p, who, token);
    /* One size for the whole stream: another size is another stream. */
    const int rc = !s ? STALE : s->count == RK_PAGE_IMAGES ? FULL :
        (image->fourcc == RK_PAGE_HDR) != !!s->encoding ? INVALID :
        s->count && (s->images[0].image.width != image->width || s->images[0].image.height != image->height ||
                     s->images[0].image.fourcc != image->fourcc) ? INVALID : 0;
    if (!rc) {
        s->images[s->count].image = *image;
        s->images[s->count].kept = *files;
        *buffer = ++s->count;
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int rk_page_show(RKPages *p, const void *who, uint64_t token, uint32_t buffer, uint32_t *busy)
{
    pthread_mutex_lock(&p->lock);
    Stream *s = written(p, who, token);
    const int rc = !s ? STALE : !buffer || buffer > s->count ? INVALID : buffer == s->newest || buffer == s->held ? BUSY : 0;
    if (!rc) {
        s->newest = buffer;
        ++s->serial;
        *busy = 1u << (buffer - 1) | (s->held ? 1u << (s->held - 1) : 0);
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int rk_page_close(RKPages *p, const void *who, uint64_t token)
{
    pthread_mutex_lock(&p->lock);
    Stream *s = written(p, who, token);
    if (s) end(p, s);
    pthread_mutex_unlock(&p->lock);
    return s ? 0 : STALE;
}

int rk_page_take(RKPages *p, const void *who, unsigned rank, uint64_t token, ReadyPagePicture *picture)
{
    if (rank != RK_SCANOUT_LIBRARY) return DENIED;
    pthread_mutex_lock(&p->lock);
    Stream *s = find(p, token);
    const int rc = !s ? STALE : s->reader && s->reader != who ? DENIED : !s->newest ? AGAIN : 0;
    if (!rc) {
        s->reader = who;
        s->held = s->newest;
        *picture = (ReadyPagePicture){.buffer = s->held, .width = s->images[0].image.width, .height = s->images[0].image.height,
                                      .reserved = s->encoding,
                                      .serial = s->serial};
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int rk_page_lend(RKPages *p, const void *who, unsigned rank, uint64_t token, uint32_t buffer, unsigned form,
                 RKScanoutFetch fetch, void *context, RKScanoutImage *description)
{
    if (rank != RK_SCANOUT_LIBRARY) return DENIED;
    if (form >= RK_SCANOUT_FORMS) return INVALID;
    pthread_mutex_lock(&p->lock);
    Stream *s = find(p, token);
    /* Only what it reads now: a name alone opens nothing. */
    int rc = !s ? STALE : s->reader != who || !buffer || s->held != buffer ? DENIED : 0;
    if (!rc) {
        const RKScanoutFiles *kept = &s->images[buffer - 1].kept;
        rc = kept->file[form] < 0 ? UNSUPPORTED : fetch(context, kept->task, kept->file[form]);
        if (!rc) {
            *description = s->images[buffer - 1].image;
            description->root = description->memory = 0; /* names of the program */
            description->file = 0;
        }
    }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

int rk_page_leave(RKPages *p, const void *who, unsigned rank, uint64_t token)
{
    if (rank != RK_SCANOUT_LIBRARY) return DENIED;
    pthread_mutex_lock(&p->lock);
    Stream *s = find(p, token);
    const int rc = !s ? STALE : s->reader != who ? DENIED : 0;
    if (!rc) { s->reader = NULL; s->held = 0; }
    pthread_mutex_unlock(&p->lock);
    return rc;
}

void rk_page_end(RKPages *p, const void *who)
{
    pthread_mutex_lock(&p->lock);
    for (unsigned i = 0; i < RK_PAGE_STREAMS; ++i) {
        Stream *s = &p->streams[i];
        if (s->token && s->writer == who) end(p, s);
        else if (s->reader == who) { s->reader = NULL; s->held = 0; }
    }
    pthread_mutex_unlock(&p->lock);
}
