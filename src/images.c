/* Network image cache: download + decode (stb_image, inside Astro) on worker
 * threads, downscale to the size asked for, upload as AsImage on the main
 * thread in img_pump(). Eviction is least-recently-used. */
#include "vn.h"
#include "net.h"

#include <pthread.h>
#include "webp/decode.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>


#define MAX_ENTRIES 90
#define WORKERS     3
#define UPLOADS_PER_FRAME 2
#define STALE_FRAMES 90

typedef enum { E_QUEUED, E_LOADING, E_DECODED, E_READY, E_FAILED } EState;

typedef struct {
    int used;
    char *key;      /* url#max */
    char *url;
    int max_side;
    int tw, th;     /* > 0: crop to exactly tw x th and round the corners (cover art) */
    EState st;
    uint8_t *px;
    int w, h;
    AsImage *img;
    unsigned last;
    float fade;     /* 1 -> 0 after upload */
} Entry;

static Entry g_e[MAX_ENTRIES];
static unsigned g_frame = 1;
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_quit, g_playing;

void img_playback(int active) {
    pthread_mutex_lock(&g_mu);
    g_playing = active;
    if (!active) pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}
static AsImage *g_free_list[MAX_ENTRIES];
static int g_nfree;

static Entry *find(const char *key) {
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_e[i].used && !strcmp(g_e[i].key, key)) return &g_e[i];
    return NULL;
}

static Entry *next_job(void) {
    Entry *best = NULL;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        Entry *e = &g_e[i];
        if (!e->used || e->st != E_QUEUED || g_frame - e->last > STALE_FRAMES) continue;
        /* newest first; on a tie, backdrops before posters */
        if (!best || e->last > best->last || (e->last == best->last && !e->tw && best->tw)) best = e;
    }
    return best;
}

/* integer box downscale so the longer side is <= max_side */
static uint8_t *shrink(uint8_t *px, int w, int h, int max_side, int *ow, int *oh) {
    int f = 1;
    while ((w / f > max_side || h / f > max_side) && f < 16) f++;
    if (f == 1) { *ow = w; *oh = h; return px; }
    int nw = w / f, nh = h / f;
    uint8_t *out = malloc((size_t)nw * nh * 4);
    if (!out) { *ow = w; *oh = h; return px; }
    for (int y = 0; y < nh; y++)
        for (int x = 0; x < nw; x++) {
            unsigned s[4] = { 0, 0, 0, 0 };
            for (int dy = 0; dy < f; dy++) {
                const uint8_t *p = px + ((size_t)(y * f + dy) * w + (size_t)x * f) * 4;
                for (int dx = 0; dx < f; dx++, p += 4) { s[0] += p[0]; s[1] += p[1]; s[2] += p[2]; s[3] += p[3]; }
            }
            uint8_t *o = out + ((size_t)y * nw + x) * 4;
            for (int c = 0; c < 4; c++) o[c] = (uint8_t)(s[c] / (unsigned)(f * f));
        }
    *ow = nw;
    *oh = nh;
    return out;
}

