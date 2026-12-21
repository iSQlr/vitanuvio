/* VitaNuvio (Astro UI): shared declarations. */
#ifndef VN_H
#define VN_H

#include "astro/astro.h"
#include "addon.h"
#include "common.h"
#include "store.h"

#define TH (as_theme())

/* ---------------- add-on registry (main thread only) ---------------- */
#define MAX_ADDONS 32
extern Addon *g_addons[MAX_ADDONS];
extern int g_naddons;
extern int g_addons_version;      /* bumps when the list or a manifest changes */
extern int g_manifests_pending;

void reg_load(void);
void reg_reload(void);   /* after the store switched profile */
void reg_save(void);
Addon *reg_by_url(const char *manifest_url);
void reg_install(const char *input_url);   /* validates in the background, toasts the result */
void reg_remove(int index);
void reg_move(int index, int delta);
void reg_set_enabled(int index, int enabled);
void app_addons_set_urls(char **urls, int n); /* from account sync */

typedef struct {
    char *base_url;
    char *name;
} AddonRef;
AddonRef addonref_make(const Addon *a);
void addonref_free(AddonRef *r);
void addonref_stub(const AddonRef *r, Addon *stub);

/* ---------------- playback context (details -> streams -> player) ---------------- */
typedef struct {
    char *type, *meta_id, *name, *poster;
    char *video_id, *ep_label, *ep_title;
    char **q_ids, **q_labels, **q_titles;   /* following episodes */
    int nq;
    int tonight;
    int fast_resume, direct_provider, live_tv, channel_ring;
    int release_year;
    uint64_t recovery_ms, sleep_until;
} PlayCtx;
int vn_recovery_load(PlayCtx *ctx, char **addon, int *started);
void vn_recovery_save(const PlayCtx *ctx, const char *addon, uint64_t position, int started);
void vn_recovery_clear(void);
uint64_t vn_stream_identity(const Stream *stream);
void vn_export_playback_report(void);
int vn_episode_watched(const char *meta_id, const char *video_id, int season, int episode);
char *vn_media_state_path(const char *kind, const char *id);
int tonight_add(const PlayCtx *ctx);
int tonight_count(void);
const PlayCtx *tonight_at(int index);
int tonight_take(int index, PlayCtx *ctx);
#define PLAYCTX_MAX_QUEUE 64
void playctx_copy(PlayCtx *dst, const PlayCtx *src);
void playctx_clear(PlayCtx *c);
void playctx_queue_add(PlayCtx *c, const char *id, const char *label, const char *title);
int playctx_advance(PlayCtx *dst, const PlayCtx *c);
/* Context for playing meta->videos[vidx], queueing the episodes after it. */
void playctx_for_episode(PlayCtx *c, const Meta *m, int vidx, const char *type, const char *meta_id,
                         const char *name, const char *poster);
void vn_episode_label(const Video *v, char *out, size_t n);   /* "S1E2" / "Special 3" */

/* Streams */
void stream_copy(Stream *dst, const Stream *src);
/* Compatibility badge (green Plays / orange May not play / red Won't play), right edge at x. Returns its width. */
float vn_compat_badge(float right, float cy, Compat c);
float vn_compat_badge_w(Compat c);
/* A run of spaces at least w px wide in AS_T_BODY (reserves room in an AsRowSpec value). */
const char *vn_spacer(float w);
void vn_strip_symbols(char *s);   /* remove emoji / pictographs, tidy spaces */

/* ---------------- network images -> AsImage ---------------- */
void img_init(void);
void img_pump(void);                               /* once per frame, main thread */
const AsImage *img_get(const char *url, int max_side);   /* NULL until loaded */
const AsImage *img_circle(const char *url, int diameter, float *fade);   /* cropped to a disc */
int img_state(const char *url, int max_side);      /* 1 ready, 0 loading, -1 failed/none */
void img_playback(int active);
void vn_resume_channel(int sports);
void vn_channel_result(const char *name, int success, int struggling);
void vn_channel_favourite(const char *name);
int vn_channel_delay(const char *name);
void vn_channel_set_delay(const char *name, int delay);
int vn_channel_saved(const char *name);
int vn_channel_limit(const char *name);
void img_clear(void);                              /* free every texture (before playback) */
/* Art for a cover: image if ready, else Astro's placeholder for the title. */
AsArt vn_art(const char *url, int max_side, const char *title, const char *meta);
/* Cover art cropped to exactly w x h px with Astro's rounded corners baked in. */
AsArt vn_cover_art(const char *url, int w, int h, const char *title, const char *meta);
/* Draws an image cropped to fill r (backdrops). */
void vn_image_cover(const AsImage *img, AsRect r, float alpha);

