#include "account.h"
#include "vn.h"
#include "common.h"
#include "jobs.h"
#include "json.h"
#include "store.h"
#include "sync.h"
#include "collections.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __vita__
#include <psp2/kernel/rng.h>
#endif

#define SYNC_INTERVAL_MS (5 * 60 * 1000)
#define PUSH_DEBOUNCE_MS 3000
#define MAX_PUSH 300

int g_local_version = 0;

static Session g_s;
static SyncState g_state = SYNC_IDLE;
static char g_msg[160], g_last_sync_error[160];
static char g_sync_dir[300];
static uint64_t g_sync_epoch;
static uint64_t g_last_ok = 0, g_last_attempt = 0, g_push_at = 0;
static int g_running = 0;
static ApiProfile *g_profiles = NULL;
static int g_nprofiles = 0;
static ApiAvatar *g_avatars = NULL;
static int g_navatars = 0;
static int g_profile_op_state = 0;
static char g_profile_op_msg[160];
static int g_profile_op_busy = 0;
static int g_session_gen = 0;
static int g_demo = 0;         /* desktop VN_DEMO_PROFILES (see account_signed_in) */  /* bumps on sign-in / sign-out / profile switch */

/* ------------------------------------------------------------------ */
/* persistence                                                        */

static void save_session(void) {
    char num[32];
    settings_set("acct.session_backend", g_s.backend_url ? g_s.backend_url : "");
    settings_set("acct.session_key", g_s.publishable_key ? g_s.publishable_key : "");
    settings_set("acct.access", g_s.access_token ? g_s.access_token : "");
    settings_set("acct.refresh", g_s.refresh_token ? g_s.refresh_token : "");
    settings_set("acct.email", g_s.email ? g_s.email : "");
    settings_set("acct.user", g_s.user_id ? g_s.user_id : "");
    snprintf(num, sizeof(num), "%" PRIu64, g_s.expires_at);
    settings_set("acct.exp", num);
    snprintf(num, sizeof(num), "%d", g_s.profile > 0 ? g_s.profile : 1);
    settings_set("acct.profile", num);
}

static const char *nonempty(const char *s) { return (s && *s) ? s : NULL; }

static void make_nonce(char *out, size_t n);
static void load_profiles(void);

void account_init(void) {
    memset(&g_s, 0, sizeof(g_s));
    g_s.backend_url = xstrdup(nonempty(settings_get("acct.session_backend")));
    g_s.publishable_key = xstrdup(nonempty(settings_get("acct.session_key")));
    store_set_backend(g_s.backend_url);
    g_s.access_token = xstrdup(nonempty(settings_get("acct.access")));
    g_s.refresh_token = xstrdup(nonempty(settings_get("acct.refresh")));
    g_s.email = xstrdup(nonempty(settings_get("acct.email")));
    g_s.user_id = xstrdup(nonempty(settings_get("acct.user")));
    const char *e = settings_get("acct.exp");
    g_s.expires_at = e ? strtoull(e, NULL, 10) : 0;
    const char *p = settings_get("acct.profile");
    g_s.profile = p ? atoi(p) : 1;
    if (g_s.profile < 1 || g_s.profile > 6) g_s.profile = 1;
    /* stable installation id for p_origin_client_id */
    const char *cid = settings_get("acct.client_id");
    if (!cid || !*cid) {
        char nonce[48], id[64];
        make_nonce(nonce, sizeof nonce);
        snprintf(id, sizeof id, "vitanuvio-%.16s", nonce);
        settings_set("acct.client_id", id);
        cid = settings_get("acct.client_id");
    }
    api_set_client_id(cid);
    if (session_valid(&g_s)) { g_push_at = now_ms() + 1500; load_profiles(); } /* sync shortly after start */
    /* a profile whose files aren't here yet (first run with per-profile storage): pull it whole */
    if (session_valid(&g_s) && g_s.profile > 1) {
        char *lib = str_printf("%s/library.json", store_dir());
        FILE *f = lib ? fopen(lib, "rb") : NULL;
        if (f) fclose(f);
        else { settings_set("acct.bootstrap", "2"); settings_set("acct.libcursor", ""); }
        free(lib);
    }
#ifndef __vita__
    const char *demo = getenv("VN_DEMO_PROFILES");
    if (demo && *demo) {
        g_demo = 1;
        g_profiles = calloc(6, sizeof(ApiProfile));
        char buf[1024];
        snprintf(buf, sizeof buf, "%s", demo);
        for (char *tok = strtok(buf, ","); tok && g_profiles && g_nprofiles < 6; tok = strtok(NULL, ",")) {
            char *col = strchr(tok, ':'), *url = NULL;
            if (col) { *col++ = 0; url = strchr(col, ':'); if (url) *url++ = 0; }
            g_profiles[g_nprofiles].index = g_nprofiles + 1;
            g_profiles[g_nprofiles].name = xstrdup(tok);
            g_profiles[g_nprofiles].color = xstrdup(col);
            g_profiles[g_nprofiles].avatar_url = xstrdup(url && *url ? url : NULL);
            g_nprofiles++;
        }
        g_s.email = xstrdup("demo@example.com");
    }
#endif
}

/* Desktop screenshots only: VN_DEMO_PROFILES="Israel:#7C5CFF,Kids:#2EA043" shows those profiles
 * as if signed in, and never talks to Nuvio. */
int account_signed_in(void) { return g_demo || session_valid(&g_s); }
const char *account_email(void) { return g_s.email ? g_s.email : ""; }
int account_profile(void) { return g_s.profile > 0 ? g_s.profile : 1; }
SyncState account_sync_state(void) { return g_state; }
const char *account_sync_message(void) { return g_msg; }
static void load_sync_status(void) {
    const char *directory = store_dir();
    if (!strcmp(g_sync_dir, directory)) return;
    snprintf(g_sync_dir, sizeof g_sync_dir, "%s", directory);
    g_last_sync_error[0] = 0;
    char *path = str_printf("%s/last-sync.txt", directory);
    char *saved = path ? file_read_all(path, NULL) : NULL;
    g_sync_epoch = saved ? strtoull(saved, NULL, 10) : 0;
    free(saved);
    free(path);
    path = str_printf("%s/last-sync-error.txt", directory);
    saved = path ? file_read_all(path, NULL) : NULL;
    if (saved) snprintf(g_last_sync_error, sizeof g_last_sync_error, "%s", saved);
    free(saved);
    free(path);
}

uint64_t account_last_sync(void) {
    load_sync_status();
    return g_sync_epoch;
}

const char *account_last_sync_error(void) {
    load_sync_status();
    return g_last_sync_error;
}

const char *account_profile_name(void) {
    for (int i = 0; i < g_nprofiles; i++)
        if (g_profiles[i].index == account_profile()) return g_profiles[i].name;
    return account_profile() == 1 ? "Main" : "Profile";
}

int account_profile_count(void) { return g_nprofiles; }

const char *account_profile_name_at(int i, int *index_out) {
    if (i < 0 || i >= g_nprofiles) return NULL;
    if (index_out) *index_out = g_profiles[i].index;
    return g_profiles[i].name;
}

const char *account_profile_color_at(int i) {
    return i >= 0 && i < g_nprofiles ? g_profiles[i].color : NULL;
}
const char *account_profile_avatar_at(int i) { return i >= 0 && i < g_nprofiles ? g_profiles[i].avatar_url : NULL; }
const char *account_profile_avatar_bg_at(int i) { return i >= 0 && i < g_nprofiles ? g_profiles[i].avatar_bg : NULL; }
const char *account_profile_avatar_id_at(int i) { return i >= 0 && i < g_nprofiles ? g_profiles[i].avatar_id : NULL; }
int account_profile_pin_enabled_at(int i) { return i >= 0 && i < g_nprofiles ? g_profiles[i].pin_enabled : 0; }
int account_avatar_count(void) { return g_navatars; }
const char *account_avatar_id_at(int i) { return i >= 0 && i < g_navatars ? g_avatars[i].id : NULL; }
const char *account_avatar_name_at(int i) {
    if (i < 0 || i >= g_navatars) return NULL;
    return g_avatars[i].name && *g_avatars[i].name ? g_avatars[i].name : "Avatar";
}
int account_profile_pos(void) {
    for (int i = 0; i < g_nprofiles; i++) if (g_profiles[i].index == account_profile()) return i;
    return 0;
}

/* ------------------------------------------------------------------ */
/* profile list cache (so the picker shows at once, before a sync)     */

static void json_write_str(StrBuf *b, const char *v) {
    char *e = json_escape(v);
    sb_append(b, e ? e : "\"\"");
    free(e);
}

