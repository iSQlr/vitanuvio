/* In-app updates: VitaNuvio checks GitHub for a newer release, downloads its VPK and checks
 * it, then hands over to VitaShell for the install. (An app replacing its own package while
 * it runs can leave the Vita with a half-registered install, the cause of C0-15008-4 errors,
 * so the last step stays with the system's installer.) */
#include "vn.h"
#include "jobs.h"
#include "json.h"
#include "net.h"
#include "qrcodegen.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef __vita__
#include <psp2/appmgr.h>
#include <psp2/kernel/processmgr.h>
/* safe homebrew (VitaNuvio) can only write inside ux0:data */
#define UPDATE_FILE "ux0:data/VitaNuvio-update.vpk"
#else
#define UPDATE_FILE DATA_DIR "/VitaNuvio-update.vpk"
#endif

static UpState g_state = UP_IDLE;
static char g_latest[48], g_url[512], g_msg[160];
static char *g_notes;
static long g_size = 0, g_downloads = -1;
static int g_busy;
static int g_counts_stale;   /* download count came from the cache, not GitHub */

int up_counts_stale(void) { return g_counts_stale || g_downloads < 0; }

UpState up_state(void) { return g_state; }
const char *up_latest(void) { return g_latest; }
const char *up_notes(void) { return g_notes ? g_notes : ""; }
long up_size(void) { return g_size; }
const char *up_message(void) { return g_msg; }
const char *up_file(void) { return UPDATE_FILE; }

long up_downloads(void) {
    if (g_downloads >= 0) return g_downloads;
    const char *d = settings_get("about.downloads");
    return d ? atol(d) : -1;
}

/* "1.0.0-beta.2" -> comparable parts; a release sorts after its betas */
static void ver_parse(const char *v, int out[5]) {
    memset(out, 0, sizeof(int) * 5);
    if (*v == 'v' || *v == 'V') v++;
    sscanf(v, "%d.%d.%d", &out[0], &out[1], &out[2]);
    const char *pre = strchr(v, '-');
    if (!pre) { out[3] = 9; return; }
    out[3] = strstr(pre, "rc") ? 2 : strstr(pre, "beta") ? 1 : 0;
    const char *d = pre;
    while (*d && !(*d >= '0' && *d <= '9')) d++;
    out[4] = atoi(d);
}

int vn_version_newer(const char *a, const char *b) {
    int x[5], y[5];
    ver_parse(a, x);
    ver_parse(b, y);
    for (int i = 0; i < 5; i++) if (x[i] != y[i]) return x[i] > y[i];
    return 0;
}

static const HttpHeader GH[] = { { "User-Agent", "VitaNuvio" }, { "Accept", "application/vnd.github+json" } };

/* ------------------------------------------------------------------ check */

typedef struct {
    int quiet, ok, api_status, from_feed;
    long downloads, size;
    char tag[48], url[512];
    char *notes;
} CheckJob;

/* &lt;p&gt;Text&lt;/p&gt; (the feed's escaped HTML) -> plain text */
static char *feed_text(const char *s, size_t n) {
    char *u = malloc(n + 1), *o = u;
    if (!u) return NULL;
    for (size_t i = 0; i < n; i++) {   /* unescape entities */
        if (s[i] == '&') {
            static const struct { const char *e; char c; } E[] = { { "&lt;", '<' }, { "&gt;", '>' }, { "&amp;", '&' }, { "&quot;", '"' }, { "&#39;", '\'' } };
            int hit = 0;
            for (size_t k = 0; k < sizeof E / sizeof E[0]; k++) {
                size_t l = strlen(E[k].e);
                if (i + l <= n && !strncmp(s + i, E[k].e, l)) { *o++ = E[k].c; i += l - 1; hit = 1; break; }
            }
            if (hit) continue;
        }
        *o++ = s[i];
    }
    *o = 0;
    char *t = u, *w = u;   /* drop tags; block ends become line breaks */
    while (*t) {
        if (*t == '<') {
            int brk = !strncmp(t, "</p", 3) || !strncmp(t, "</li", 4) || !strncmp(t, "<br", 3) || !strncmp(t, "</h", 3) || !strncmp(t, "<ul", 3);
            int li = !strncmp(t, "<li", 3), h = t[1] == 'h' && t[2] >= '1' && t[2] <= '6';
            while (*t && *t != '>') t++;
            if (*t) t++;
            if (brk && w > u && w[-1] != '\n') *w++ = '\n';
            if (li || h) {   /* keep the shape: bullets and headings, as in the markdown */
                if (w > u && w[-1] != '\n') *w++ = '\n';
                if (li) { *w++ = '-'; *w++ = ' '; } else { *w++ = '#'; *w++ = ' '; }
            }
            continue;
        }
        *w++ = *t++;
    }
    *w = 0;
    return u;
}

/* Fallback when the API says no (it allows 60 anonymous calls an hour per network):
 * the public releases feed lists every release, though not download counts. */