/* ---------------- text input (system keyboard on the Vita) ---------------- */
typedef void (*TextCb)(const char *text, void *ud);  /* text NULL = cancelled */
void vn_text_init(void);
void vn_text_open(const char *title, const char *initial, int password, TextCb cb, void *ud);
int vn_text_active(void);
void vn_text_pump(void);

/* ---------------- screens ---------------- */
typedef struct VnScreen VnScreen;
struct VnScreen {
    void (*frame)(VnScreen *s);      /* input + drawing for one frame */
    void (*resume)(VnScreen *s);     /* became the top screen again (optional) */
    void (*close)(VnScreen *s);      /* immediate cleanup when removed from the stack */
    void (*destroy)(VnScreen *s);    /* free owned data (not the struct) */
    int refs;                        /* outstanding async jobs */
    int closed;
};
void vn_push(VnScreen *s);
void vn_pop(void);                   /* deferred to the end of the frame */
void vn_replace(int npop, VnScreen *s);
VnScreen *vn_top(void);
void vn_end_frame(void);
void vn_screen_retain(VnScreen *s);
int vn_screen_release(VnScreen *s);  /* 1 if still alive */
void vn_toast(const char *msg);
void vn_toast_ok(const char *msg);
void vn_toast_err(const char *msg);
void vn_request_exit(void);
int vn_should_exit(void);

VnScreen *scr_main_create(void);    /* tabs: Home, Search, My List, Add-ons, Account */
VnScreen *scr_main_create_at(int tab, const char *home_type);
void vn_movietv_tab(AsGrid *grid, int input);
VnScreen *scr_profiles_create(int at_start);   /* "Who's watching?" */
/* A Nuvio profile's avatar: its picture, else its initial on its colour. */
void vn_profile_avatar(int pos, float cx, float cy, float rad, float alpha);
VnScreen *scr_details_create(const char *type, const char *id, const char *name, const char *poster);
VnScreen *scr_folder_create(const char *coll_id, const char *folder_id);
/* Poster grid of items in area. Returns the item chosen this frame (✕ / tap), -1 none;
 * *long_press gets an item long-pressed or □ pressed on (-1 none). */
int vn_poster_grid(AsId id, AsRect area, const MetaPreview *items, int n, AsGrid *g, bool input, int cols, int *long_press);
#define VN_MOVIEBOX_NAME "StreamPlay · MovieBox"
int vn_moviebox_supports(const PlayCtx *ctx);
int vn_moviebox_find(const PlayCtx *ctx, StreamList *out);
#define VN_ANIZONE_NAME "StreamPlay · AniZone"
int vn_anizone_installed(void);
int vn_anizone_supports(const PlayCtx *ctx);
int vn_anizone_find(const PlayCtx *ctx, StreamList *out);
int vn_fmovies_supports(const PlayCtx *ctx);
int vn_fmovies_alpha_mode(void);
int vn_fmovies_find(const PlayCtx *ctx, int alpha, StreamList *out);
VnScreen *scr_streams_create(const PlayCtx *ctx, const char *binge, const char *addon, int autoplay);
VnScreen *scr_player_create(const StreamList *streams, int index, const PlayCtx *ctx);

/* Shared bits */
void vn_back_title(AsRect bar, const char *title, const char *meta); /* "○ title · meta" top bar */
void vn_status(float right, float cy);   /* clock + battery % + battery icon */

#define VN_VERSION "1.0.4"
#define VN_AUTHOR "iSQlr"
#define VN_REPO_URL "https://github.com/iSQlr/vitanuvio"
#define VN_DONATE_URL "https://ko-fi.com/isqlr"

