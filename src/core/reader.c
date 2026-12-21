#include "reader.h"
#include "common.h"
#include "net.h"

#include <pthread.h>
#include <stdio.h>
#ifdef __vita__
#include <psp2/io/fcntl.h>
#include <psp2/kernel/threadmgr.h>
#include <psp2/kernel/threadmgr/lw_cond.h>
#include <psp2/kernel/threadmgr/lw_mutex.h>
#endif
#include <stdlib.h>
#include <string.h>

#define CHUNK     (256 * 1024)
#define NSLOTS    32          /* 8 MiB cache */
#define AHEAD     16          /* 4 MiB read-ahead */
#define MAX_HDR   16
#define MAX_RETRY 4

/* Locking. reader_read() is called from SceAvPlayer's own native threads,
 * which pthread-embedded does not know about: pthread_cond_wait() crashes
 * there. On the Vita we therefore use kernel lightweight mutex/cond objects,
 * which work from any thread. The host build (tests) uses pthreads. */
#ifdef __vita__
typedef struct {
    SceKernelLwMutexWork m;
    SceKernelLwCondWork c;
    int ok;
} RSync;
static int rs_init(RSync *s) {
    if (sceKernelCreateLwMutex(&s->m, "nuvio_reader", 0, 0, NULL) < 0) return -1;
    if (sceKernelCreateLwCond(&s->c, "nuvio_reader_cv", 0, &s->m, NULL) < 0) {
        sceKernelDeleteLwMutex(&s->m);
        return -1;
    }
    s->ok = 1;
    return 0;
}
static void rs_destroy(RSync *s) {
    if (!s->ok) return;
    sceKernelDeleteLwCond(&s->c);
    sceKernelDeleteLwMutex(&s->m);
    s->ok = 0;
}
static void rs_lock(RSync *s) { sceKernelLockLwMutex(&s->m, 1, NULL); }
static void rs_unlock(RSync *s) { sceKernelUnlockLwMutex(&s->m, 1); }
static void rs_wait(RSync *s) { sceKernelWaitLwCond(&s->c, NULL); }
static void rs_broadcast(RSync *s) { sceKernelSignalLwCondAll(&s->c); }
#else
typedef struct {
    pthread_mutex_t m;
    pthread_cond_t c;
    int ok;
} RSync;
static int rs_init(RSync *s) {
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->c, NULL);
    s->ok = 1;
    return 0;
}
static void rs_destroy(RSync *s) {
    if (!s->ok) return;
    pthread_mutex_destroy(&s->m);
    pthread_cond_destroy(&s->c);
    s->ok = 0;
}
static void rs_lock(RSync *s) { pthread_mutex_lock(&s->m); }
static void rs_unlock(RSync *s) { pthread_mutex_unlock(&s->m); }
static void rs_wait(RSync *s) { pthread_cond_wait(&s->c, &s->m); }
static void rs_broadcast(RSync *s) { pthread_cond_broadcast(&s->c); }
#endif

typedef struct {
    int64_t idx;     /* chunk index, -1 = empty */
    int valid;
    int filling;
    uint32_t len;
    uint64_t last_used;
    uint8_t *data;
} Slot;

struct Reader {
    int local_file;
#ifdef __vita__
    SceUID local;
#else
    FILE *local;
#endif
    char *url;
    HttpHeader hdrs[MAX_HDR];
    char *hdr_store[MAX_HDR * 2];
    int nhdr;
    uint64_t total;

    RSync sync;
    Slot slots[NSLOTS];
    uint64_t tick;
    int64_t want;       /* chunk a reader is blocked on, -1 none */
    int64_t last_req;   /* playback position (chunk) */
    int waiting;
    int quit;
    int error;
    int refs;

    HttpStream *hs;     /* owned by fetcher; pointer published under lock for abort */
    uint64_t hs_pos;    /* next byte the open stream will deliver */
};

/* quit is read outside the lock by the fetcher while it does network I/O */
static int is_quit(Reader *r) { return __atomic_load_n(&r->quit, __ATOMIC_ACQUIRE); }
static void set_quit(Reader *r) { __atomic_store_n(&r->quit, 1, __ATOMIC_RELEASE); }