static void check_feed(CheckJob *j) {
    char *data = NULL;
    size_t len = 0;
    static const HttpHeader UA[] = { { "User-Agent", "VitaNuvio" } };
    if (http_get("https://github.com/iSQlr/vitanuvio/releases.atom", UA, 1, &data, &len, 2 * 1024 * 1024) != 200 || !data) { free(data); return; }
    const char *p = data;
    while ((p = strstr(p, "<entry>")) != NULL) {
        const char *end = strstr(p, "</entry>");
        if (!end) break;
        const char *tg = strstr(p, "/releases/tag/");
        if (tg && tg < end) {
            tg += strlen("/releases/tag/");
            char tag[48];
            int n = 0;
            while (n < (int)sizeof tag - 1 && tg[n] && tg[n] != '"' && tg[n] != '<') { tag[n] = tg[n]; n++; }
            tag[n] = 0;
            if (n && (!j->tag[0] || vn_version_newer(tag, j->tag))) {
                snprintf(j->tag, sizeof j->tag, "%s", tag);
                snprintf(j->url, sizeof j->url, "https://github.com/iSQlr/vitanuvio/releases/download/%s/VitaNuvio.vpk", tag);
                j->size = 0;   /* unknown here; the download is still checked to be a VPK */
                const char *c = strstr(p, "<content");
                c = c && c < end ? strchr(c, '>') : NULL;
                const char *ce = c ? strstr(c, "</content>") : NULL;
                free(j->notes);
                j->notes = c && ce && ce < end ? feed_text(c + 1, (size_t)(ce - c - 1)) : NULL;
            }
        }
        p = end;
    }
    if (j->tag[0]) { j->ok = 1; j->from_feed = 1; j->downloads = -1; }
    free(data);
}

static void check_work(void *ud) {
    CheckJob *j = ud;
    char *data = NULL;
    size_t len = 0;
    j->api_status = http_get("https://api.github.com/repos/iSQlr/vitanuvio/releases?per_page=30", GH, 2, &data, &len, 2 * 1024 * 1024);
    if (j->api_status == 200 && data) {
        JNode *r = json_parse(data, len);
        if (r && r->type == J_ARR) {
            j->ok = 1;
            for (JNode *rel = r->child; rel; rel = rel->next) {
                JNode *assets = json_arr(rel, "assets");
                for (JNode *a = assets ? assets->child : NULL; a; a = a->next) j->downloads += (long)json_num(a, "download_count", 0);
                const char *tag = json_str(rel, "tag_name");
                if (!tag || json_bool(rel, "draft", 0)) continue;
                if (j->tag[0] && !vn_version_newer(tag, j->tag)) continue;
                /* newest so far: remember its VPK */
                for (JNode *a = assets ? assets->child : NULL; a; a = a->next) {
                    const char *n = json_str(a, "name"), *u = json_str(a, "browser_download_url");
                    if (n && u && str_ends_with(n, ".vpk")) {
                        snprintf(j->tag, sizeof j->tag, "%s", tag);
                        snprintf(j->url, sizeof j->url, "%s", u);
                        j->size = (long)json_num(a, "size", 0);
                        free(j->notes);
                        j->notes = xstrdup(json_str(rel, "body"));
                        break;
                    }
                }
            }
        }
        json_free(r);
    }
    free(data);
    if (!j->ok) check_feed(j);
}

static void reason(char *out, size_t n, int status) {
    if (status == 403 || status == 429)
        snprintf(out, n, "GitHub's hourly limit for update checks on your network was reached. Try again in an hour");
    else if (status < 0) snprintf(out, n, "Couldn't connect to GitHub (error 0x%08X). Check your Wi-Fi", (unsigned)status);
    else snprintf(out, n, "GitHub answered with an error (%d). Try again later", status);
}

static void check_done(void *ud) {
    CheckJob *j = ud;
    g_busy = 0;
    if (j->ok) {
        char v[32];
        if (j->downloads >= 0) {   /* the feed fallback has no counts: keep the last known one */
            g_downloads = j->downloads;
            snprintf(v, sizeof v, "%ld", j->downloads);
            settings_set("about.downloads", v);
        }
        settings_set("about.latest", j->tag);
        g_counts_stale = j->from_feed;
        snprintf(g_latest, sizeof g_latest, "%s", j->tag);
        snprintf(g_url, sizeof g_url, "%s", j->url);
        g_size = j->size;
        free(g_notes);
        g_notes = j->notes;
        j->notes = NULL;
        g_state = j->tag[0] && vn_version_newer(j->tag, VN_VERSION) ? UP_AVAILABLE : UP_CURRENT;
        if (g_state == UP_AVAILABLE && !j->quiet) {   /* at start-up the main screen asks with a pop-up */
            char m[160];
            snprintf(m, sizeof m, "VitaNuvio %s is available. See Settings \xE2\x80\xBA Updates", j->tag);
            vn_toast_ok(m);
        } else if (!j->quiet) vn_toast("You're on the latest version");
    } else {
        g_state = UP_FAILED;
        reason(g_msg, sizeof g_msg, j->api_status);
        if (!j->quiet) vn_toast_err(g_msg);
    }
    free(j->notes);
    free(j);
}