static void save_profiles(void) {
    StrBuf b = { 0 };
    sb_printf(&b, "[");
    for (int i = 0; i < g_nprofiles; i++) {
        ApiProfile *p = &g_profiles[i];
        sb_printf(&b, "%s{\"i\":%d,\"u\":%d,\"n\":", i ? "," : "", p->index, p->uses_primary_addons);
        json_write_str(&b, p->name ? p->name : "");
        sb_printf(&b, ",\"c\":"); json_write_str(&b, p->color ? p->color : "");
        sb_printf(&b, ",\"a\":"); json_write_str(&b, p->avatar_url ? p->avatar_url : "");
        sb_printf(&b, ",\"b\":"); json_write_str(&b, p->avatar_bg ? p->avatar_bg : "");
        sb_printf(&b, ",\"ai\":"); json_write_str(&b, p->avatar_id ? p->avatar_id : "");
        sb_printf(&b, ",\"bi\":"); json_write_str(&b, p->background_id ? p->background_id : "");
        sb_printf(&b, ",\"bu\":"); json_write_str(&b, p->background_url ? p->background_url : "");
        sb_printf(&b, ",\"pl\":%d,\"pin\":%d", p->uses_primary_plugins, p->pin_enabled);
        sb_printf(&b, "}");
    }
    sb_printf(&b, "]");
    settings_set("acct.profiles", b.s ? b.s : "[]");
    sb_free(&b);
}

static void load_profiles(void) {
    const char *t = settings_get("acct.profiles");
    if (!t || !*t) return;
    JNode *r = json_parse(t, strlen(t));
    if (r && r->type == J_ARR && r->len > 0) {
        g_profiles = calloc((size_t)r->len, sizeof(ApiProfile));
        for (JNode *e = r->child; e && g_profiles; e = e->next) {
            ApiProfile *p = &g_profiles[g_nprofiles++];
            p->index = (int)json_num(e, "i", 1);
            p->uses_primary_addons = (int)json_num(e, "u", 0);
            p->name = xstrdup(json_str(e, "n"));
            p->color = xstrdup(nonempty(json_str(e, "c")));
            p->avatar_url = xstrdup(nonempty(json_str(e, "a")));
            p->avatar_bg = xstrdup(nonempty(json_str(e, "b")));
            p->avatar_id = xstrdup(nonempty(json_str(e, "ai")));
            p->background_id = xstrdup(nonempty(json_str(e, "bi")));
            p->background_url = xstrdup(nonempty(json_str(e, "bu")));
            p->uses_primary_plugins = (int)json_num(e, "pl", 0);
            p->pin_enabled = (int)json_num(e, "pin", 0);
        }
    }
    json_free(r);
}

static void forget_profiles(void) {
    api_profiles_free(g_profiles, g_nprofiles);
    g_profiles = NULL;
    g_nprofiles = 0;
    api_avatars_free(g_avatars, g_navatars);
    g_avatars = NULL;
    g_navatars = 0;
    settings_set("acct.profiles", "");
}

/* point the store at a profile's files and reload everything shown on Home */
static void switch_local_profile(int profile) {
    store_set_backend(g_s.backend_url);
    if (store_profile() == (profile > 0 ? profile : 1)) return;
    progress_save();
    library_save();
    store_set_profile(profile);
    coll_load();
    progress_load();
    library_load();
    watched_load();
    reg_reload();
    g_local_version++;
}

void account_select_store(void) {
    store_set_backend(nonempty(settings_get("acct.session_backend")));
    const char *a = settings_get("acct.access"), *p = settings_get("acct.profile");
    int prof = (a && *a && p) ? atoi(p) : 1;
    store_set_profile(prof);
}

/* ------------------------------------------------------------------ */
/* sign in / out                                                      */

typedef struct {
    char *email, *password, *server;
    int create;
    Session result;
    int ok;
    char err[160];
    AccountCallback cb;
    void *ud;
} SignInJob;

static void signin_work(void *ud) {
    SignInJob *j = ud;
    if (!j->server || api_discover_server(j->server, &j->result, j->err, sizeof j->err) == 0)
        j->ok = api_sign_in(j->email, j->password, j->create, &j->result, j->err, sizeof j->err) == 0;
    if (j->password) { memset(j->password, 0, strlen(j->password)); }
}

static void signin_done(void *ud) {
    SignInJob *j = ud;
    if (j->ok) {
        session_clear(&g_s);
        g_s = j->result;
        g_s.profile = 1;
        memset(&j->result, 0, sizeof(j->result));
        g_session_gen++;
        save_session();
        settings_set("acct.bootstrap", "1");
        forget_profiles();
        switch_local_profile(1);
        account_sync_now();
    }
    if (j->cb) j->cb(j->ok, j->ok ? "Signed in" : j->err, j->ud);
    session_clear(&j->result);
    free(j->email);
    free(j->password);
    free(j->server);
    free(j);
}

void account_sign_in(const char *email, const char *password, int create, AccountCallback cb, void *ud) {
    SignInJob *j = calloc(1, sizeof(SignInJob));
    if (!j) { if (cb) cb(0, "Out of memory", ud); return; }
    j->email = xstrdup(email);
    j->password = xstrdup(password);
    j->server = xstrdup(nonempty(settings_get("acct.custom_server")));
    j->create = create;
    j->cb = cb;
    j->ud = ud;
    jobs_submit(signin_work, signin_done, j);
}

static void signout_work(void *ud) {
    Session *s = ud;
    api_sign_out(s);
}

static void signout_done(void *ud) {
    Session *s = ud;
    session_clear(s);
    free(s);
}

void account_sign_out(void) {
    if (!account_signed_in()) return;
    Session *copy = calloc(1, sizeof(Session));
    if (copy) {
        session_copy(copy, &g_s);
        jobs_submit(signout_work, signout_done, copy);
    }
    session_clear(&g_s);
    g_session_gen++;
    save_session();
    settings_set("acct.bootstrap", "0");
    settings_set("acct.addons_dirty", "0");
    settings_set("acct.libcursor", "");
    settings_set("acct.progress_cursor", "");
    settings_set("acct.history_cursor", "");
    forget_profiles();
    switch_local_profile(1);
    g_state = SYNC_IDLE;
    g_msg[0] = '\0';
    g_last_ok = 0;
}

/* ------------------------------------------------------------------ QR sign-in */

static QrState g_qr = QR_IDLE;
static QrSession g_qs;
static char g_qr_nonce[48], g_qr_msg[160];
static uint64_t g_qr_next_poll, g_qr_expires;   /* now_ms() based */
static int g_qr_busy, g_qr_gen;

QrState account_qr_state(void) { return g_qr; }
const char *account_qr_url(void) { return g_qs.url ? g_qs.url : ""; }
const char *account_qr_code(void) { return g_qs.user_code ? g_qs.user_code : ""; }
const char *account_qr_link(void) { return g_qs.link ? g_qs.link : "nuvio.tv/link"; }
const char *account_qr_message(void) { return g_qr_msg; }
int account_qr_seconds_left(void) {
    if (!g_qr_expires) return -1;
    uint64_t now = now_ms();
    return now >= g_qr_expires ? 0 : (int)((g_qr_expires - now) / 1000);
}