static void reader_destroy(Reader *r) {
#ifdef __vita__
    if (r->local_file && r->local >= 0) sceIoClose(r->local);
#else
    if (r->local) fclose(r->local);
#endif
    if (r->hs) hs_close(r->hs);
    for (int i = 0; i < NSLOTS; i++) free(r->slots[i].data);
    for (int i = 0; i < r->nhdr * 2; i++) free(r->hdr_store[i]);
    free(r->url);
    rs_destroy(&r->sync);
    free(r);
}

static void unref_locked_and_maybe_free(Reader *r) {
    int left = --r->refs;
    rs_unlock(&r->sync);
    if (left == 0) reader_destroy(r);
}

static Slot *find_slot(Reader *r, int64_t idx) {
    for (int i = 0; i < NSLOTS; i++)
        if (r->slots[i].idx == idx && (r->slots[i].valid || r->slots[i].filling)) return &r->slots[i];
    return NULL;
}

static int in_window(Reader *r, int64_t idx) {
    return idx >= r->last_req && idx <= r->last_req + AHEAD;
}

static Slot *pick_victim(Reader *r) {
    Slot *best = NULL;
    for (int i = 0; i < NSLOTS; i++) {
        Slot *s = &r->slots[i];
        if (s->filling) continue;
        if (!s->valid) return s;
        if (in_window(r, s->idx) || s->idx == r->want) continue;
        if (!best || s->last_used < best->last_used) best = s;
    }
    return best;
}

/* (Re)open the HTTP stream so it delivers byte `off` next. Unlocked. */
static int seek_stream(Reader *r, uint64_t off) {
    if (r->hs && r->hs_pos == off) return 0;
    rs_lock(&r->sync);
    HttpStream *old = r->hs;
    r->hs = NULL;
    int quit = is_quit(r);
    rs_unlock(&r->sync);
    if (old) hs_close(old);
    if (quit) return -1;
    int status = 0;
    uint64_t total = 0, start = 0;
    HttpStream *s = hs_open(r->url, r->hdrs, r->nhdr, off, &status, &total, &start);
    if (!s) return -1;
    if (start != off) {
        /* server ignored Range: skip forward (slow, but correct) */
        if (start > off) { hs_close(s); return -1; }
        uint8_t *tmp = malloc(64 * 1024);
        if (!tmp) { hs_close(s); return -1; }
        uint64_t skip = off - start;
        while (skip > 0) {
            int n = hs_read(s, tmp, skip > 65536 ? 65536 : (size_t)skip);
            if (n <= 0 || is_quit(r)) { free(tmp); hs_close(s); return -1; }
            skip -= (uint64_t)n;
        }
        free(tmp);
    }
    rs_lock(&r->sync);
    if (is_quit(r)) {
        rs_unlock(&r->sync);
        hs_close(s);
        return -1;
    }
    r->hs = s;
    r->hs_pos = off;
    rs_unlock(&r->sync);
    return 0;
}

static int fill_chunk(Reader *r, Slot *slot, int64_t idx, uint32_t *len_out) {
    uint64_t off = (uint64_t)idx * CHUNK;
    uint32_t want = CHUNK;
    if (off + want > r->total) want = (uint32_t)(r->total - off);
    for (int attempt = 0; attempt < MAX_RETRY; attempt++) {
        if (is_quit(r)) return -1;
        if (seek_stream(r, off) != 0) continue;
        uint32_t got = 0;
        while (got < want) {
            int n = hs_read(r->hs, slot->data + got, want - got);
            if (n <= 0) break;
            got += (uint32_t)n;
        }
        r->hs_pos = off + got;
        if (got == want) {
            *len_out = got;
            return 0;
        }
        /* broken connection: force reopen from the chunk start */
        r->hs_pos = (uint64_t)-1;
    }
    return -1;
}