static int local_download_art(const char *url) {
    const char *prefix = "file://ux0:data/video/";
    if (!str_starts_with(url, prefix)) return 0;
    const char *leaf = url + strlen(prefix);
    size_t length = strlen(leaf);
    return length > 4 && !strpbrk(leaf, "/\\:") && !strcmp(leaf + length - 4, ".art");
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        Entry *e;
        while (!g_quit && (g_playing || !(e = next_job()))) pthread_cond_wait(&g_cv, &g_mu);
        if (g_quit) { pthread_mutex_unlock(&g_mu); break; }
        e->st = E_LOADING;
        char *key = xstrdup(e->key), *url = xstrdup(e->url);
        int max_side = e->max_side, tw = e->tw, th = e->th;
        pthread_mutex_unlock(&g_mu);

        char *data = NULL;
        size_t len = 0;
        /* metahub & co. send WebP unless asked; JPEG decodes faster */
        static const HttpHeader accept = { "Accept", "image/jpeg,image/png;q=0.9,*/*;q=0.1" };
        int st = -1;
        if (url && local_download_art(url)) {
            data = file_read_all(url + 7, &len);
            if (data) st = 200;
        } else if (url) st = http_get(url, &accept, 1, &data, &len, 8 * 1024 * 1024);
        pthread_mutex_lock(&g_mu);
        int skip = g_playing || g_frame - e->last > STALE_FRAMES;
        pthread_mutex_unlock(&g_mu);
        uint8_t *px = NULL;
        int w = 0, h = 0;
        if (!skip && st == 200 && data && len > 16) {
            int webp = len > 12 && !memcmp(data, "RIFF", 4) && !memcmp(data + 8, "WEBP", 4);
            uint8_t *raw = webp ? WebPDecodeRGBA((const uint8_t *)data, len, &w, &h)
                                : as_rgba_load_mem(data, len, 0, &w, &h);   /* stb_image inside Astro */
            if (raw && w > 0 && h > 0 && w <= 8192 && h <= 8192 && tw > 0) {
                int circle = th < 0;   /* img_circle: a tw x tw disc */
                int oh = circle ? tw : th;
                px = as_rgba_resize(raw, w, h, tw, oh, true);
                if (px) as_rgba_round_corners(px, tw, oh, circle ? tw * 0.5f : (float)AS_R_MD);
                w = tw;
                h = oh;
            } else if (raw && w > 0 && h > 0 && w <= 8192 && h <= 8192 && max_side == 8) {
                px = as_rgba_resize(raw, w, h, 8, 5, true);
                w = 8;
                h = 5;
            } else if (raw && w > 0 && h > 0 && w <= 8192 && h <= 8192) {
                int nw, nh;
                uint8_t *s = shrink(raw, w, h, max_side, &nw, &nh);
                if (s == raw) {
                    px = malloc((size_t)w * h * 4);
                    if (px) memcpy(px, raw, (size_t)w * h * 4);
                } else px = s;
                w = nw;
                h = nh;
            }
            if (webp) WebPFree(raw); else free(raw);
        }
        free(data);

        pthread_mutex_lock(&g_mu);
        Entry *cur = key ? find(key) : NULL;
        if (cur && cur->st == E_LOADING) {
            if (skip || g_playing) cur->st = E_QUEUED;
            else if (px) { cur->px = px; cur->w = w; cur->h = h; cur->st = E_DECODED; px = NULL; }
            else cur->st = E_FAILED;
        }
        pthread_mutex_unlock(&g_mu);
        free(px);
        free(key);
        free(url);
    }
    return NULL;
}

void img_init(void) {
    memset(g_e, 0, sizeof(g_e));
    for (int i = 0; i < WORKERS; i++) {
        pthread_t t;
        pthread_attr_t a;
        pthread_attr_init(&a);
        pthread_attr_setstacksize(&a, 256 * 1024);
        if (pthread_create(&t, &a, worker, NULL) == 0) pthread_detach(t);
        pthread_attr_destroy(&a);
    }
}

static void entry_free(Entry *e) {
    if (e->img && g_nfree < MAX_ENTRIES) g_free_list[g_nfree++] = e->img;
    else if (e->img) as_image_free(e->img);
    free(e->key);
    free(e->url);
    free(e->px);
    memset(e, 0, sizeof(*e));
}

static Entry *lookup_sized(const char *url, int max_side, int tw, int th, int create) {
    if (!url || !*url) return NULL;
    if (!(str_starts_with(url, "http://") || str_starts_with(url, "https://") ||
          local_download_art(url))) return NULL;
    char key[1200];
    snprintf(key, sizeof(key), "%s#%d#%dx%d", url, max_side, tw, th);
    Entry *e = find(key);
    if (e || !create) return e;
    Entry *slot = NULL;
    for (int i = 0; i < MAX_ENTRIES; i++) if (!g_e[i].used) { slot = &g_e[i]; break; }
    if (!slot) {
        for (int i = 0; i < MAX_ENTRIES; i++) {
            Entry *c = &g_e[i];
            if (c->st == E_LOADING || c->last == g_frame) continue;
            if (!slot || c->last < slot->last) slot = c;
        }
        if (!slot) return NULL;
        entry_free(slot);
    }
    slot->used = 1;
    slot->key = xstrdup(key);
    slot->url = xstrdup(url);
    slot->max_side = max_side;
    slot->tw = tw;
    slot->th = th;
    slot->st = E_QUEUED;
    slot->last = g_frame;
    pthread_cond_signal(&g_cv);
    return slot;
}

static Entry *lookup(const char *url, int max_side, int create) { return lookup_sized(url, max_side, 0, 0, create); }