static void make_nonce(char *out, size_t n) {
    unsigned char b[24];
    static const char A[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
#ifdef __vita__
    if (sceKernelGetRandomNumber(b, sizeof b) < 0)
#else
    FILE *f = fopen("/dev/urandom", "rb");
    size_t got = f ? fread(b, 1, sizeof b, f) : 0;
    if (f) fclose(f);
    if (got != sizeof b)
#endif
        for (size_t i = 0; i < sizeof b; i++) b[i] = (unsigned char)(rand() ^ (int)(now_ms() >> (i % 8)));
    /* base64url without padding, as the Nuvio app sends */
    size_t o = 0;
    for (size_t i = 0; i + 2 < sizeof b && o + 4 < n; i += 3) {
        unsigned v = (unsigned)b[i] << 16 | (unsigned)b[i + 1] << 8 | b[i + 2];
        out[o++] = A[v >> 18 & 63]; out[o++] = A[v >> 12 & 63]; out[o++] = A[v >> 6 & 63]; out[o++] = A[v & 63];
    }
    out[o] = 0;
}

typedef struct { int gen; char nonce[48]; QrSession qs; int ok; char err[160]; } QrStartJob;

static void qrstart_work(void *ud) {
    QrStartJob *j = ud;
    j->ok = api_qr_start(j->nonce, "PS Vita (VitaNuvio)", &j->qs, j->err, sizeof j->err) == 0;
}

static void qrstart_done(void *ud) {
    QrStartJob *j = ud;
    g_qr_busy = 0;
    if (j->gen == g_qr_gen && g_qr == QR_STARTING) {
        if (j->ok) {
            qr_session_clear(&g_qs);
            g_qs = j->qs;
            memset(&j->qs, 0, sizeof j->qs);
            g_qr = QR_WAITING;
            g_qr_msg[0] = 0;
            g_qr_next_poll = now_ms() + (uint64_t)g_qs.interval * 1000;
            uint64_t exp = iso8601_to_epoch(g_qs.expires_at), wall = (uint64_t)(epoch_ms() / 1000);
            g_qr_expires = exp > wall ? now_ms() + (exp - wall) * 1000 : now_ms() + 600000;
        } else {
            g_qr = QR_FAILED;
            snprintf(g_qr_msg, sizeof g_qr_msg, "%s", j->err);
        }
    }
    qr_session_clear(&j->qs);
    free(j);
}

void account_qr_start(void) {
    if (g_qr_busy) return;
    g_qr_gen++;
    qr_session_clear(&g_qs);
    g_qr_expires = 0;
    make_nonce(g_qr_nonce, sizeof g_qr_nonce);
    QrStartJob *j = calloc(1, sizeof(QrStartJob));
    if (!j) return;
    j->gen = g_qr_gen;
    snprintf(j->nonce, sizeof j->nonce, "%s", g_qr_nonce);
    g_qr = QR_STARTING;
    g_qr_busy = 1;
    jobs_submit(qrstart_work, qrstart_done, j);
}

void account_qr_stop(void) {
    g_qr_gen++;
    g_qr = QR_IDLE;
    qr_session_clear(&g_qs);
    memset(g_qr_nonce, 0, sizeof g_qr_nonce);
}

typedef struct { int gen; char code[96], nonce[48], status[32]; int interval, ok; } QrPollJob;

static void qrpoll_work(void *ud) {
    QrPollJob *j = ud;
    j->ok = api_qr_poll(j->code, j->nonce, j->status, sizeof j->status, &j->interval) == 0;
}

typedef struct { int gen; char code[96], nonce[48]; Session s; int ok; char err[160]; } QrExchJob;

static void qrexch_work(void *ud) {
    QrExchJob *j = ud;
    j->ok = api_qr_exchange(j->code, j->nonce, &j->s, j->err, sizeof j->err) == 0;
}

static void qrexch_done(void *ud) {
    QrExchJob *j = ud;
    g_qr_busy = 0;
    if (j->gen == g_qr_gen && g_qr == QR_EXCHANGING) {
        if (j->ok) {
            /* same as an email sign-in from here on */
            session_clear(&g_s);
            g_s = j->s;
            g_s.profile = 1;
            memset(&j->s, 0, sizeof j->s);
            g_session_gen++;
            save_session();
            settings_set("acct.bootstrap", "1");
            forget_profiles();
            switch_local_profile(1);
            g_qr = QR_DONE;
            qr_session_clear(&g_qs);
            account_sync_now();
        } else {
            g_qr = QR_FAILED;
            snprintf(g_qr_msg, sizeof g_qr_msg, "%s", j->err);
        }
    }
    session_clear(&j->s);
    memset(j->nonce, 0, sizeof j->nonce);
    free(j);
}

static void qrpoll_done(void *ud) {
    QrPollJob *j = ud;
    g_qr_busy = 0;
    if (j->gen == g_qr_gen && g_qr == QR_WAITING) {
        if (j->interval >= 2) g_qs.interval = j->interval;
        g_qr_next_poll = now_ms() + (uint64_t)g_qs.interval * 1000;
        if (j->ok && !strcmp(j->status, "approved")) {
            QrExchJob *x = calloc(1, sizeof(QrExchJob));
            if (x) {
                x->gen = g_qr_gen;
                snprintf(x->code, sizeof x->code, "%s", g_qs.device_code);
                snprintf(x->nonce, sizeof x->nonce, "%s", g_qr_nonce);
                g_qr = QR_EXCHANGING;
                g_qr_busy = 1;
                jobs_submit(qrexch_work, qrexch_done, x);
            }
        } else if (j->ok && (!strcmp(j->status, "expired") || !strcmp(j->status, "used") || !strcmp(j->status, "cancelled"))) {
            g_qr = QR_EXPIRED;
            snprintf(g_qr_msg, sizeof g_qr_msg, !strcmp(j->status, "cancelled") ? "The sign-in was cancelled on your phone" : "This code has expired");
        }
        /* pending, or a failed poll: keep waiting until it expires */
    }
    free(j);
}

static void qr_tick(void) {
    if (g_qr != QR_WAITING || g_qr_busy) return;
    uint64_t now = now_ms();
    if (g_qr_expires && now >= g_qr_expires) { g_qr = QR_EXPIRED; snprintf(g_qr_msg, sizeof g_qr_msg, "This code has expired"); return; }
    if (now < g_qr_next_poll) return;
    QrPollJob *j = calloc(1, sizeof(QrPollJob));
    if (!j) return;
    j->gen = g_qr_gen;
    snprintf(j->code, sizeof j->code, "%s", g_qs.device_code ? g_qs.device_code : "");
    snprintf(j->nonce, sizeof j->nonce, "%s", g_qr_nonce);
    g_qr_busy = 1;
    jobs_submit(qrpoll_work, qrpoll_done, j);
}

void account_set_profile(int index) {
    if (g_profile_op_busy) { vn_toast("Wait for the profile update to finish"); return; }
    if (index < 1 || index > 6 || index == g_s.profile) return;
    g_s.profile = index;
    g_session_gen++;
    save_session();
    /* show this profile's own Continue Watching, library and add-ons straight away (from the
     * last time it was used), then sync it like a fresh sign-in: its add-ons win */
    switch_local_profile(index);
    settings_set("acct.bootstrap", "2");
    if (g_demo) return;
    account_sync_now();
}

void account_changed(void) {
    if (account_signed_in()) g_push_at = now_ms() + PUSH_DEBOUNCE_MS;
}

void account_addons_changed(void) {
    if (!account_signed_in()) return;
    settings_set("acct.addons_dirty", "1");
    g_push_at = now_ms() + PUSH_DEBOUNCE_MS;
}

typedef enum {
    PROFILE_ADD,
    PROFILE_RENAME,
    PROFILE_AVATAR,
    PROFILE_DELETE,
    PROFILE_SET_PIN,
    PROFILE_CLEAR_PIN,
    PROFILE_VERIFY_PIN
} ProfileAction;

typedef struct {
    int gen;
    Session s;
    ProfileAction action;
    int index;
    ApiProfile *profiles;
    int nprofiles;
    char *pin;
    char *current_pin;
    int ok;
    int profiles_ready;
    char err[160];
} ProfileJob;

static void profile_scrub_free(char **s) {
    if (!s || !*s) return;
    memset(*s, 0, strlen(*s));
    free(*s);
    *s = NULL;
}

static ApiProfile *profile_list_copy(const ApiProfile *src, int count) {
    ApiProfile *out = calloc((size_t)(count > 0 ? count : 1), sizeof(ApiProfile));
    if (!out) return NULL;
    for (int i = 0; i < count; i++) {
        out[i] = src[i];
        out[i].name = xstrdup(src[i].name);
        out[i].color = xstrdup(src[i].color);
        out[i].avatar_url = xstrdup(src[i].avatar_url);
        out[i].avatar_bg = xstrdup(src[i].avatar_bg);
        out[i].avatar_id = xstrdup(src[i].avatar_id);
        out[i].background_id = xstrdup(src[i].background_id);
        out[i].background_url = xstrdup(src[i].background_url);
    }
    return out;
}

static int profile_position(const ApiProfile *profiles, int count, int index) {
    for (int i = 0; i < count; i++) if (profiles[i].index == index) return i;
    return -1;
}

static void profile_string_set(char **dst, const char *src) {
    free(*dst);
    *dst = xstrdup(src);
}

static int profile_apply_requested_fields(ProfileJob *j, ApiProfile **remote_ptr, int *nremote_ptr) {
    ApiProfile *remote = *remote_ptr;
    int nremote = *nremote_ptr;
    int from = profile_position(j->profiles, j->nprofiles, j->index);
    int to = profile_position(remote, nremote, j->index);
    if (from < 0) return -1;
    if (j->action == PROFILE_ADD) {
        if (to >= 0) return -1;
        if (nremote >= 6) return -1;
        ApiProfile *list = realloc(remote, sizeof(ApiProfile) * (size_t)(nremote + 1));
        if (!list) return -1;
        remote = list;
        remote[nremote] = j->profiles[from];
        remote[nremote].name = xstrdup(j->profiles[from].name);
        remote[nremote].color = xstrdup(j->profiles[from].color);
        remote[nremote].avatar_url = xstrdup(j->profiles[from].avatar_url);
        remote[nremote].avatar_bg = xstrdup(j->profiles[from].avatar_bg);
        remote[nremote].avatar_id = xstrdup(j->profiles[from].avatar_id);
        remote[nremote].background_id = xstrdup(j->profiles[from].background_id);
        remote[nremote].background_url = xstrdup(j->profiles[from].background_url);
        api_profiles_free(j->profiles, j->nprofiles);
        j->profiles = remote;
        j->nprofiles = nremote + 1;
        *remote_ptr = NULL;
        *nremote_ptr = 0;
        return 0;
    }
    if (to < 0) return -1;
    if (j->action == PROFILE_RENAME) {
        profile_string_set(&remote[to].name, j->profiles[from].name);
    } else if (j->action == PROFILE_AVATAR) {
        profile_string_set(&remote[to].avatar_id, j->profiles[from].avatar_id);
        profile_string_set(&remote[to].avatar_url, j->profiles[from].avatar_url);
        profile_string_set(&remote[to].avatar_bg, j->profiles[from].avatar_bg);
        profile_string_set(&remote[to].background_id, j->profiles[from].background_id);
        profile_string_set(&remote[to].background_url, j->profiles[from].background_url);
    }
    api_profiles_free(j->profiles, j->nprofiles);
    j->profiles = remote;
    j->nprofiles = nremote;
    *remote_ptr = NULL;
    *nremote_ptr = 0;
    return 0;
}

static void profile_files_remove(int index) {
    static const char *files[] = {
        "addons.txt", "progress.json", "library.json", "library_pending.json",
        "watched.json", "watched-titles.json", "tonight.json", "home-tv.json", "collections.json"
    };
    for (size_t i = 0; i < sizeof(files) / sizeof(files[0]); i++) {
        char *path = str_printf("%s/p%d/%s", DATA_DIR, index, files[i]);
        if (path) { remove(path); free(path); }
    }
}

static void profile_work(void *ud) {
    ProfileJob *j = ud;
    if (!j->s.access_token || j->s.expires_at < (uint64_t)(epoch_ms() / 1000) + 60) {
        if (api_refresh(&j->s, j->err, sizeof(j->err)) != 0) {
            if (!j->err[0]) snprintf(j->err, sizeof(j->err), "Session expired. Sign in again");
            goto done;
        }
    }

    switch (j->action) {
    case PROFILE_ADD:
    case PROFILE_RENAME:
    case PROFILE_AVATAR: {
        ApiProfile *remote = NULL;
        int nremote = 0;
        if (api_pull_profiles(&j->s, &remote, &nremote) != 0 || !remote) {
            api_profiles_free(remote, nremote);
            snprintf(j->err, sizeof(j->err), "Couldn't load the latest profiles from Nuvio");
            break;
        }
        if (profile_apply_requested_fields(j, &remote, &nremote) != 0) {
            api_profiles_free(remote, nremote);
            snprintf(j->err, sizeof(j->err), "Profile changed on another device. Sync and retry");
            break;
        }
        j->ok = api_push_profiles(&j->s, j->profiles, j->nprofiles) == 0;
        break;
    }
    case PROFILE_DELETE:
        j->ok = api_delete_profile(&j->s, j->index) == 0;
        break;
    case PROFILE_SET_PIN:
    case PROFILE_CLEAR_PIN: {
        int verified = 0;
        if (j->current_pin && *j->current_pin) {
            verified = api_verify_profile_pin(&j->s, j->index, j->current_pin);
            if (verified == -2) snprintf(j->err, sizeof(j->err), "That PIN is incorrect");
            else if (verified != 0) snprintf(j->err, sizeof(j->err), "Couldn't verify the profile PIN");
        }
        if (!j->err[0]) {
            j->ok = j->action == PROFILE_SET_PIN
                        ? api_set_profile_pin(&j->s, j->index, j->pin, j->current_pin) == 0
                        : api_clear_profile_pin(&j->s, j->index) == 0;
            if (j->ok) {
                int pos = profile_position(j->profiles, j->nprofiles, j->index);
                if (pos >= 0) j->profiles[pos].pin_enabled = j->action == PROFILE_SET_PIN;
            }
        }
        break;
    }
    case PROFILE_VERIFY_PIN: {
        int verified = api_verify_profile_pin(&j->s, j->index, j->pin);
        j->ok = verified == 0;
        if (verified == -2) snprintf(j->err, sizeof(j->err), "That PIN is incorrect");
        else if (verified != 0) snprintf(j->err, sizeof(j->err), "Couldn't verify the profile PIN");
        break;
    }
    }

    if (!j->ok && !j->err[0]) {
        if (j->action == PROFILE_DELETE) snprintf(j->err, sizeof(j->err), "Nuvio couldn't delete this profile");
        else if (j->action == PROFILE_SET_PIN || j->action == PROFILE_CLEAR_PIN)
            snprintf(j->err, sizeof(j->err), "Nuvio couldn't update the profile PIN");
        else if (j->action == PROFILE_VERIFY_PIN)
            snprintf(j->err, sizeof(j->err), "Couldn't verify the profile PIN");
        else snprintf(j->err, sizeof(j->err), "Nuvio couldn't save this profile");
    }
    if (j->ok && j->action != PROFILE_SET_PIN && j->action != PROFILE_CLEAR_PIN &&
        j->action != PROFILE_VERIFY_PIN) {
        ApiProfile *remote = NULL;
        int nremote = 0;
        if (api_pull_profiles(&j->s, &remote, &nremote) == 0 && remote) {
            api_profiles_free(j->profiles, j->nprofiles);
            j->profiles = remote;
            j->nprofiles = nremote;
            j->profiles_ready = 1;
        } else if (j->action == PROFILE_DELETE) {
            int pos = profile_position(j->profiles, j->nprofiles, j->index);
            if (pos >= 0) {
                free(j->profiles[pos].name); free(j->profiles[pos].color);
                free(j->profiles[pos].avatar_url); free(j->profiles[pos].avatar_bg);
                free(j->profiles[pos].avatar_id); free(j->profiles[pos].background_id);
                free(j->profiles[pos].background_url);
                memmove(&j->profiles[pos], &j->profiles[pos + 1],
                        sizeof(ApiProfile) * (size_t)(j->nprofiles - pos - 1));
                j->nprofiles--;
            }
            j->profiles_ready = 1;
        } else {
            j->profiles_ready = 1;
        }
    } else if (j->ok && (j->action == PROFILE_SET_PIN || j->action == PROFILE_CLEAR_PIN)) {
        ApiProfile *remote = NULL;
        int nremote = 0;
        if (api_pull_profiles(&j->s, &remote, &nremote) == 0 && remote) {
            api_profiles_free(j->profiles, j->nprofiles);
            j->profiles = remote;
            j->nprofiles = nremote;
        } else {
            int pos = profile_position(j->profiles, j->nprofiles, j->index);
            if (pos >= 0) j->profiles[pos].pin_enabled = j->action == PROFILE_SET_PIN;
        }
        j->profiles_ready = 1;
    }

done:
    profile_scrub_free(&j->pin);
    profile_scrub_free(&j->current_pin);
}

static void profile_done(void *ud) {
    ProfileJob *j = ud;
    g_profile_op_busy = 0;
    int current = j->gen == g_session_gen && account_signed_in();
    if (current && j->s.refreshed) {
        free(g_s.access_token); free(g_s.refresh_token);
        g_s.access_token = xstrdup(j->s.access_token);
        g_s.refresh_token = xstrdup(j->s.refresh_token);
        g_s.expires_at = j->s.expires_at;
        save_session();
    }
    if (current && j->ok) {
        if (j->profiles_ready) {
            api_profiles_free(g_profiles, g_nprofiles);
            g_profiles = j->profiles;
            g_nprofiles = j->nprofiles;
            j->profiles = NULL;
            j->nprofiles = 0;
            save_profiles();
        }
        if (j->action == PROFILE_DELETE) {
            if (g_s.profile == j->index) {
                g_s.profile = 1;
                g_session_gen++;
                save_session();
                switch_local_profile(1);
                settings_set("acct.bootstrap", "2");
                g_push_at = now_ms() + 1000;
            }
            profile_files_remove(j->index);
        }
        g_profile_op_state = 2;
        if (j->action == PROFILE_VERIFY_PIN) {
            snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "PIN verified");
            vn_toast_ok("Profile PIN accepted");
        } else {
            snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Profile updated");
            vn_toast_ok(j->action == PROFILE_DELETE ? "Profile deleted" : "Profile updated");
        }
    } else if (current) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "%s",
                 j->err[0] ? j->err : "Profile update failed");
        vn_toast_err(g_profile_op_msg);
        if (strstr(g_profile_op_msg, "Sign in again")) account_sign_out();
    } else {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Account changed during the profile update");
        if (account_signed_in()) g_push_at = now_ms() + 1000;
    }
    session_clear(&j->s);
    api_profiles_free(j->profiles, j->nprofiles);
    profile_scrub_free(&j->pin);
    profile_scrub_free(&j->current_pin);
    free(j);
}