static void *fetcher(void *arg) {
    Reader *r = arg;
    rs_lock(&r->sync);
    while (!is_quit(r)) {
        int64_t target = -1;
        if (r->want >= 0 && !find_slot(r, r->want)) target = r->want;
        else {
            for (int k = 0; k <= AHEAD; k++) {
                int64_t c = r->last_req + k;
                if ((uint64_t)c * CHUNK >= r->total) break;
                if (!find_slot(r, c)) { target = c; break; }
            }
        }
        if (target < 0) {
            rs_wait(&r->sync);
            continue;
        }
        Slot *slot = pick_victim(r);
        if (!slot) {
            rs_wait(&r->sync);
            continue;
        }
        slot->idx = target;
        slot->valid = 0;
        slot->filling = 1;
        rs_unlock(&r->sync);

        uint32_t len = 0;
        int ok = fill_chunk(r, slot, target, &len) == 0;

        rs_lock(&r->sync);
        slot->filling = 0;
        if (ok) {
            slot->valid = 1;
            slot->len = len;
            slot->last_used = ++r->tick;
        } else {
            slot->idx = -1;
            if (!is_quit(r)) r->error = 1;
        }
        rs_broadcast(&r->sync);
        if (r->error) break;
    }
    rs_broadcast(&r->sync);
    unref_locked_and_maybe_free(r);
    return NULL;
}

static Reader *reader_new(char *err, int errlen) {
    Reader *r = calloc(1, sizeof *r);
    if (!r) { snprintf(err, errlen, "Out of memory"); return NULL; }
    if (rs_init(&r->sync) != 0) {
        snprintf(err, errlen, "Could not create stream lock");
        free(r);
        return NULL;
    }
    r->want = -1;
    r->refs = 1;
    return r;
}

Reader *reader_open_file(const char *path, char *err, int errlen) {
    Reader *r = reader_new(err, errlen);
    if (!r) return NULL;
    r->local_file = 1;
    int64_t size = -1;
#ifdef __vita__
    r->local = sceIoOpen(path, SCE_O_RDONLY, 0);
    if (r->local >= 0) size = sceIoLseek(r->local, 0, SCE_SEEK_END);
#else
    r->local = fopen(path, "rb");
    if (r->local && fseeko(r->local, 0, SEEK_END) == 0) size = ftello(r->local);
#endif
    if (size <= 0) {
        snprintf(err, errlen, "Local video could not be read");
        reader_destroy(r);
        return NULL;
    }
    r->total = (uint64_t)size;
    return r;
}

Reader *reader_open(const char *url, char **hdr_names, char **hdr_values, int nhdr,
                    char *err, int errlen) {
    Reader *r = reader_new(err, errlen);
    if (!r) return NULL;
    r->url = xstrdup(url);
    for (int i = 0; i < nhdr && r->nhdr < MAX_HDR; i++) {
        if (!hdr_names[i] || !hdr_values[i]) continue;
        r->hdr_store[r->nhdr * 2] = xstrdup(hdr_names[i]);
        r->hdr_store[r->nhdr * 2 + 1] = xstrdup(hdr_values[i]);
        r->hdrs[r->nhdr].name = r->hdr_store[r->nhdr * 2];
        r->hdrs[r->nhdr].value = r->hdr_store[r->nhdr * 2 + 1];
        r->nhdr++;
    }
    for (int i = 0; i < NSLOTS; i++) {
        r->slots[i].idx = -1;
        r->slots[i].data = malloc(CHUNK);
        if (!r->slots[i].data) {
            snprintf(err, errlen, "Out of memory");
            reader_destroy(r);
            return NULL;
        }
    }

    int status = 0;
    uint64_t total = 0, start = 0;
    HttpStream *s = hs_open(url, r->hdrs, r->nhdr, 0, &status, &total, &start);
    if (!s) {
        if (status > 0) snprintf(err, errlen, "Server returned HTTP %d", status);
        else snprintf(err, errlen, "Could not connect (error 0x%08X)", (unsigned)status);
        vn_plog("reader: initial request failed, status %d", status);
        reader_destroy(r);
        return NULL;
    }
    if (total == 0) {
        hs_close(s);
        snprintf(err, errlen, "The server didn't say how long this stream is");
        reader_destroy(r);
        return NULL;
    }
    vn_plog("reader: HTTP %d, content size %llu bytes", status, (unsigned long long)total);
    r->hs = s;
    r->hs_pos = start;
    r->total = total;

    pthread_t t;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, 128 * 1024);
    r->refs = 2; /* caller + fetcher */
    if (pthread_create(&t, &attr, fetcher, r) != 0) {
        pthread_attr_destroy(&attr);
        snprintf(err, errlen, "Could not start network thread");
        r->refs = 1;
        reader_destroy(r);
        return NULL;
    }
    pthread_attr_destroy(&attr);
    pthread_detach(t);
    return r;
}