const AsImage *img_get(const char *url, int max_side) {
    pthread_mutex_lock(&g_mu);
    Entry *e = lookup(url, max_side, 1);
    const AsImage *img = NULL;
    if (e) {
        e->last = g_frame;
        if (e->st == E_READY) img = e->img;
    }
    pthread_mutex_unlock(&g_mu);
    return img;
}

const AsImage *img_circle(const char *url, int diameter, float *fade) {
    pthread_mutex_lock(&g_mu);
    Entry *e = lookup_sized(url, 0, diameter, -1, 1);
    const AsImage *img = NULL;
    if (fade) *fade = 0;
    if (e) {
        e->last = g_frame;
        if (e->st == E_READY) { img = e->img; if (fade) *fade = e->fade; }
    }
    pthread_mutex_unlock(&g_mu);
    return img;
}

int img_state(const char *url, int max_side) {
    pthread_mutex_lock(&g_mu);
    Entry *e = lookup(url, max_side, 0);
    int st = !e ? (url && *url ? 0 : -1) : e->st == E_READY ? 1 : e->st == E_FAILED ? -1 : 0;
    pthread_mutex_unlock(&g_mu);
    return st;
}

AsArt vn_art(const char *url, int max_side, const char *title, const char *meta) {
    return vn_cover_art(url, -max_side, 0, title, meta);
}

/* w > 0: art baked at exactly w x h with rounded corners; w <= 0: -w is max_side */
AsArt vn_cover_art(const char *url, int w, int h, const char *title, const char *meta) {
    AsArt a;
    memset(&a, 0, sizeof(a));
    a.title = title;
    a.meta = meta;
    a.mark = as_icon_film;
    pthread_mutex_lock(&g_mu);
    Entry *e = w > 0 ? lookup_sized(url, 0, w, h, 1) : lookup(url, -w, 1);
    if (e) {
        e->last = g_frame;
        if (e->st == E_READY) { a.image = e->img; a.fade_in = e->fade; }
        else if (e->st != E_FAILED) a.quiet = 1;   /* loading: neutral tile */
    }
    pthread_mutex_unlock(&g_mu);
    return a;
}

void img_pump(void) {
    for (int i = 0; i < g_nfree; i++) as_image_free(g_free_list[i]);
    g_nfree = 0;
    pthread_mutex_lock(&g_mu);
    g_frame++;
    int suspended = g_playing;
    pthread_mutex_unlock(&g_mu);
    if (suspended) return;
    int up = 0;
    for (int i = 0; i < MAX_ENTRIES; i++) {
        Entry *e = &g_e[i];
        if (e->used && e->st == E_READY && e->fade > 0) {
            e->fade -= as_dt() * 4.0f;
            if (e->fade < 0) e->fade = 0;
        }
        if (up >= UPLOADS_PER_FRAME) continue;
        pthread_mutex_lock(&g_mu);
        uint8_t *px = NULL;
        int w = 0, h = 0;
        if (e->used && e->st == E_DECODED) { px = e->px; w = e->w; h = e->h; e->px = NULL; e->st = E_LOADING; }
        pthread_mutex_unlock(&g_mu);
        if (!px) continue;
        AsImage *img = as_image_rgba(px, w, h);
        free(px);
        up++;
        pthread_mutex_lock(&g_mu);
        e->img = img;
        e->st = img ? E_READY : E_FAILED;
        e->fade = 1.0f;
        pthread_mutex_unlock(&g_mu);
    }
    pthread_mutex_lock(&g_mu);
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

void img_clear(void) {
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < MAX_ENTRIES; i++)
        if (g_e[i].used && g_e[i].st != E_LOADING) entry_free(&g_e[i]);
    pthread_mutex_unlock(&g_mu);
    for (int i = 0; i < g_nfree; i++) as_image_free(g_free_list[i]);
    g_nfree = 0;
}

void vn_image_cover(const AsImage *img, AsRect r, float alpha) {
    if (!img) return;
    int iw, ih;
    as_image_size(img, &iw, &ih);
    if (iw <= 0 || ih <= 0) return;
    float s = AS_MAX(r.w / iw, r.h / ih);
    float w = iw * s, h = ih * s;
    as_clip_push(r);
    as_image(img, as_rect(r.x + (r.w - w) * 0.5f, r.y + (r.h - h) * 0.3f, w, h), alpha);
    as_clip_pop();
}