int account_profile_operation_state(void) { return g_profile_op_state; }
const char *account_profile_operation_message(void) { return g_profile_op_msg; }

static ProfileJob *profile_job_start(ProfileAction action, int index) {
    if (!account_signed_in() || g_demo) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Sign in to manage Nuvio profiles");
        vn_toast_err(g_profile_op_msg);
        return NULL;
    }
    if (g_profile_op_busy || g_running) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Wait for the current sync to finish");
        vn_toast(g_profile_op_msg);
        return NULL;
    }
    ProfileJob *j = calloc(1, sizeof(ProfileJob));
    if (!j) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Not enough memory to manage profiles");
        vn_toast_err(g_profile_op_msg);
        return NULL;
    }
    j->gen = g_session_gen;
    session_copy(&j->s, &g_s);
    j->action = action;
    j->index = index;
    j->profiles = profile_list_copy(g_profiles, g_nprofiles);
    j->nprofiles = g_nprofiles;
    if (!j->profiles) {
        session_clear(&j->s);
        free(j);
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Not enough memory to manage profiles");
        vn_toast_err(g_profile_op_msg);
        return NULL;
    }
    g_profile_op_busy = 1;
    g_profile_op_state = 1;
    snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Updating profile...");
    return j;
}

static void profile_submit(ProfileJob *j) {
    if (j) jobs_submit(profile_work, profile_done, j);
}