void up_check(int quiet) {
    if (g_busy) return;
#ifndef __vita__
    if (getenv("VN_FAKE_LATEST")) {   /* screenshots: pretend GitHub has this release */
        snprintf(g_latest, sizeof g_latest, "%s", getenv("VN_FAKE_LATEST"));
        g_state = vn_version_newer(g_latest, VN_VERSION) ? UP_AVAILABLE : UP_CURRENT;
        g_size = 2300000;
        if (getenv("VN_FAKE_NOTES")) { size_t l = 0; free(g_notes); g_notes = file_read_all(getenv("VN_FAKE_NOTES"), &l); }
        return;
    }
    if (getenv("VN_NO_UPDATE_CHECK")) return;   /* screenshot runs: don't spend the network's GitHub allowance */
#endif
    CheckJob *j = calloc(1, sizeof(CheckJob));
    if (!j) return;
    j->quiet = quiet;
    g_busy = 1;
    if (g_state != UP_READY) g_state = UP_CHECKING;
    const char *l = settings_get("about.latest");
    if (l && !g_latest[0]) snprintf(g_latest, sizeof g_latest, "%s", l);
    jobs_submit(check_work, check_done, j);
}

/* ------------------------------------------------------------------ download */

typedef struct { char url[512]; long size; int ok; char err[120]; } DlJob;

static void dl_work(void *ud) {
    DlJob *j = ud;
    char *data = NULL;
    size_t len = 0;
    int st = http_get(j->url, GH, 1, &data, &len, 64 * 1024 * 1024);   /* GitHub redirects to its file host */
    if (st != 200 || !data) {
        if (st < 0) snprintf(j->err, sizeof j->err, "Download failed: couldn't connect (error 0x%08X)", (unsigned)st);
        else snprintf(j->err, sizeof j->err, "Download failed: GitHub answered %d", st);
    }
    else if (len < 1024 || memcmp(data, "PK", 2) != 0) snprintf(j->err, sizeof j->err, "The download isn't a valid VPK");
    else if (j->size > 0 && (long)len != j->size) snprintf(j->err, sizeof j->err, "The download was incomplete (%ld of %ld bytes)", (long)len, j->size);
    else if (file_write_all(UPDATE_FILE, data, len) != 0) snprintf(j->err, sizeof j->err, "Couldn't save the update to the memory card");
    else j->ok = 1;
    free(data);
}

static void dl_done(void *ud) {
    DlJob *j = ud;
    g_busy = 0;
    if (j->ok) { g_state = UP_READY; vn_toast_ok("Update downloaded and checked"); }
    else { g_state = UP_DL_FAILED; snprintf(g_msg, sizeof g_msg, "%s", j->err); vn_toast_err(g_msg); }
    free(j);
}

void up_download(void) {
    if (g_busy || !g_url[0]) return;
    DlJob *j = calloc(1, sizeof(DlJob));
    if (!j) return;
    snprintf(j->url, sizeof j->url, "%s", g_url);
    j->size = g_size;
    g_busy = 1;
    g_state = UP_DOWNLOADING;
    jobs_submit(dl_work, dl_done, j);
}

int up_launch_installer(void) {
#ifdef __vita__
    progress_save();
    int r = sceAppMgrLaunchAppByUri(0xFFFFF, "psgm:play?titleid=VITASHELL");
    if (r < 0) { vn_toast_err("Couldn't open VitaShell. Open it from the home screen"); return -1; }
    sceKernelExitProcess(0);
    return 0;
#else
    vn_toast("VitaShell would open here");
    return 0;
#endif
}

/* ------------------------------------------------------------------ QR codes */

void vn_qr(const char *text, AsRect r) {
    static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)], tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
    static char last[256];
    static int ok;
    if (strcmp(last, text)) {
        snprintf(last, sizeof last, "%s", text);
        ok = qrcodegen_encodeText(text, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true);
    }
    as_fill(r, AS_R_MD, as_hex(0xFFFFFF));
    if (!ok) return;
    int n = qrcodegen_getSize(qr);
    float quiet = 2, cell = floorf(r.w / (n + 2 * quiet));
    float ox = roundf(r.x + (r.w - cell * n) / 2), oy = roundf(r.y + (r.h - cell * n) / 2);
    AsColor ink = as_hex(0x111111);
    for (int y = 0; y < n; y++)
        for (int x = 0; x < n; x++)
            if (qrcodegen_getModule(qr, x, y)) as_fill(as_rect(ox + x * cell, oy + y * cell, cell, cell), 0, ink);
}