uint64_t reader_size(Reader *r) {
    return r ? r->total : 0;
}

int reader_read(Reader *r, uint8_t *buf, uint64_t pos, uint32_t len) {
    if (!r) return -1;
    uint32_t copied = 0;
    rs_lock(&r->sync);
    if (r->local_file) {
        int n = 0;
        if (is_quit(r)) n = -1;
        else if (pos < r->total) {
#ifdef __vita__
            if (sceIoLseek(r->local, (SceOff)pos, SCE_SEEK_SET) < 0) n = -1;
            else n = sceIoRead(r->local, buf, len);
#else
            if (fseeko(r->local, (off_t)pos, SEEK_SET) != 0) n = -1;
            else {
                n = (int)fread(buf, 1, len, r->local);
                if (!n && ferror(r->local)) n = -1;
            }
#endif
        }
        rs_unlock(&r->sync);
        return n;
    }
    while (copied < len) {
        if (is_quit(r) || r->error) break;
        if (pos >= r->total) break;
        int64_t c = (int64_t)(pos / CHUNK);
        if (c != r->last_req) {
            r->last_req = c;
            rs_broadcast(&r->sync); /* read-ahead window moved */
        }
        Slot *s = find_slot(r, c);
        if (s && s->valid) {
            uint32_t off = (uint32_t)(pos - (uint64_t)c * CHUNK);
            if (off >= s->len) break;
            uint32_t n = s->len - off;
            if (n > len - copied) n = len - copied;
            memcpy(buf + copied, s->data + off, n);
            s->last_used = ++r->tick;
            copied += n;
            pos += n;
            continue;
        }
        r->want = c;
        r->waiting = 1;
        rs_broadcast(&r->sync);
        rs_wait(&r->sync);
    }
    r->want = -1;
    r->waiting = 0;
    int err = r->error || is_quit(r);
    rs_unlock(&r->sync);
    if (copied > 0) return (int)copied;
    return err ? -1 : 0;
}

int reader_is_waiting(Reader *r) {
    if (!r) return 0;
    rs_lock(&r->sync);
    int w = r->waiting;
    rs_unlock(&r->sync);
    return w;
}

void reader_signal_quit(Reader *r) {
    if (!r) return;
    rs_lock(&r->sync);
    set_quit(r);
    if (r->hs) hs_abort(r->hs);
    rs_broadcast(&r->sync);
    rs_unlock(&r->sync);
}

void reader_release(Reader *r) {
    if (!r) return;
    rs_lock(&r->sync);
    set_quit(r);
    if (r->hs) hs_abort(r->hs);
    rs_broadcast(&r->sync);
    unref_locked_and_maybe_free(r);
}

float reader_buffered_frac(Reader *r) {
    if (!r || r->total == 0) return 0.0f;
    if (r->local_file) return 1.0f;
    rs_lock(&r->sync);
    int64_t c = r->last_req;
    uint64_t end = (uint64_t)c * CHUNK;
    for (int k = 0; k <= NSLOTS; k++) {
        Slot *sl = find_slot(r, c + k);
        if (!sl || !sl->valid) break;
        end = (uint64_t)(c + k) * CHUNK + sl->len;
    }
    rs_unlock(&r->sync);
    float f = (float)end / (float)r->total;
    return f > 1.0f ? 1.0f : f;
}