void account_profile_add(const char *name) {
    if (!account_signed_in() || g_demo) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Sign in to manage Nuvio profiles");
        vn_toast_err(g_profile_op_msg);
        return;
    }
    if (!g_nprofiles) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Wait for your profiles to sync, then try again");
        vn_toast_err(g_profile_op_msg);
        return;
    }
    if (!name || !*name || strlen(name) > 40 || g_nprofiles >= 6) {
        g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "%s",
                 !name || !*name ? "Enter a profile name" :
                 name && strlen(name) > 40 ? "Profile names must be 40 characters or fewer" :
                 "Nuvio allows up to six profiles");
        vn_toast_err(g_profile_op_msg);
        return;
    }
    int index = 0;
    for (int candidate = 2; candidate <= 6 && !index; candidate++)
        if (profile_position(g_profiles, g_nprofiles, candidate) < 0) index = candidate;
    if (!index) { vn_toast_err("Nuvio allows up to six profiles"); return; }
    ProfileJob *j = profile_job_start(PROFILE_ADD, index);
    if (!j) return;
    ApiProfile *list = realloc(j->profiles, sizeof(ApiProfile) * (size_t)(j->nprofiles + 1));
    if (!list) {
        api_profiles_free(j->profiles, j->nprofiles); session_clear(&j->s); free(j);
        g_profile_op_busy = 0; g_profile_op_state = -1;
        snprintf(g_profile_op_msg, sizeof(g_profile_op_msg), "Not enough memory to add a profile");
        vn_toast_err(g_profile_op_msg); return;
    }
    j->profiles = list;
    ApiProfile *p = &j->profiles[j->nprofiles++];
    memset(p, 0, sizeof(*p));
    p->index = index;
    p->name = xstrdup(name);
    p->color = xstrdup("#1E88E5");
    profile_submit(j);
}

void account_profile_rename(int index, const char *name) {
    if (!name || !*name || strlen(name) > 40) {
        vn_toast_err(!name || !*name ? "Enter a profile name" : "Profile names must be 40 characters or fewer");
        return;
    }
    ProfileJob *j = profile_job_start(PROFILE_RENAME, index);
    if (!j) return;
    int pos = profile_position(j->profiles, j->nprofiles, index);
    if (pos < 0) { api_profiles_free(j->profiles, j->nprofiles); session_clear(&j->s); free(j); g_profile_op_busy = 0; g_profile_op_state = -1; vn_toast_err("Profile not found"); return; }
    free(j->profiles[pos].name);
    j->profiles[pos].name = xstrdup(name);
    profile_submit(j);
}

void account_profile_set_avatar(int index, int avatar_index) {
    if (avatar_index < -1 || avatar_index >= g_navatars) {
        vn_toast_err("Avatar catalog is not ready. Sync and try again");
        return;
    }
    ProfileJob *j = profile_job_start(PROFILE_AVATAR, index);
    if (!j) return;
    int pos = profile_position(j->profiles, j->nprofiles, index);
    if (pos < 0) { api_profiles_free(j->profiles, j->nprofiles); session_clear(&j->s); free(j); g_profile_op_busy = 0; g_profile_op_state = -1; vn_toast_err("Profile not found"); return; }
    ApiProfile *p = &j->profiles[pos];
    free(p->avatar_id); free(p->avatar_url); free(p->avatar_bg);
    free(p->background_id); free(p->background_url);
    p->avatar_id = p->avatar_url = p->avatar_bg = p->background_id = p->background_url = NULL;
    if (avatar_index >= 0) {
        ApiAvatar *a = &g_avatars[avatar_index];
        p->avatar_id = xstrdup(a->id);
        p->avatar_url = xstrdup(a->url);
        p->avatar_bg = xstrdup(a->background_color);
        p->background_id = xstrdup(a->background_id);
        p->background_url = xstrdup(a->background_url);
    }
    profile_submit(j);
}

void account_profile_delete(int index) {
    if (index <= 1 || index > 6) { vn_toast_err("The primary profile can't be deleted"); return; }
    if (profile_position(g_profiles, g_nprofiles, index) < 0) { vn_toast_err("Profile not found"); return; }
    profile_submit(profile_job_start(PROFILE_DELETE, index));
}

static int pin_valid(const char *pin) {
    if (!pin) return 0;
    size_t n = strlen(pin);
    if (n < 4 || n > 8) return 0;
    for (size_t i = 0; i < n; i++) if (pin[i] < '0' || pin[i] > '9') return 0;
    return 1;
}

void account_profile_set_pin(int index, const char *pin, const char *current_pin) {
    if (!pin_valid(pin)) { vn_toast_err("PIN must contain 4 to 8 digits"); return; }
    int pos = profile_position(g_profiles, g_nprofiles, index);
    if (pos < 0) { vn_toast_err("Profile not found"); return; }
    if (g_profiles[pos].pin_enabled && !pin_valid(current_pin)) {
        vn_toast_err("Enter the current 4 to 8 digit PIN"); return;
    }
    if (current_pin && *current_pin && !pin_valid(current_pin)) {
        vn_toast_err("Current PIN must contain 4 to 8 digits"); return;
    }
    ProfileJob *j = profile_job_start(PROFILE_SET_PIN, index);
    if (!j) return;
    j->pin = xstrdup(pin);
    j->current_pin = xstrdup(current_pin);
    profile_submit(j);
}

void account_profile_clear_pin(int index, const char *current_pin) {
    if (!pin_valid(current_pin)) { vn_toast_err("Enter the current 4 to 8 digit PIN"); return; }
    int pos = profile_position(g_profiles, g_nprofiles, index);
    if (pos < 0 || !g_profiles[pos].pin_enabled) { vn_toast_err("This profile doesn't have a PIN"); return; }
    ProfileJob *j = profile_job_start(PROFILE_CLEAR_PIN, index);
    if (!j) return;
    j->current_pin = xstrdup(current_pin);
    profile_submit(j);
}

void account_profile_verify_pin(int index, const char *pin) {
    if (!pin_valid(pin)) { vn_toast_err("Enter the 4 to 8 digit profile PIN"); return; }
    int pos = profile_position(g_profiles, g_nprofiles, index);
    if (pos < 0 || !g_profiles[pos].pin_enabled) {
        vn_toast_err("This profile is not locked"); return;
    }
    ProfileJob *j = profile_job_start(PROFILE_VERIFY_PIN, index);
    if (!j) return;
    j->pin = xstrdup(pin);
    profile_submit(j);
}

/* ------------------------------------------------------------------ */
/* sync job                                                           */