/* Scrollable list of rows in area. Returns the row chosen this frame (✕ or tap), else -1.
 * *cycle (may be NULL) gets -1 / +1 when Left / Right is pressed on the focused row. */
typedef struct VnLive VnLive;
void vn_cricfy_tab(VnLive **slot, bool input);
void vn_live_tab(VnLive **live, VnScreen *owner, bool input);
int vn_live_direct(const VnLive *live);
int vn_live_modal(const VnLive *live);
void vn_live_leave(VnLive *live);
void vn_live_free(VnLive *live);
int vn_list(AsId id, AsRect area, const AsRowSpec *rows, int n, AsList *l, bool input, int *cycle);

/* A centred picker sheet: title + options; draw it last each frame. */
typedef struct {
    int open;
    char title[64];
    char **opts;
    int n;
    AsList l;
    int tag;            /* caller's meaning */
} VnChoice;
void vn_choice_open(VnChoice *c, const char *title, const char *const *opts, int n, int selected, int tag);
int vn_choice_frame(VnChoice *c);   /* index chosen this frame, -1 none (closes itself on choose/back) */
void vn_choice_free(VnChoice *c);

int vn_open_url(const char *url);   /* system browser; 0 ok */

/* Home rows: every catalog that can appear on Home, in the user's order. */
typedef struct {
    Addon *a;
    AddonCatalog *c;
    int visible;
    char key[400];      /* manifest|type|id */
} HomeCat;
#define MAX_HOME_CATS 96
int vn_home_catalogs(HomeCat *out, int max);
/* Home layouts (scr_main.c): Cinema, Showcase, Wide, Compact, Poster wall; setting "home.layout" */
int vn_home_layout(void);
int vn_home_layout_count(void);
const char *vn_home_layout_name(int i);
const char *vn_home_layout_blurb(int i);
void vn_home_save(const HomeCat *cats, int n);
int vn_setting_on(const char *key, int def);    /* "1"/"0" settings */

/* ---------------- library saves with full details (for the Nuvio library) ---------------- */
int vn_library_toggle_preview(const MetaPreview *p);   /* returns the new state */
int vn_library_toggle_meta(const char *type, const char *id, const char *name, const char *poster, const Meta *m);

/* ---------------- updates (GitHub releases) ---------------- */
typedef enum { UP_IDLE, UP_CHECKING, UP_CURRENT, UP_AVAILABLE, UP_FAILED, UP_DOWNLOADING, UP_READY, UP_DL_FAILED } UpState;
void up_check(int quiet);           /* ask GitHub for the newest release (quiet: no toast unless newer) */
void up_download(void);             /* fetch the newest VPK to up_file() and verify it */
UpState up_state(void);
const char *up_latest(void);        /* newest tag, e.g. "v1.0.0-beta.4" ("" unknown) */
const char *up_notes(void);         /* its release notes (markdown-ish) */
long up_size(void);                 /* its VPK size in bytes */
long up_downloads(void);            /* total downloads across releases, -1 unknown */
int up_counts_stale(void);          /* the count is the last one seen, not fresh */
const char *up_message(void);       /* last error */
const char *up_file(void);          /* where the downloaded VPK is saved */
int up_launch_installer(void);      /* save state and open VitaShell (0 ok) */
int vn_version_newer(const char *a, const char *b);
VnScreen *scr_tonight_create(void);
void vn_download_tick(void);
void vn_download_episode(const PlayCtx *ctx, const char *preferred_addon, int wifi_only);
VnScreen *scr_downloads_create(void);
VnScreen *scr_updates_create(void);   /* Settings › Updates */
/* QR code for text, drawn dark-on-white filling r (square) */
void vn_qr(const char *text, AsRect r);

/* the root screen's tabs */
enum { TAB_HOME, TAB_SEARCH, TAB_LIST, TAB_SETTINGS, TAB_MOVIETV, TAB_COUNT };
void vn_settings_tab(bool input);    /* Settings tab body (scr_settings.c) */
void vn_apply_appearance(void);      /* theme + clock from settings */
const char *vn_type_label(const char *type);

#endif