typedef struct {
    int gen;
    Session s;
    int bootstrap;      /* 0 none, 1 first sign-in (merge), 2 profile switch (adopt) */
    int addons_dirty;
    /* local snapshot to push */
    ApiAddon *local_addons;
    int nlocal_addons;
    ApiProgress *push_prog;
    int npush_prog;
    ApiLibraryItem *lib_add, *lib_del;
    int nlib_add, nlib_del;
    int nops;           /* pending ops covered by this push */
    /* results */
    int ok;
    char err[160];
    int adopt_addons;   /* replace local add-ons with remote list */
    ApiAddon *remote_addons;
    int nremote_addons;
    int addons_pushed;
    ApiProgress *remote_prog;
    int nremote_prog;
    int prog_ok;
    int prog_pushed;
    ApiLibraryItem *remote_lib;     /* snapshot (bootstrap, or when deltas aren't available) */
    int nremote_lib;
    int lib_ok;
    int lib_snapshot;               /* pull the whole library this time */
    long lib_cursor_in, lib_cursor_out;
    int lib_cursor_ok;
    ApiLibraryEvent *lib_events;    /* changes since the cursor */
    int nlib_events, lib_events_ok;
    int ops_pushed;
    WatchedChange *watch_changes;
    int nwatch_changes, watch_changes_pushed;
    char *tv_home;
    int pull_tv_home;
    ApiProgress *progress_delta;
    ApiWatched *history_delta;
    int nprogress_delta, nhistory_delta;
    int progress_cursor_valid, history_cursor_valid;
    int progress_delta_ok, history_delta_ok;
    uint64_t progress_cursor, history_cursor;
    ApiWatched *watched;
    int nwatched;
    int watched_ok;
    ApiProfile *profiles;
    int nprofiles;
    ApiAvatar *avatars;
    int navatars;
    int pull_avatars;
    char *coll_push;        /* local collections to push (NULL = nothing to push) */
    int coll_pushed;
    char *coll_remote;      /* pulled collections */
} SyncJob;

static int same_addons(const ApiAddon *a, int na, const ApiAddon *b, int nb) {
    if (na != nb) return 0;
    for (int i = 0; i < na; i++)
        if (strcmp(a[i].url, b[i].url) != 0) return 0;
    return 1;
}

static void sync_work(void *ud) {
    SyncJob *j = ud;
    Session *s = &j->s;
    if (!s->access_token || s->expires_at < (uint64_t)(epoch_ms() / 1000) + 60) {
        if (api_refresh(s, j->err, sizeof(j->err)) != 0) {
            if (!j->err[0]) snprintf(j->err, sizeof(j->err), "Session expired. Sign in again");
            return;
        }
    }

    /* profiles (for the account screen) */
    api_pull_profiles(s, &j->profiles, &j->nprofiles);
    if (j->pull_avatars) api_pull_avatar_catalog(s, &j->avatars, &j->navatars);

    /* add-ons (a profile set to use the primary profile's add-ons reads and writes profile 1's) */
    int own_profile = s->profile;
    for (int i = 0; i < j->nprofiles; i++)
        if (j->profiles[i].index == own_profile && j->profiles[i].uses_primary_addons) s->profile = 1;
    ApiAddon *remote = NULL;
    int nremote = 0;
    int have_remote = api_pull_addons(s, &remote, &nremote) == 0;
    if (have_remote) {
        /* keep enabled ones only, in server order */
        int k = 0;
        for (int i = 0; i < nremote; i++) {
            if (remote[i].enabled) remote[k++] = remote[i];
            else { free(remote[i].url); free(remote[i].name); }
        }
        nremote = k;
        int push_local = 0;
        if (j->bootstrap == 1) push_local = (nremote == 0 && j->nlocal_addons > 0);
        else if (j->bootstrap == 2) push_local = 0;
        else push_local = j->addons_dirty;
        if (push_local) {
            j->addons_pushed = api_push_addons(s, j->local_addons, j->nlocal_addons) == 0;
        } else if (nremote > 0 && !same_addons(remote, nremote, j->local_addons, j->nlocal_addons)) {
            j->adopt_addons = 1;
            j->remote_addons = remote;
            j->nremote_addons = nremote;
            remote = NULL;
        } else if (nremote == 0 && j->bootstrap == 2) {
            /* empty profile: keep local list but don't overwrite */
        }
    }
    api_addons_free(remote, remote ? nremote : 0);
    s->profile = own_profile;

    /* library: push local mutations, then pull */
    int lib_push_ok = 1;
    if (j->nlib_add) lib_push_ok &= api_upsert_library(s, j->lib_add, j->nlib_add) == 0;
    if (j->nlib_del) lib_push_ok &= api_delete_library(s, j->lib_del, j->nlib_del) == 0;
    j->ops_pushed = lib_push_ok;

    /* progress: push dirty, then pull */
    j->prog_pushed = j->npush_prog > 0 && api_push_progress(s, j->push_prog, j->npush_prog) == 0;
    int progress_snapshot = !j->progress_cursor_valid;
    if (progress_snapshot) j->progress_cursor_valid = api_watch_cursor(s, 0, &j->progress_cursor) == 0;
    if (!progress_snapshot && j->progress_cursor_valid)
        j->progress_delta_ok = api_pull_progress_delta(s, j->progress_cursor, &j->progress_delta, &j->nprogress_delta) == 0;
    if (progress_snapshot || !j->progress_delta_ok) {
        if (!progress_snapshot) j->progress_cursor_valid = api_watch_cursor(s, 0, &j->progress_cursor) == 0;
        j->prog_ok = api_pull_progress(s, &j->remote_prog, &j->nremote_prog) == 0;
        if (j->prog_ok && j->progress_cursor_valid)
            j->progress_delta_ok = api_pull_progress_delta(s, j->progress_cursor, &j->progress_delta, &j->nprogress_delta) == 0;
    }
    /* library, as the API documents it: bootstrap = capture the cursor, pull the snapshot, then
     * apply the changes made since the cursor; afterwards only the changes (delta) are pulled */
    if (j->lib_snapshot) {
        long cur = 0;
        int have_cursor = api_library_cursor(s, &cur) == 0;
        j->lib_ok = api_pull_library(s, &j->remote_lib, &j->nremote_lib) == 0;
        if (j->lib_ok && have_cursor) {
            long max = cur;
            j->lib_events_ok = api_pull_library_delta(s, cur, &j->lib_events, &j->nlib_events, &max) == 0;
            j->lib_cursor_out = j->lib_events_ok ? max : cur;
            j->lib_cursor_ok = 1;
        }
    } else {
        long max = j->lib_cursor_in;
        j->lib_events_ok = api_pull_library_delta(s, j->lib_cursor_in, &j->lib_events, &j->nlib_events, &max) == 0;
        if (j->lib_events_ok) { j->lib_cursor_out = max; j->lib_cursor_ok = 1; j->lib_ok = 1; }
        else {   /* deltas unavailable: fall back to the snapshot, bootstrap again next time */
            j->lib_ok = api_pull_library(s, &j->remote_lib, &j->nremote_lib) == 0;
            j->lib_snapshot = j->lib_ok;
        }
    }
    int watch_add_ok = api_push_watched(s, j->watch_changes, j->nwatch_changes, 1) == 0;
    int watch_delete_ok = api_push_watched(s, j->watch_changes, j->nwatch_changes, 0) == 0;
    j->watch_changes_pushed = watch_add_ok && watch_delete_ok;
    int history_snapshot = !j->history_cursor_valid;
    if (history_snapshot) j->history_cursor_valid = api_watch_cursor(s, 1, &j->history_cursor) == 0;
    if (!history_snapshot && j->history_cursor_valid)
        j->history_delta_ok = api_pull_watched_delta(s, j->history_cursor, &j->history_delta, &j->nhistory_delta) == 0;
    if (history_snapshot || !j->history_delta_ok) {
        if (!history_snapshot) j->history_cursor_valid = api_watch_cursor(s, 1, &j->history_cursor) == 0;
        j->watched_ok = api_pull_watched(s, &j->watched, &j->nwatched) == 0;
        if (j->watched_ok && j->history_cursor_valid)
            j->history_delta_ok = api_pull_watched_delta(s, j->history_cursor, &j->history_delta, &j->nhistory_delta) == 0;
    }
    if (j->pull_tv_home) j->tv_home = api_pull_tv_home(s);
    /* collections: push local edits (full replace), then pull */
    if (j->coll_push) j->coll_pushed = api_push_collections(s, j->coll_push) == 0;
    if (api_pull_collections(s, &j->coll_remote) != 0) { free(j->coll_remote); j->coll_remote = NULL; }
    j->ok = (j->prog_ok || j->progress_delta_ok || j->lib_ok) && j->watch_changes_pushed && (!j->npush_prog || j->prog_pushed);
    if (!j->ok) {
        const char *message = !(j->prog_ok || j->progress_delta_ok || j->lib_ok)
            ? "Couldn't contact Nuvio. Check Wi-Fi and the server address."
            : !j->watch_changes_pushed ? "Nuvio couldn't save watched changes. Try Sync now."
            : "Nuvio couldn't save playback progress. Try Sync now.";
        snprintf(j->err, sizeof j->err, "%s", message);
    }
}

static void fill_missing_info(void);

static void watch_cursor_save(const char *key, int profile, uint64_t cursor) {
    char value[64];
    snprintf(value, sizeof value, "%d:%llu", profile > 0 ? profile : 1, (unsigned long long)cursor);
    settings_set(key, value);
}

static int watch_cursor_load(const char *key, int profile, uint64_t *cursor) {
    const char *value = settings_get(key);
    int stored_profile;
    unsigned long long stored_cursor;
    if (!value || sscanf(value, "%d:%llu", &stored_profile, &stored_cursor) != 2 ||
        stored_profile != (profile > 0 ? profile : 1)) return 0;
    *cursor = (uint64_t)stored_cursor;
    return 1;
}

static void sync_done(void *ud) {
    SyncJob *j = ud;
    g_running = 0;
    int current = j->gen == g_session_gen && account_signed_in();
    if (current) {
        if (j->s.refreshed) {
            free(g_s.access_token); free(g_s.refresh_token);
            g_s.access_token = xstrdup(j->s.access_token);
            g_s.refresh_token = xstrdup(j->s.refresh_token);
            g_s.expires_at = j->s.expires_at;
            save_session();
        }
        if (j->profiles) {
            api_profiles_free(g_profiles, g_nprofiles);
            g_profiles = j->profiles;
            g_nprofiles = j->nprofiles;
            j->profiles = NULL;
            j->nprofiles = 0;
            save_profiles();
        }
        if (j->avatars) {
            api_avatars_free(g_avatars, g_navatars);
            g_avatars = j->avatars;
            g_navatars = j->navatars;
            j->avatars = NULL;
            j->navatars = 0;
        }
        if (j->addons_pushed || j->adopt_addons || (j->bootstrap && j->ok))
            settings_set("acct.addons_dirty", "0");
        if (j->adopt_addons) {
            char *urls[MAX_ADDONS];
            int n = 0;
            for (int i = 0; i < j->nremote_addons && n < MAX_ADDONS; i++) urls[n++] = j->remote_addons[i].url;
            app_addons_set_urls(urls, n);
        }
        if (j->ops_pushed) library_pending_drop(j->nops);
        for (int i = 0; j->prog_pushed && i < j->npush_prog; i++)
            progress_mark_clean(j->push_prog[i].video_id, j->push_prog[i].last_watched);
        if (j->prog_ok) {
            for (int i = j->nremote_prog - 1; i >= 0; i--) { /* oldest first so newest ends up on top */
                ApiProgress *p = &j->remote_prog[i];
                progress_merge_remote(p->video_id, p->content_id, p->content_type, p->season, p->episode,
                                      p->position, p->duration, p->last_watched);
            }
        }
        if (j->progress_delta_ok) {
            for (int i = 0; i < j->nprogress_delta; i++) {
                ApiProgress *entry = &j->progress_delta[i];
                if (entry->event_id <= j->progress_cursor) continue;
                if (entry->removed)
                    progress_remote_delete(entry->video_id, entry->content_id, entry->season, entry->episode);
                else
                    progress_merge_remote(entry->video_id, entry->content_id, entry->content_type, entry->season,
                                          entry->episode, entry->position, entry->duration, entry->last_watched);
                j->progress_cursor = entry->event_id;
            }
        }
        progress_save();
        if (j->progress_delta_ok)
            watch_cursor_save("acct.progress_cursor", j->s.profile, j->progress_cursor);
        if (j->nprogress_delta >= 500 && !g_push_at) account_changed();
        if (j->lib_ok) {
            if (j->lib_snapshot) {
                int n = j->nremote_lib;
                LibraryItem *items = calloc((size_t)(n > 0 ? n : 1), sizeof(LibraryItem));
                for (int i = 0; items && i < n; i++) {
                    items[i].id = j->remote_lib[i].content_id;
                    items[i].type = j->remote_lib[i].content_type;
                    items[i].name = j->remote_lib[i].name;
                    items[i].poster = j->remote_lib[i].poster;
                    items[i].meta = j->remote_lib[i].meta;   /* borrowed; freed with remote_lib */
                }
                if (items) library_replace_items(items, n);
                free(items);
            }
            for (int i = 0; j->lib_events_ok && i < j->nlib_events; i++) {   /* oldest first */
                ApiLibraryItem *it = &j->lib_events[i].item;
                LibraryItem li = { it->content_id, it->content_type, it->name, it->poster, 0, it->meta };
                library_apply(&li, j->lib_events[i].remove);
            }
            if (j->lib_events_ok) library_save();
            if (j->lib_cursor_ok) {
                char v[64];
                snprintf(v, sizeof v, "%d:%ld", j->s.profile > 0 ? j->s.profile : 1, j->lib_cursor_out);
                settings_set("acct.libcursor", v);
            }
        }
        if (j->watched_ok) {
            char **keys = calloc((size_t)(j->nwatched > 0 ? j->nwatched : 1), sizeof(char *));
            int nk = 0;
            for (int i = 0; keys && i < j->nwatched; i++) {
                ApiWatched *w = &j->watched[i];
                keys[nk++] = (w->season >= 0 && w->episode >= 0)
                                 ? str_printf("%s_s%de%d", w->content_id, w->season, w->episode)
                                 : xstrdup(w->content_id);
                watched_note_title(keys[nk - 1], w->title);
            }
            if (keys) watched_replace(keys, nk);
            for (int i = 0; i < nk; i++) free(keys[i]);
            free(keys);
        }
        if (j->watch_changes_pushed) {
            watched_ack(j->watch_changes, j->nwatch_changes);
            if (j->nwatch_changes == MAX_PUSH && !g_push_at) account_changed();
        }
        if (j->history_delta_ok) {
            for (int i = 0; i < j->nhistory_delta; i++) {
                ApiWatched *entry = &j->history_delta[i];
                if (entry->event_id <= j->history_cursor) continue;
                watched_merge_change(entry->content_id, entry->season, entry->episode, !entry->removed);
                if (!entry->removed) {
                    char *key = entry->season >= 0 && entry->episode >= 0
                        ? str_printf("%s_s%de%d", entry->content_id, entry->season, entry->episode)
                        : xstrdup(entry->content_id);
                    watched_note_title(key, entry->title);
                    free(key);
                }
                j->history_cursor = entry->event_id;
            }
            watched_flush_changes();
            watch_cursor_save("acct.history_cursor", j->s.profile, j->history_cursor);
            if (j->nhistory_delta >= 500 && !g_push_at) account_changed();
        }
        watched_flush_titles();
        if (j->tv_home) {
            char *path = str_printf("%s/home-tv.json", store_dir());
            char *previous = path ? file_read_all(path, NULL) : NULL;
            if (path && (!previous || strcmp(previous, j->tv_home))) {
                ensure_dir(store_dir());
                if (file_write_all(path, j->tv_home, strlen(j->tv_home)) == 0) g_addons_version++;
            }
            free(previous);
            free(path);
        }
        if (j->coll_pushed) coll_mark_pushed(j->coll_push);
        if (j->coll_remote) coll_replace(j->coll_remote, j->bootstrap == 2);
        load_sync_status();
        if (j->ok) {
            if (j->bootstrap) settings_set("acct.bootstrap", "0");
            g_state = SYNC_OK;
            g_last_ok = now_ms();
            g_sync_epoch = epoch_ms();
            char stamp[32];
            snprintf(stamp, sizeof stamp, "%llu", (unsigned long long)g_sync_epoch);
            char *path = str_printf("%s/last-sync.txt", store_dir());
            if (path) file_write_all(path, stamp, strlen(stamp));
            free(path);
            snprintf(g_msg, sizeof(g_msg), "Synced");
        } else {
            g_state = SYNC_ERROR;
            snprintf(g_msg, sizeof(g_msg), "%s", j->err[0] ? j->err : "Sync failed");
            snprintf(g_last_sync_error, sizeof g_last_sync_error, "%s", g_msg);
            char *path = str_printf("%s/last-sync-error.txt", store_dir());
            if (path) file_write_all(path, g_last_sync_error, strlen(g_last_sync_error));
            free(path);
            if (strstr(g_msg, "Sign in again")) account_sign_out();
        }
        g_local_version++;
        fill_missing_info();
    }
    session_clear(&j->s);
    api_addons_free(j->local_addons, j->nlocal_addons);
    api_addons_free(j->remote_addons, j->nremote_addons);
    api_progress_free(j->push_prog, j->npush_prog);
    api_progress_free(j->remote_prog, j->nremote_prog);
    api_library_free(j->lib_add, j->nlib_add);
    api_library_free(j->lib_del, j->nlib_del);
    api_library_free(j->remote_lib, j->nremote_lib);
    api_library_events_free(j->lib_events, j->nlib_events);
    free(j->tv_home);
    api_watched_free(j->watched, j->nwatched);
    api_watched_free(j->history_delta, j->nhistory_delta);
    api_progress_free(j->progress_delta, j->nprogress_delta);
    watched_changes_free(j->watch_changes, j->nwatch_changes);
    api_profiles_free(j->profiles, j->nprofiles);
    api_avatars_free(j->avatars, j->navatars);
    free(j->coll_push);
    free(j->coll_remote);
    free(j);
}

void account_sync_now(void) {
    if (g_demo || !account_signed_in() || g_running || g_profile_op_busy) return;
    SyncJob *j = calloc(1, sizeof(SyncJob));
    if (!j) return;
    j->gen = g_session_gen;
    session_copy(&j->s, &g_s);
    j->pull_avatars = g_navatars == 0;
    const char *b = settings_get("acct.bootstrap");
    j->bootstrap = b ? atoi(b) : 0;
    const char *ad = settings_get("acct.addons_dirty");
    j->addons_dirty = ad && atoi(ad);

    /* add-ons */
    if (g_naddons > 0) j->local_addons = calloc((size_t)g_naddons, sizeof(ApiAddon));
    for (int i = 0; j->local_addons && i < g_naddons; i++) {
        j->local_addons[i].url = xstrdup(g_addons[i]->manifest_url);
        j->local_addons[i].name = xstrdup(g_addons[i]->loaded ? g_addons[i]->name : NULL);
        j->local_addons[i].enabled = 1;
        j->local_addons[i].sort_order = i;
        j->nlocal_addons++;
    }

    j->pull_tv_home = vn_setting_on("home.follow_tv", 0);
    if (!j->bootstrap) {
        j->progress_cursor_valid = watch_cursor_load("acct.progress_cursor", j->s.profile, &j->progress_cursor);
        j->history_cursor_valid = watch_cursor_load("acct.history_cursor", j->s.profile, &j->history_cursor);
    }
    j->watch_changes = calloc(MAX_PUSH, sizeof(*j->watch_changes));
    if (j->watch_changes) j->nwatch_changes = watched_pending(j->watch_changes, MAX_PUSH);

    /* progress to push: dirty entries (all entries on first sign-in) */
    const Progress *dirty[MAX_PUSH];
    int nd = progress_dirty_list(dirty, MAX_PUSH);
    if (nd > 0) j->push_prog = calloc((size_t)nd, sizeof(ApiProgress));
    for (int i = 0; j->push_prog && i < nd; i++) {
        const Progress *p = dirty[i];
        ApiProgress *a = &j->push_prog[j->npush_prog++];
        a->content_id = xstrdup(p->meta_id);
        a->content_type = xstrdup(p->type);
        a->video_id = xstrdup(p->video_id);
        a->season = a->episode = -1;
        if (p->type && !strcmp(p->type, "series")) {
            if (!p->episode_label || sscanf(p->episode_label, "S%dE%d", &a->season, &a->episode) != 2)
                video_id_episode(p->video_id, &a->season, &a->episode);
        }
        a->removed = p->removed;
        a->position = p->position_ms;
        a->duration = p->duration_ms;
        a->last_watched = p->last_watched ? p->last_watched : epoch_ms();
    }

    /* library: pending ops, plus the whole local library on first sign-in */
    const LibraryOp *ops;
    int nops = library_pending(&ops);
    const LibraryItem *all[500];
    int nall = j->bootstrap == 1 ? library_list(all, 500) : 0;
    j->lib_add = calloc((size_t)(nops + nall + 1), sizeof(ApiLibraryItem));
    j->lib_del = calloc((size_t)(nops + 1), sizeof(ApiLibraryItem));
    if (j->lib_add && j->lib_del) {
        for (int i = 0; i < nall; i++) {
            ApiLibraryItem *x = &j->lib_add[j->nlib_add++];
            x->content_id = xstrdup(all[i]->id);
            x->content_type = xstrdup(all[i]->type);
            x->name = xstrdup(all[i]->name);
            x->poster = xstrdup(all[i]->poster);
            libmeta_copy(&x->meta, &all[i]->meta);
            x->added_at = all[i]->meta.added_at ? all[i]->meta.added_at : (uint64_t)epoch_ms();
        }
        for (int i = 0; i < nops; i++) {
            ApiLibraryItem *x = ops[i].add ? &j->lib_add[j->nlib_add++] : &j->lib_del[j->nlib_del++];
            x->content_id = xstrdup(ops[i].id);
            x->content_type = xstrdup(ops[i].type);
            x->name = xstrdup(ops[i].name);
            x->poster = xstrdup(ops[i].poster);
            libmeta_copy(&x->meta, &ops[i].meta);
            x->added_at = ops[i].meta.added_at ? ops[i].meta.added_at : ops[i].at;
        }
        j->nops = nops;
    }

    /* library cursor for this profile ("profile:event_id"); none, or a fresh sign-in / profile switch = bootstrap */
    {
        const char *c = settings_get("acct.libcursor");
        int prof = 0;
        long cur = -1;
        if (c && sscanf(c, "%d:%ld", &prof, &cur) == 2 && prof == (j->s.profile > 0 ? j->s.profile : 1) && cur >= 0 && !j->bootstrap)
            j->lib_cursor_in = cur;
        else j->lib_snapshot = 1;
    }

    /* collections: push only local edits; a profile switch adopts the server copy */
    if (coll_dirty() && j->bootstrap != 2) j->coll_push = coll_dump();

    g_running = 1;
    g_state = SYNC_RUNNING;
    snprintf(g_msg, sizeof(g_msg), "Syncing...");
    g_last_attempt = now_ms();
    g_push_at = 0;
    jobs_submit(sync_work, sync_done, j);
}

void account_tick(void) {
    qr_tick();
    if (g_demo || !account_signed_in() || g_running || g_profile_op_busy) return;
    uint64_t now = now_ms();
    if (g_push_at && now >= g_push_at) { account_sync_now(); return; }
    uint64_t base = g_last_ok > g_last_attempt ? g_last_ok : g_last_attempt;
    if (base && now - base > SYNC_INTERVAL_MS) account_sync_now();
}

/* ------------------------------------------------------------------ */
/* names/posters for entries that came from the server                */

typedef struct {
    char *type, *id;
    AddonRef refs[MAX_ADDONS];
    int nrefs;
    Meta *meta;
} InfoJob;

static void info_work(void *ud) {
    InfoJob *j = ud;
    for (int i = 0; i < j->nrefs && !j->meta; i++) {
        Addon stub;
        addonref_stub(&j->refs[i], &stub);
        j->meta = addon_fetch_meta(&stub, j->type, j->id);
    }
}

static void info_done(void *ud) {
    InfoJob *j = ud;
    if (j->meta) {
        progress_set_info(j->id, j->meta->name, j->meta->poster);
        progress_save();
        g_local_version++;
    }
    meta_free(j->meta);
    for (int i = 0; i < j->nrefs; i++) addonref_free(&j->refs[i]);
    free(j->type);
    free(j->id);
    free(j);
}

static void fill_missing_info(void) {
    const Progress *list[20];
    int n = progress_continue_list(list, 20);
    for (int i = 0; i < n; i++) {
        const Progress *p = list[i];
        if (p->poster && p->name && strcmp(p->name, p->meta_id) != 0) continue;
        InfoJob *j = calloc(1, sizeof(InfoJob));
        if (!j) return;
        j->type = xstrdup(p->type);
        j->id = xstrdup(p->meta_id);
        for (int k = 0; k < g_naddons; k++)
            if (addon_supports(g_addons[k], "meta", p->type, p->meta_id))
                j->refs[j->nrefs++] = addonref_make(g_addons[k]);
        if (j->nrefs == 0) { free(j->type); free(j->id); free(j); continue; }
        jobs_submit(info_work, info_done, j);
    }
}
