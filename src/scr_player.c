/* Player (Aurora): the picture fills the screen; the chrome (title, seek bar,
 * transport, options) fades in over soft shades and steps aside after a few
 * seconds of playback.
 *
 *   ✕ show chrome / press the focused control   □ play / pause
 *   L / R  back 10 s / forward 30 s             △ audio boost (or play the next episode)
 *   options row: Episodes · Subtitles · Audio · Quality · Source · Aspect (each opens a side panel)
 *   double tap the left / right third of the picture: back / forward 10 s */
#include "vn.h"
#include "player.h"
#include "account.h"
#include "jobs.h"
#include "json.h"
#include "media.h"
#include "net.h"
#include "subs.h"
#include "transcode.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define BOOST_MIN 100
#define BOOST_MAX 300
#define BOOST_STEP 10
#define CHROME_IDLE 3.5f
#define SAVE_EVERY_MS 10000
#define CONNECT_TIMEOUT_MS 60000
#define UPNEXT_LEAD_MS 30000
#define COUNTDOWN_S 8.0f
#define MAX_SEASONS 64
#define PANEL_MAX 240

enum { B_BOOST, B_BACK10, B_PLAY, B_FWD10, B_NEXT, B_COUNT };
enum { Z_BUTTONS, Z_SEEK, Z_BOOST, Z_OPTIONS };
enum { O_EPISODES, O_SUBS, O_AUDIO, O_QUALITY, O_SOURCE, O_ASPECT, O_TOOLS, O_COUNT };
enum { P_NONE, P_EPISODES, P_SUBS, P_AUDIO, P_QUALITY, P_SOURCE, P_ASPECT, P_TOOLS, P_TIMING, P_SLEEP, P_SEGMENTS };

typedef struct {
    VnScreen base;
    PlayCtx ctx;
    Stream *streams;
    int nstreams, cur;
    int zone, btn, opt;
    float idle;
    float buffering_elapsed, scrub_held, scrub_repeat;
    int scrub_direction, startup_fallback, download_next_requested;
    uint64_t opening_at, first_frame_ms;
    unsigned buffering_events, source_attempts;
    int was_buffering;
    uint64_t buffering_started, buffering_ms;
    char report_format[16], report_error[96];
    bool chrome;
    int boost;
    int64_t seek_target;     /* pending seek (-1 none) */
    float seek_commit;       /* seconds until the pending seek is sent */
    uint64_t last_save;
    uint64_t checkpoint, known_duration, transcode_offset;
    int failure_saved, resuming, recovery_used;
    int recovery_started, audio_applied, first_frame;
    uint64_t recovery_saved;
    char *audio_lang, *sub_lang;
    int quality_limit;
    int ended_handled;
    float countdown;         /* > 0: next episode starts when it reaches 0 */
    int upnext_dismissed;
    int64_t segment_start[2], segment_end[2], manual_start[2], manual_end[2];
    unsigned custom_segments;
    int sleep_at_end, sub_offset;
    uint64_t replay_until;
    int replay_sub_generation, replay_started;
    int source_saved, bookmark_browsing;
    uint64_t bookmarks[3], bookmark_pending;
    char bookmark_names[3][48];
    int bookmark_was_paused;
    int nbookmarks;
    float last_tap_t;
    int last_tap_side;
    /* side panel */
    int panel, panel_last;
    AsList plist;
    /* subtitles */
    SubTrack *subs;
    int nsubs, subs_pending;
    int sub_sel;             /* -1 off */
    int sub_gen, sub_loading, sub_auto;
    SubCue *cues;
    int ncues;
    /* episodes */
    Meta *meta;
    int meta_state;          /* 0 loading, 1 ready, -1 failed / not a series */
    int season;              /* season shown in the panel */
    int wait_manifests;      /* opened before the add-ons finished loading */
    int skip_ms;             /* skip interval from Settings › Player */
    int autoplay;
    int transcode_mode;      /* 0 off, 1 retry through server after failure, 2 always */
    int transcode_attempted;
    int transcoded;
    int seek_warning;
    AsType sub_type;
    /* right stick: volume (up / down) and brightness (left / right) */
    float stick_t;
    int delay_ms;
    int stats_visible, cinema, live_retries, live_marked, live_slow;
    uint64_t healthy_since;
    int hud;                 /* 1 volume, 2 brightness */
    float hud_t;
    int touched_bright;
} Player;

/* ------------------------------------------------------------------ progress + navigation */

static void save_progress(Player *p, int finished) {
    if (p->bookmark_browsing) return;
    uint64_t dur = p->known_duration;
    if (!dur || p->checkpoint < dur * 95 / 100) finished = 0;
    uint64_t pos = finished ? dur : p->checkpoint;
    if (!p->ctx.video_id || pos < 5000 || (p->resuming && !finished)) return;
    if (dur && pos > dur) pos = dur;
    const Progress *previous = progress_get(p->ctx.video_id);
    p->last_save = now_ms();
    if (!finished && previous && previous->position_ms == pos && previous->duration_ms == dur) return;
    progress_update(p->ctx.video_id, p->ctx.meta_id, p->ctx.type, p->ctx.name,
                    p->ctx.poster ? p->ctx.poster : previous ? previous->poster : NULL, p->ctx.ep_label, pos, dur);
    if (finished) {
        int se = -1, ep = -1;
        if (p->ctx.type && !strcmp(p->ctx.type, "series")) {
            if (!p->ctx.ep_label || sscanf(p->ctx.ep_label, "S%dE%d", &se, &ep) != 2)
                video_id_episode(p->ctx.video_id, &se, &ep);
        }
        WatchedItem item = { se, ep };
        watched_queue(p->ctx.meta_id, p->ctx.type, p->ctx.name, &item, 1, 1);
        if (p->ctx.nq > 0)
            progress_set_next_up(p->ctx.q_ids[0], p->ctx.meta_id, p->ctx.type, p->ctx.name, p->ctx.poster, p->ctx.q_labels[0]);
    }
    progress_save();
    account_changed();
    g_local_version++;
}

static const Stream *cur_stream(Player *p) { return p->nstreams ? &p->streams[p->cur] : NULL; }

static void save_playback_report(Player *p) {
    const char *format = pl_format();
    if (*format) snprintf(p->report_format, sizeof p->report_format, "%s", format);
    const char *error = pl_error();
    if (pl_state() == PL_FAILED && error && *error) {
        const char *http = strstr(error, "HTTP ");
        int status = http ? atoi(http + 5) : 0;
        if (status >= 100 && status <= 599) snprintf(p->report_error, sizeof p->report_error, "HTTP %d", status);
        else snprintf(p->report_error, sizeof p->report_error, "%s",
                      (strstr(error, "too long") || strstr(error, "did not open within")) ? "Startup timed out before the first frame" :
                      strstr(error, "connect") ? "Connection failed" : "Source or decoder failed");
    }
    char report[512];
    uint64_t buffering_ms = p->buffering_ms;
    if (p->was_buffering) buffering_ms += now_ms() - p->buffering_started;
    int n = snprintf(report, sizeof report, "VitaNuvio playback report\nFormat: %s\nPhase: %s\n"
                     "Source attempts: %u\nTime to first frame (ms, latest attempt): %llu\n"
                     "Buffering events: %u\nBuffering time (ms): %llu\nLast error: %s\n",
                     *p->report_format ? p->report_format : "Unknown",
                     pl_state() == PL_FAILED ? "Failed" : p->was_buffering ? "Buffering" : p->first_frame ? "Playing" : "Opening",
                     p->source_attempts, (unsigned long long)p->first_frame_ms, p->buffering_events,
                     (unsigned long long)buffering_ms, *p->report_error ? p->report_error : "None recorded");
    char *path = str_printf("%s/playback-report-last.txt", store_dir());
    if (path && n > 0 && (size_t)n < sizeof report) file_write_all(path, report, (size_t)n);
    free(path);
}

static void begin_attempt(Player *p) {
    p->opening_at = now_ms();
    p->scrub_direction = 0;
    p->first_frame = 0;
    p->first_frame_ms = 0;
    p->healthy_since = 0;
    p->buffering_elapsed = 0;
    p->report_format[0] = 0;
    p->source_attempts++;
}

static void record_recovery(Player *p, const Stream *st, int started) {
    save_playback_report(p);
    if (started && !p->ctx.direct_provider) vn_recovery_save(&p->ctx, st ? st->addon_name : NULL, p->checkpoint, started);
    p->recovery_started = started;
    if (!started) p->audio_applied = 0;
    p->recovery_saved = now_ms();
}

static int open_transcoded(Player *p, const Stream *st) {
    if (st->fixed_height < 0) return 0;
    const char *server = settings_get("player.transcode_server");
    char err[160] = "";
    char *url = vn_transcode_url(server, st, err, sizeof err);
    if (!url) {
        vn_toast_err(*err ? err : "Couldn't create transcoding address");
        return 0;
    }
    if (p->checkpoint >= 5000) {
        char *query = strchr(url, '?');
        char *resume_url = query ? str_printf("%.*s/resume%s&start_ms=%llu", (int)(query - url), url, query,
                                              (unsigned long long)p->checkpoint) : NULL;
        free(url);
        if (!resume_url) return 0;
        url = resume_url;
    }
    p->transcode_offset = p->checkpoint >= 5000 ? p->checkpoint : 0;
    p->failure_saved = 0;
    p->transcoded = 1;
    p->seek_warning = 0;
    p->seek_target = -1;
    p->seek_commit = 0;
    begin_attempt(p);
    if (!p->ctx.direct_provider) vn_recovery_save(&p->ctx, st ? st->addon_name : NULL, p->checkpoint, 0);
    pl_open(url, NULL, NULL, 0, 0);
    record_recovery(p, st, 0);
    free(url);
    vn_toast("Playing through the transcoding server");
    return 1;
}

static void open_stream(Player *p, const Stream *st, uint64_t resume_ms) {
    p->checkpoint = resume_ms;
    p->source_saved = 0;
    p->resuming = resume_ms > 0;
    p->failure_saved = 0;
    p->transcode_offset = 0;
    p->transcoded = 0;
    p->transcode_attempted = 0;
    p->seek_warning = 0;
    if (p->transcode_mode == 2 && !p->quality_limit) {
        p->transcode_attempted = 1;
        if (open_transcoded(p, st)) return;
    }
    begin_attempt(p);
    if (!p->ctx.direct_provider) vn_recovery_save(&p->ctx, st->addon_name, p->checkpoint, 0);
    int height = st->fixed_height < 0 ? st->fixed_height :
        p->quality_limit ? p->quality_limit : st->fixed_height;
    if (p->ctx.live_tv && p->quality_limit) height = -p->quality_limit;
    if (p->ctx.channel_ring && !height) height = -vn_channel_limit(st->name);
    if (vn_setting_on("player.saver", 0) && (!height || height > 360 || height < -360))
        height = -360;
    if (height)
        pl_open_limited(st->url, st->hdr_names, st->hdr_values, st->nhdr, resume_ms, height);
    else pl_open(st->url, st->hdr_names, st->hdr_values, st->nhdr, resume_ms);
    p->delay_ms = p->ctx.channel_ring ? vn_channel_delay(st->name) : 0;
    pl_audio_delay(p->delay_ms);
    record_recovery(p, st, 0);
}

/* hand over to the stream picker for another episode, auto-playing a matching stream */
static void play_ctx(Player *p, const PlayCtx *next) {
    PlayCtx continuation = *next;
    continuation.sleep_until = p->ctx.sleep_until;
    const Stream *st = cur_stream(p);
    int same_title = st && !strcmp(p->ctx.meta_id, next->meta_id);
    VnScreen *s = scr_streams_create(&continuation, same_title ? st->binge_group : NULL, same_title ? st->addon_name : NULL, 1);
    pl_close();
    vn_replace(2, s);   /* this player and the old stream list */
}

static void play_next(Player *p) {
    PlayCtx next;
    if (!(p->ctx.tonight ? tonight_take(0, &next) : playctx_advance(&next, &p->ctx))) return;
    play_ctx(p, &next);
    playctx_clear(&next);
}

static uint64_t shown_pos(Player *p) { return p->seek_target >= 0 ? (uint64_t)p->seek_target : pl_pos_ms(); }

static int seek_by(Player *p, int64_t delta) {
    if (p->transcoded) {
        if (!p->seek_warning) {
            vn_toast("Seeking is unavailable for server-transcoded playback");
            p->seek_warning = 1;
        }
        return 0;
    }
    int64_t t = (int64_t)shown_pos(p) + delta;
    int64_t dur = (int64_t)pl_dur_ms();
    if (t < 0) t = 0;
    if (dur > 0 && t > dur - 2000) t = dur - 2000;
    if (t < 0) t = 0;
    p->seek_target = t;
    p->seek_commit = 0.45f;
    p->idle = 0;
    return 1;
}

typedef struct {
    Player *player;
    char *url;
    int64_t start[2], end[2];
} SegmentJob;

static void segment_work(void *data) {
    SegmentJob *job = data;
    char *body = NULL;
    size_t len = 0;
    int status = http_request_verified("GET", job->url, NULL, 0, NULL, 0, &body, &len, 16384);
    JNode *root = status == 200 ? json_parse(body, len) : NULL;
    const char *names[] = { "intro", "outro" };
    const char *absent[] = { "no_intro", "no_outro" };
    for (int i = 0; i < 2; i++) {
        JNode *segment = json_get(root, names[i]);
        double start = json_num(segment, "start_ms", -1), end = json_num(segment, "end_ms", -1);
        if (!json_bool(root, absent[i], 0) && start >= 0 && end > start && end <= 86400000 &&
            end - start >= 500 && end - start <= 900000) {
            job->start[i] = (int64_t)start;
            job->end[i] = (int64_t)end;
        }
    }
    json_free(root);
    free(body);
}

static void segment_done(void *data) {
    SegmentJob *job = data;
    Player *p = job->player;
    memcpy(p->segment_start, job->start, sizeof job->start);
    memcpy(p->segment_end, job->end, sizeof job->end);
    free(job->url);
    free(job);
    vn_screen_release(&p->base);
}

static void load_manual_segments(Player *p, int template) {
    char *path = vn_media_state_path(template ? "skip-template" : "skip-markers",
                                     template ? p->ctx.meta_id : p->ctx.video_id);
    char *data = path ? file_read_all(path, NULL) : NULL;
    long long start[2], end[2];
    unsigned mask;
    if (data && sscanf(data, "%u %lld %lld %lld %lld", &mask, &start[0], &end[0], &start[1], &end[1]) == 5) {
        for (int i = 0; i < 2; i++) {
            if (start[i] < 0 || start[i] > 86400000 || end[i] > 86400000) continue;
            if ((mask & (1u << i)) && end[i] > start[i]) p->custom_segments |= 1u << i;
            p->manual_start[i] = start[i];
            p->manual_end[i] = end[i];
        }
    }
    free(path);
    free(data);
}

static void save_manual_segments(Player *p) {
    char record[128];
    unsigned mask = p->custom_segments;
    for (int i = 0; i < 2; i++)
        if (p->manual_end[i] <= p->manual_start[i]) mask &= ~(1u << i);
    snprintf(record, sizeof record, "%u %lld %lld %lld %lld", mask,
             (long long)p->manual_start[0], (long long)p->manual_end[0],
             (long long)p->manual_start[1], (long long)p->manual_end[1]);
    char *saved = vn_media_state_path("skip-markers", p->ctx.video_id);
    if (saved) file_write_all(saved, record, strlen(record));
    free(saved);
    if (mask && p->ctx.type && !strcmp(p->ctx.type, "series")) {
        saved = vn_media_state_path("skip-template", p->ctx.meta_id);
        if (saved) file_write_all(saved, record, strlen(record));
        free(saved);
    }
}

static int64_t segment_end(const Player *p, int segment) {
    return p->custom_segments & (1u << segment) ? p->manual_end[segment] : p->segment_end[segment];
}

static void fetch_segments(Player *p) {
    if (!vn_setting_on("player.skip_segments", 1)) return;
    const char *id = p->ctx.meta_id;
    if (!id || strncmp(id, "tt", 2) || strlen(id) < 3 || strlen(id) > 18 ||
        id[2 + strspn(id + 2, "0123456789")]) return;
    char *url = NULL;
    if (p->ctx.type && !strcmp(p->ctx.type, "series")) {
        int season = -1, episode = -1;
        if (!p->ctx.ep_label || sscanf(p->ctx.ep_label, "S%dE%d", &season, &episode) != 2)
            video_id_episode(p->ctx.video_id, &season, &episode);
        if (season >= 0 && episode > 0)
            url = str_printf("https://api.introdb.app/segments?imdb_id=%s&season=%d&episode=%d", id, season, episode);
    } else if (p->ctx.type && !strcmp(p->ctx.type, "movie")) {
        url = str_printf("https://api.introdb.app/segments?imdb_id=%s&is_movie=true", id);
    }
    if (!url) return;
    SegmentJob *job = calloc(1, sizeof *job);
    if (!job) { free(url); return; }
    job->player = p;
    job->url = url;
    vn_screen_retain(&p->base);
    jobs_submit(segment_work, segment_done, job);
}

static int active_segment(const Player *p, uint64_t pos, uint64_t duration) {
    if (p->transcoded || !duration || p->seek_target >= 0) return -1;
    for (int i = 0; i < 2; i++) {
        int64_t end = segment_end(p, i);
        int64_t start = p->custom_segments & (1u << i) ? p->manual_start[i] : p->segment_start[i];
        if (end > start && (uint64_t)start <= pos && pos < (uint64_t)end && (uint64_t)end <= duration) return i;
    }
    return -1;
}

static void toggle_pause(Player *p) {
    int paused = !pl_paused();
    pl_pause(paused);
    if (paused) { save_progress(p, 0); account_changed(); }
    p->idle = 0;
}

static void set_boost(Player *p, int pct) {
    pct = AS_CLAMP(pct, BOOST_MIN, BOOST_MAX);
    if (pct == p->boost) return;
    p->boost = pct;
    pl_set_boost(pct);
    char v[16];
    snprintf(v, sizeof(v), "%d", pct);
    settings_set("player.boost", v);
}

static void leave(Player *p) {
    save_progress(p, 0);
    account_changed();
    vn_pop();
}

static void switch_stream(Player *p, int i) {
    if (i < 0 || i >= p->nstreams || i == p->cur) return;
    uint64_t pos = p->checkpoint;
    save_progress(p, 0);
    p->cur = i;
    p->quality_limit = 0;
    p->recovery_used = 0;
    p->seek_target = -1;
    p->ended_handled = 0;
    const Stream *st = &p->streams[i];
    if (p->ctx.channel_ring) {
        char *title = xstrdup(st->name);
        if (title) { free(p->ctx.name); p->ctx.name = title; }
        pos = p->known_duration = 0;
        p->live_retries = p->live_marked = p->live_slow = p->buffering_events = 0;
        p->audio_applied = p->startup_fallback = 0;
        p->zone = Z_BUTTONS;
    }
    open_stream(p, st, pos);
    char msg[160];
    snprintf(msg, sizeof msg, "Switching to %s", p->ctx.channel_ring ? st->name : st->addon_name ? st->addon_name : "another stream");
    vn_toast(msg);
}

static int lower_source(const Player *p) {
    int current = p->streams[p->cur].quality;
    int best = -1;
    for (int i = 0; current > 0 && i < p->nstreams; i++) {
        const Stream *stream = &p->streams[i];
        if (stream->compat != COMPAT_LIKELY || stream->quality <= 0 || stream->quality >= current) continue;
        if (best < 0 || stream->quality > p->streams[best].quality) best = i;
    }
    return best;
}

/* ------------------------------------------------------------------ subtitles (add-ons) */

typedef struct {
    Player *p;
    AddonRef ref;
    char *type, *id;
    SubTrack *tracks;
    int n;
} SubListJob;

static void sublist_work(void *ud) {
    SubListJob *j = ud;
    Addon stub;
    addonref_stub(&j->ref, &stub);
    char *url = addon_resource_url(&stub, "subtitles", j->type, j->id, NULL);
    char *data = NULL;
    size_t len = 0;
    if (url && http_get(url, NULL, 0, &data, &len, 2 * 1024 * 1024) == 200 && data)
        j->n = subs_parse_list(data, len, j->ref.name ? j->ref.name : "Subtitles", &j->tracks, 0);
    free(data);
    free(url);
}

static char *series_language(Player *p, const char *kind, const char *save) {
    if (!p->ctx.type || strcmp(p->ctx.type, "series")) return NULL;
    char *path = vn_media_state_path(kind, p->ctx.meta_id);
    if (!path) return NULL;
    if (save) file_write_all(path, save, strlen(save));
    char *result = save ? xstrdup(save) : file_read_all(path, NULL);
    free(path);
    return result;
}

static int language_matches(const char *left, const char *right) {
    if (!left || !right || !*left || !*right) return 0;
    const char *left_name = subs_lang_name(left), *right_name = subs_lang_name(right);
    return !strcasecmp(left, right) || (left_name && right_name && !strcmp(left_name, right_name));
}

static const char *pref_lang(Player *p) {
    if (p->sub_lang) return p->sub_lang;
    const char *l = settings_get("player.sublang");
    return l ? l : "";
}

static void load_sub(Player *p, int i);

static int lang_rank(Player *p, const char *lang) {
    const char *pref = pref_lang(p);
    if (*pref && strcmp(pref, "off") && lang && language_matches(lang, pref)) return 0;
    if (lang && (!strcmp(lang, "eng") || !strcmp(lang, "en"))) return 1;
    return 2;
}

static void sublist_done(void *ud) {
    SubListJob *j = ud;
    Player *p = j->p;
    if (vn_screen_release(&p->base)) {
        p->subs_pending--;
        if (j->n) {
            SubTrack *t = realloc(p->subs, sizeof(SubTrack) * (size_t)(p->nsubs + j->n));
            if (t) {
                p->subs = t;
                memcpy(p->subs + p->nsubs, j->tracks, sizeof(SubTrack) * (size_t)j->n);
                p->nsubs += j->n;
                free(j->tracks);
                j->tracks = NULL;
                j->n = 0;
                /* preferred language first, then English, then the rest by language (stable) */
                for (int a = 1; a < p->nsubs; a++)
                    for (int b = a; b > 0; b--) {
                        SubTrack *x = &p->subs[b - 1], *y = &p->subs[b];
                        int rx = lang_rank(p, x->lang), ry = lang_rank(p, y->lang);
                        int swap = ry < rx || (ry == rx && rx == 2 && strcmp(y->lang, x->lang) < 0);
                        if (!swap) break;
                        SubTrack tmp = *x; *x = *y; *y = tmp;
                        if (p->sub_sel == b) p->sub_sel = b - 1; else if (p->sub_sel == b - 1) p->sub_sel = b;
                    }
            }
        }
        /* remembered language: switch it on automatically */
        const char *pref = pref_lang(p);
        if (p->sub_auto && *pref && strcmp(pref, "off"))
            for (int i = 0; i < p->nsubs; i++)
                if (language_matches(p->subs[i].lang, pref)) { p->sub_auto = 0; load_sub(p, i); break; }
    }
    subs_free_list(j->tracks, j->n);
    addonref_free(&j->ref);
    free(j->type);
    free(j->id);
    free(j);
}

typedef struct {
    Player *p;
    int gen;
    char *url;
    SubCue *cues;
    int n;
} SubLoadJob;

static void subload_work(void *ud) {
    SubLoadJob *j = ud;
    char *data = NULL;
    size_t len = 0;
    const char *local_prefix = "file://ux0:data/video/";
    if (j->url && str_starts_with(j->url, local_prefix)) {
        const char *leaf = j->url + strlen(local_prefix);
        size_t length = strlen(leaf);
        if (length > 4 && !strpbrk(leaf, "/\\:") && !strcmp(leaf + length - 4, ".srt"))
            data = file_read_all(j->url + 7, &len);
    }
    else if (j->url && http_get(j->url, NULL, 0, &data, &len, 4 * 1024 * 1024) != 200) {
        free(data);
        return;
    }
    if (data) j->n = subs_parse_cues(data, len, &j->cues);
    free(data);
}

static void subload_done(void *ud) {
    SubLoadJob *j = ud;
    Player *p = j->p;
    if (vn_screen_release(&p->base) && j->gen == p->sub_gen) {
        p->sub_loading = 0;
        if (j->n) {
            subs_free_cues(p->cues, p->ncues);
            p->cues = j->cues;
            p->ncues = j->n;
            j->cues = NULL;
            j->n = 0;
        } else {
            p->sub_sel = -1;
            vn_toast_err("Couldn't load those subtitles");
        }
    }
    subs_free_cues(j->cues, j->n);
    free(j->url);
    free(j);
}

static void subtitle_offset(Player *p, int change, int save) {
    if (p->sub_sel < 0 || p->sub_sel >= p->nsubs) return;
    const SubTrack *track = &p->subs[p->sub_sel];
    char *key = str_printf("%s/%s/%s/%s", p->ctx.video_id ? p->ctx.video_id : "",
                           track->addon ? track->addon : "", track->lang ? track->lang : "",
                           track->id ? track->id : track->url);
    char *path = vn_media_state_path("subtitle-timing", key);
    if (save) {
        p->sub_offset = change;
        char value[24];
        snprintf(value, sizeof value, "%d", p->sub_offset);
        if (path) file_write_all(path, value, strlen(value));
    } else {
        char *value = path ? file_read_all(path, NULL) : NULL;
        p->sub_offset = value ? CLAMP(atoi(value), -30000, 30000) : 0;
        free(value);
    }
    free(path);
    free(key);
}

static void load_sub(Player *p, int i) {
    p->sub_gen++;
    subs_free_cues(p->cues, p->ncues);
    p->cues = NULL;
    p->ncues = 0;
    p->sub_loading = 0;
    if (i < 0 || i >= p->nsubs) { p->sub_sel = -1; return; }
    p->sub_sel = i;
    subtitle_offset(p, 0, 0);
    SubLoadJob *j = calloc(1, sizeof(SubLoadJob));
    if (!j) return;
    j->p = p;
    j->gen = p->sub_gen;
    j->url = xstrdup(p->subs[i].url);
    p->sub_loading = 1;
    vn_screen_retain(&p->base);
    jobs_submit(subload_work, subload_done, j);
}

static void catch_up(Player *p) {
    uint64_t from = shown_pos(p);
    if (p->transcoded || !pl_dur_ms() || !from || !seek_by(p, -15000)) return;
    if (p->sub_sel < 0 && p->nsubs) {
        p->replay_until = from;
        p->replay_started = 0;
        load_sub(p, 0);
        p->replay_sub_generation = p->sub_gen;
    }
}

static void fetch_subs(Player *p) {
    if (p->ctx.direct_provider || !p->ctx.video_id) return;
    for (int i = 0; i < g_naddons; i++) {
        if (!addon_supports(g_addons[i], "subtitles", p->ctx.type, p->ctx.video_id)) continue;
        SubListJob *j = calloc(1, sizeof(SubListJob));
        if (!j) continue;
        j->p = p;
        j->ref = addonref_make(g_addons[i]);
        j->type = xstrdup(p->ctx.type);
        j->id = xstrdup(p->ctx.video_id);
        p->subs_pending++;
        vn_screen_retain(&p->base);
        jobs_submit(sublist_work, sublist_done, j);
    }
}

static const char *lang_label(const char *code) {
    const char *n = subs_lang_name(code);
    return n ? n : code && *code && strcmp(code, "und") ? code : "Unknown language";
}

/* ------------------------------------------------------------------ episodes (meta) */

typedef struct {
    Player *p;
    char *type, *id;
    AddonRef refs[MAX_ADDONS];
    int nrefs;
    Meta *result;
} MetaJob;

static void meta_work(void *ud) {
    MetaJob *j = ud;
    for (int i = 0; i < j->nrefs && !j->result; i++) {
        Addon stub;
        addonref_stub(&j->refs[i], &stub);
        j->result = addon_fetch_meta(&stub, j->type, j->id);
    }
}

static int video_index(Player *p) {
    if (!p->meta || !p->ctx.video_id) return -1;
    for (int i = 0; i < p->meta->nvideos; i++)
        if (p->meta->videos[i].id && !strcmp(p->meta->videos[i].id, p->ctx.video_id)) return i;
    return -1;
}

static void meta_done(void *ud) {
    MetaJob *j = ud;
    Player *p = j->p;
    if (vn_screen_release(&p->base)) {
        p->meta = j->result;
        j->result = NULL;
        p->meta_state = p->meta && p->meta->nvideos ? 1 : -1;
        int vi = video_index(p);
        if (vi >= 0) {
            p->season = p->meta->videos[vi].season;
            if (!p->ctx.nq)
                for (int i = vi + 1; i < p->meta->nvideos && p->ctx.nq < PLAYCTX_MAX_QUEUE; i++) {
                    const Video *video = &p->meta->videos[i];
                    if (!video->season && p->season) break;
                    char label[32];
                    vn_episode_label(video, label, sizeof label);
                    playctx_queue_add(&p->ctx, video->id, label, video->title);
                }
        }
        else if (p->meta && p->meta->nvideos) p->season = p->meta->videos[0].season;
    }
    meta_free(j->result);
    for (int i = 0; i < j->nrefs; i++) addonref_free(&j->refs[i]);
    free(j->type);
    free(j->id);
    free(j);
}

static void fetch_meta(Player *p) {
    p->meta_state = -1;
    if (p->ctx.direct_provider || !p->ctx.type || strcmp(p->ctx.type, "series") || !p->ctx.meta_id) return;
    MetaJob *j = calloc(1, sizeof(MetaJob));
    if (!j) return;
    j->p = p;
    j->type = xstrdup(p->ctx.type);
    j->id = xstrdup(p->ctx.meta_id);
    for (int i = 0; i < g_naddons; i++)
        if (addon_supports(g_addons[i], "meta", p->ctx.type, p->ctx.meta_id)) j->refs[j->nrefs++] = addonref_make(g_addons[i]);
    p->meta_state = 0;
    vn_screen_retain(&p->base);
    jobs_submit(meta_work, meta_done, j);
}

static int seasons_list(Player *p, int *out) {
    int n = 0;
    for (int i = 0; p->meta && i < p->meta->nvideos && n < MAX_SEASONS; i++) {
        int s = p->meta->videos[i].season, found = 0;
        for (int k = 0; k < n; k++) if (out[k] == s) { found = 1; break; }
        if (!found) out[n++] = s;
    }
    if (n > 1 && out[0] == 0) { memmove(out, out + 1, sizeof(int) * (size_t)(n - 1)); out[n - 1] = 0; }
    return n;
}

static void bookmark_load(Player *p) {
    char *path = vn_media_state_path("bookmarks", p->ctx.video_id);
    FILE *file = path ? fopen(path, "r") : NULL;
    if (file) {
        char line[120];
        while (p->nbookmarks < 3 && fgets(line, sizeof line, file)) {
            char *name;
            uint64_t position = (uint64_t)strtoull(line, &name, 10);
            if (!position || name == line) continue;
            int i = p->nbookmarks++;
            p->bookmarks[i] = position;
            if (*name == '\t') {
                name++;
                name[strcspn(name, "\r\n")] = 0;
                snprintf(p->bookmark_names[i], sizeof p->bookmark_names[i], "%s", name);
            }
        }
        fclose(file);
    }
    free(path);
}

static void bookmark_save(Player *p) {
    char *path = vn_media_state_path("bookmarks", p->ctx.video_id);
    StrBuf times = { 0 };
    sb_append(&times, "");
    for (int i = 0; i < p->nbookmarks; i++)
        sb_printf(&times, "%llu\t%s\n", (unsigned long long)p->bookmarks[i], p->bookmark_names[i]);
    ensure_dir(store_dir());
    if (path && times.s && file_write_all(path, times.s, times.len) == 0)
        vn_toast_ok(p->nbookmarks ? "Bookmark saved" : "Bookmarks cleared");
    else vn_toast_err("Couldn't save bookmarks");
    free(path);
    sb_free(&times);
}

static void bookmark_named(const char *name, void *data) {
    Player *p = data;
    if (!vn_screen_release(&p->base)) return;
    if (!p->bookmark_was_paused) pl_pause(0);
    if (!name) return;
    if (p->nbookmarks == 3) {
        memmove(p->bookmarks, p->bookmarks + 1, 2 * sizeof p->bookmarks[0]);
        memmove(p->bookmark_names, p->bookmark_names + 1, 2 * sizeof p->bookmark_names[0]);
        p->nbookmarks--;
    }
    int i = p->nbookmarks++;
    p->bookmarks[i] = p->bookmark_pending;
    snprintf(p->bookmark_names[i], sizeof p->bookmark_names[i], "%s", name);
    p->bookmark_names[i][strcspn(p->bookmark_names[i], "\r\n\t")] = 0;
    bookmark_save(p);
}

static void remember_source(Player *p) {
    const Stream *source = cur_stream(p);
    if (!source || !source->addon_name || !p->ctx.meta_id) return;
    char *path = vn_media_state_path("source", p->ctx.meta_id);
    char *value = str_printf("%d\n%s\n%016llx\n%s", source->quality, source->addon_name,
                             (unsigned long long)vn_stream_identity(source), pl_format());
    if (path && value) file_write_all(path, value, strlen(value));
    free(path);
    free(value);
}

/* ------------------------------------------------------------------ side panels */

typedef struct {
    char label[128], detail[128];
    bool selected, disabled;
    int badge;   /* Compat, or -1 */
    int value;   /* what choosing it means (episode video index, track, ...) */
} PItem;

static PItem g_items[PANEL_MAX];

static int build_items(Player *p, int panel, char *title, size_t tn, char *sub, size_t sn) {
    int n = 0;
    sub[0] = 0;
    switch (panel) {
    case P_EPISODES: {
        snprintf(title, tn, "Episodes");
        if (p->meta_state == 0) { snprintf(sub, sn, "Loading\xE2\x80\xA6"); break; }
        if (p->meta_state < 0) { snprintf(sub, sn, "Episodes aren't available for this title"); break; }
        int seasons[MAX_SEASONS], ns = seasons_list(p, seasons);
        if (p->season == 0 && ns > 1) snprintf(sub, sn, "Specials");
        else snprintf(sub, sn, "Season %d", p->season);
        if (ns > 1) { size_t l = strlen(sub); snprintf(sub + l, sn - l, "  \xC2\xB7  L / R for other seasons"); }
        for (int i = 0; i < p->meta->nvideos && n < PANEL_MAX; i++) {
            const Video *v = &p->meta->videos[i];
            if (v->season != p->season) continue;
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->badge = -1;
            it->value = i;
            int watched = vn_episode_watched(p->ctx.meta_id, v->id, v->season, v->episode);
            if ((watched || it->value == video_index(p) || progress_is_current_episode(p->ctx.meta_id, v->id)) && v->title && *v->title) snprintf(it->label, sizeof it->label, "%d. %s", v->episode, v->title);
            else snprintf(it->label, sizeof it->label, "Episode %d", v->episode);
            char lab[32];
            vn_episode_label(v, lab, sizeof lab);
            const Progress *pr = progress_get(v->id);
            if (p->ctx.video_id && !strcmp(v->id, p->ctx.video_id)) snprintf(it->detail, sizeof it->detail, "%s  \xC2\xB7  Playing now", lab);
            else if (watched_has(p->ctx.meta_id, v->season, v->episode)) snprintf(it->detail, sizeof it->detail, "%s  \xC2\xB7  Watched", lab);
            else if (pr && pr->duration_ms && pr->position_ms > 30000)
                snprintf(it->detail, sizeof it->detail, "%s  \xC2\xB7  %d min left", lab, (int)((pr->duration_ms - AS_MIN(pr->position_ms, pr->duration_ms)) / 60000));
            else snprintf(it->detail, sizeof it->detail, "%s", lab);
            it->selected = p->ctx.video_id && !strcmp(v->id, p->ctx.video_id);
        }
        break;
    }
    case P_SUBS: {
        snprintf(title, tn, "Subtitles");
        if (p->subs_pending) snprintf(sub, sn, "Searching your subtitle add-ons\xE2\x80\xA6");
        else if (!p->nsubs) snprintf(sub, sn, "No subtitles found. Install a subtitles add-on such as OpenSubtitles.");
        else snprintf(sub, sn, "%d available", p->nsubs);
        PItem *off = &g_items[n++];
        memset(off, 0, sizeof *off);
        snprintf(off->label, sizeof off->label, "Off");
        off->badge = -1;
        off->value = -1;
        off->selected = p->sub_sel < 0;
        for (int i = 0; i < p->nsubs && n < PANEL_MAX; i++) {
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->badge = -1;
            it->value = i;
            int nth = 1, total = 0;   /* "English 2" when a language has several tracks */
            for (int k = 0; k < p->nsubs; k++)
                if (!strcmp(p->subs[k].lang, p->subs[i].lang)) { total++; if (k < i) nth++; }
            if (total > 1) snprintf(it->label, sizeof it->label, "%s %d", lang_label(p->subs[i].lang), nth);
            else snprintf(it->label, sizeof it->label, "%s", lang_label(p->subs[i].lang));
            snprintf(it->detail, sizeof it->detail, "%s%s", p->subs[i].addon ? p->subs[i].addon : "",
                     p->sub_sel == i && p->sub_loading ? "  \xC2\xB7  Loading\xE2\x80\xA6" : "");
            it->selected = p->sub_sel == i;
        }
        break;
    }
    case P_AUDIO: {
        snprintf(title, tn, "Audio");
        int na = pl_audio_count();
        if (na <= 1) snprintf(sub, sn, "This video has one audio track");
        else snprintf(sub, sn, "%d tracks", na);
        if (p->ctx.channel_ring) {
            snprintf(sub, sn, "Audio delay %+.0f ms · saved for this channel", (double)p->delay_ms);
            const char *labels[] = { "Speech comes first · delay sound 50 ms",
                                     "Lips move first · advance sound 50 ms", "Reset to 0 ms" };
            for (int i = 0; i < 3; ++i) {
                PItem *it = &g_items[n++];
                *it = (PItem){ .value = -1-i, .badge = -1 };
                snprintf(it->label, sizeof it->label, "%s", labels[i]);
            }
        }
        for (int i = 0; i < na && n < PANEL_MAX; i++) {
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->badge = -1;
            it->value = i;
            snprintf(it->label, sizeof it->label, "%s", pl_audio_label(i));
            it->selected = i == pl_audio_current();
        }
        break;
    }
    case P_QUALITY: {
        snprintf(title, tn, "Stream quality");
        snprintf(sub, sn, "Applies to this stream and keeps your place");
        int nq = pl_quality_count(), cur = pl_quality_current();
        for (int i = 0; i < nq && n < PANEL_MAX; i++) {
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->badge = -1;
            it->value = i;
            if (pl_quality_label(i, it->label, sizeof it->label) < 0)
                snprintf(it->label, sizeof it->label, "Quality %d", i);
            it->selected = i == cur;
        }
        break;
    }
    case P_SOURCE: {
        snprintf(title, tn, "Source");
        snprintf(sub, sn, "%d stream%s  \xC2\xB7  switching keeps your place", p->nstreams, p->nstreams == 1 ? "" : "s");
        for (int i = 0; i < p->nstreams && n < PANEL_MAX; i++) {
            const Stream *st = &p->streams[i];
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->value = i;
            it->badge = (int)st->compat;
            const char *nm = st->name ? st->name : "";
            const char *nl = strchr(nm, '\n');
            if (nl) snprintf(it->label, sizeof it->label, "%.*s  \xC2\xB7  %s", (int)(nl - nm), nm, nl + 1);
            else snprintf(it->label, sizeof it->label, "%s", nm[0] ? nm : "Stream");
            for (char *c = it->label; *c; c++) if (*c == '\n') *c = ' ';
            const char *t = st->title ? st->title : "";
            const char *tl = strchr(t, '\n');
            snprintf(it->detail, sizeof it->detail, "%s  \xC2\xB7  %.*s", st->addon_name ? st->addon_name : "", tl ? (int)(tl - t) : (int)strlen(t), t);
            vn_strip_symbols(it->label);
            vn_strip_symbols(it->detail);
            it->selected = i == p->cur;
        }
        break;
    }
    case P_TOOLS: {
        snprintf(title, tn, "Playback tools");
        const char *actions[] = { "Catch me up", "Stop after this", "Save bookmark", "Clear bookmarks", "Resume progress tracking", "Download next episode", "Download next on Wi-Fi", "Export playback report", "Subtitle timing", "Sleep timer", "Intro and credits markers", "Continue on TV", "Cinema mode", "Data saver · up to 360p on next open", "Favourite channel" };
        for (int i = 0; i < (int)AS_LEN(actions); i++) {
            PItem *it = &g_items[n++];
            *it = (PItem){ .value = i, .badge = -1 };
            snprintf(it->label, sizeof it->label, "%s", actions[i]);
            if (i == 0 || i == 2) it->disabled = p->transcoded || !pl_dur_ms() || (i == 2 && !p->ctx.video_id);
            if (i == 1) it->selected = p->upnext_dismissed;
            if (i == 3) it->disabled = p->nbookmarks == 0;
            if (i == 4) it->disabled = !p->bookmark_browsing;
            if (i == 5) it->disabled = p->ctx.nq <= 0;
            if (i == 8) it->disabled = p->sub_sel < 0;
            if (i == 10) it->disabled = !p->ctx.video_id || !pl_dur_ms() || p->transcoded;
            if (i == 11) it->disabled = !account_signed_in() || !net_is_connected() || !p->ctx.video_id || p->checkpoint < 5000;
            if (i == 12) it->selected = p->cinema;
            if (i == 13) it->selected = vn_setting_on("player.saver", 0);
            if (i == 14) {
                it->disabled = !p->ctx.channel_ring;
                it->selected = p->ctx.channel_ring && vn_channel_saved(p->ctx.name);
            }
            if (i == 6) it->selected = vn_setting_on("player.wifi_next_download", 0);
        }
        for (int i = 0; i < p->nbookmarks; i++) {
            uint64_t seconds = p->bookmarks[i] / 1000;
            PItem *it = &g_items[n++];
            *it = (PItem){ .value = 15 + i, .badge = -1, .disabled = p->transcoded || !pl_dur_ms() };
            snprintf(it->label, sizeof it->label, "%s · %llu:%02llu",
                     p->bookmark_names[i][0] ? p->bookmark_names[i] : "Bookmark",
                     (unsigned long long)(seconds / 60), (unsigned long long)(seconds % 60));
        }
        break;
    }
    case P_TIMING:
    case P_SLEEP:
    case P_SEGMENTS: {
        static const char *const timing[] = { "Earlier by 0.25 s", "Later by 0.25 s", "Reset offset" };
        static const char *const sleep[] = { "Off", "15 minutes", "30 minutes", "60 minutes", "End of episode" };
        static const char *const markers[] = { "Set intro start", "Set intro end", "Set credits start", "Set credits end", "Use last saved series timings" };
        const char *const *items = panel == P_TIMING ? timing : panel == P_SLEEP ? sleep : markers;
        int count = panel == P_TIMING ? AS_LEN(timing) : AS_LEN(sleep);
        snprintf(title, tn, "%s", panel == P_TIMING ? "Subtitle timing" : panel == P_SLEEP ? "Sleep timer" : "Intro and credits");
        if (panel == P_TIMING) snprintf(sub, sn, "Offset %+.2f s", p->sub_offset / 1000.0);
        if (panel == P_SLEEP && p->ctx.sleep_until)
            snprintf(sub, sn, "%llu min remaining", (unsigned long long)(((p->ctx.sleep_until > now_ms() ? p->ctx.sleep_until - now_ms() : 0) + 59999) / 60000));
        else if (panel == P_SLEEP && p->sleep_at_end) snprintf(sub, sn, "Stops at the end of this episode");
        for (int i = 0; i < count; i++) {
            PItem *it = &g_items[n++];
            *it = (PItem){ .value = i, .badge = -1 };
            snprintf(it->label, sizeof it->label, "%s", items[i]);
            if (panel == P_SEGMENTS && i == 4)
                it->disabled = !p->ctx.type || strcmp(p->ctx.type, "series");
        }
        break;
    }
    case P_ASPECT: {
        static const char *const D[PL_AR_COUNT] = { "Whole picture, black bars if needed", "Fill the screen, crops the edges",
                                                    "Fill the screen, distorts the shape", "Force a widescreen shape", "Force a classic TV shape" };
        snprintf(title, tn, "Picture size");
        for (int i = 0; i < PL_AR_COUNT; i++) {
            PItem *it = &g_items[n++];
            memset(it, 0, sizeof *it);
            it->badge = -1;
            it->value = i;
            snprintf(it->label, sizeof it->label, "%s", pl_aspect_name(i));
            snprintf(it->detail, sizeof it->detail, "%s", D[i]);
            it->selected = i == pl_aspect();
        }
        break;
    }
    }
    return n;
}

static void open_panel(Player *p, int panel) {
    char t[64], s[160];
    p->panel = panel;
    p->panel_last = panel;
    int n = build_items(p, panel, t, sizeof t, s, sizeof s);
    int sel = 0;
    for (int i = 0; i < n; i++) if (g_items[i].selected) { sel = i; break; }
    as_list_set(&p->plist, n, sel);
    p->plist.scroll_target = AS_MAX(0.f, sel - 2.f);
    p->idle = 0;
    as_input_consume();   /* the press that opened it must not pick a row */
}

static void choose(Player *p, const PItem *it) {
    switch (p->panel) {
    case P_EPISODES: {
        if (it->selected || !p->meta) { p->panel = P_NONE; return; }
        save_progress(p, 0);
        account_changed();
        PlayCtx c;
        playctx_for_episode(&c, p->meta, it->value, p->ctx.type, p->ctx.meta_id, p->ctx.name, p->ctx.poster);
        play_ctx(p, &c);
        playctx_clear(&c);
        return;
    }
    case P_SUBS: {
        const char *lang = it->value < 0 ? "off" : p->subs[it->value].lang;
        load_sub(p, it->value);
        free(p->sub_lang);
        p->sub_lang = series_language(p, "sub-language", lang);
        if (!p->ctx.type || strcmp(p->ctx.type, "series")) settings_set("player.sublang", lang);
        p->sub_auto = 0;
        break;
    }
    case P_AUDIO: {
        if (it->value < 0 && p->ctx.channel_ring) {
            int delay = it->value == -3 ? 0 : p->delay_ms + (it->value == -1 ? 50 : -50);
            p->delay_ms = AS_CLAMP(delay, -500, 500);
            pl_audio_delay(p->delay_ms);
            vn_channel_set_delay(cur_stream(p)->name, p->delay_ms);
            return;
        }
        const char *lang = pl_audio_language(it->value);
        free(p->audio_lang);
        p->audio_lang = series_language(p, "audio-language", *lang && strcmp(lang, "und") ? lang : "");
        p->audio_applied = 1;
        pl_audio_select(it->value);
        break;
    }
    case P_QUALITY:
        if (pl_quality_select(it->value) < 0) vn_toast_err("Couldn't change stream quality");
        else {
            char label[128], msg[160];
            if (pl_quality_label(it->value, label, sizeof label) == 0) {
                snprintf(msg, sizeof msg, "Switching to %s", label);
                vn_toast(msg);
            }
        }
        break;
    case P_SOURCE:
        switch_stream(p, it->value);
        break;
    case P_TOOLS:
        if (it->value == 0) catch_up(p);
        else if (it->value == 1) {
            p->upnext_dismissed = !p->upnext_dismissed;
            vn_toast(p->upnext_dismissed ? "Playback will stop after this title" : "Next title enabled");
        } else if (it->value == 2 && shown_pos(p) && !vn_text_active()) {
            p->bookmark_pending = shown_pos(p);
            p->bookmark_was_paused = pl_paused();
            pl_pause(1);
            vn_screen_retain(&p->base);
            vn_text_open("Bookmark name", "", 0, bookmark_named, p);
        } else if (it->value == 3) {
            p->nbookmarks = 0;
            bookmark_save(p);
        } else if (it->value == 4) {
            p->bookmark_browsing = 0;
            p->checkpoint = shown_pos(p);
        } else if (it->value == 5 && p->ctx.nq > 0) {
            const Stream *source = cur_stream(p);
            vn_download_episode(&p->ctx, source ? source->addon_name : NULL, 0);
        } else if (it->value == 6) {
            settings_set("player.wifi_next_download", vn_setting_on("player.wifi_next_download", 0) ? "0" : "1");
            p->download_next_requested = 0;
        } else if (it->value == 7) {
            save_playback_report(p);
            vn_export_playback_report();
        } else if (it->value >= 8 && it->value <= 10) {
            open_panel(p, P_TIMING + it->value - 8);
            return;
        } else if (it->value == 11) {
            progress_update(p->ctx.video_id, p->ctx.meta_id, p->ctx.type, p->ctx.name,
                            p->ctx.poster, p->ctx.ep_label, p->checkpoint, p->known_duration);
            progress_save();
            g_local_version++;
            account_changed();
            account_sync_now();
            vn_toast("Sync requested. Open Continue Watching on your TV.");
            vn_pop();
        } else if (it->value == 12) {
            p->cinema = !p->cinema;
            settings_set("player.cinema", p->cinema ? "1" : "0");
            if (p->cinema) p->stats_visible = 0;
        } else if (it->value == 13) {
            settings_set("player.saver", vn_setting_on("player.saver", 0) ? "0" : "1");
        } else if (it->value == 14 && p->ctx.channel_ring) {
            vn_channel_favourite(p->ctx.name);
        } else if (it->value >= 15 && it->value - 15 < p->nbookmarks) {
            if (seek_by(p, (int64_t)p->bookmarks[it->value - 15] - (int64_t)shown_pos(p)))
                p->bookmark_browsing = 1;
        }
        break;
    case P_TIMING:
        subtitle_offset(p, it->value == 2 ? 0 : CLAMP(p->sub_offset + (it->value ? 250 : -250), -30000, 30000), 1);
        return;
    case P_SLEEP: {
        const unsigned minutes[] = { 0, 15, 30, 60 };
        p->sleep_at_end = it->value == 4;
        p->ctx.sleep_until = it->value > 0 && it->value < 4 ? now_ms() + minutes[it->value] * 60000u : 0;
        vn_toast(it->value ? "Sleep timer set" : "Sleep timer off");
        break;
    }
    case P_SEGMENTS: {
        int marker = it->value / 2;
        int64_t pos = (int64_t)shown_pos(p);
        if (it->value == 4) load_manual_segments(p, 1);
        else if (it->value % 2) {
            if (pos <= p->manual_start[marker]) { vn_toast_err("Set the end after the start"); return; }
            p->manual_end[marker] = pos;
            p->custom_segments |= 1u << marker;
        } else {
            p->manual_start[marker] = pos;
            p->manual_end[marker] = 0;
            p->custom_segments &= ~(1u << marker);
        }
        save_manual_segments(p);
        vn_toast(it->value == 4 ? "Series timings loaded if available" : "Marker saved");
        return;
    }
    case P_ASPECT: {
        pl_set_aspect(it->value);
        char v[8];
        snprintf(v, sizeof v, "%d", it->value);
        settings_set("player.aspect", v);
        break;
    }
    }
    p->panel = P_NONE;
}

/* input for an open panel; returns true when it consumed the frame */
static void panel_input(Player *p, int n, float vis) {
    p->idle = 0;
    if (as_pressed(AS_BACK) || as_pressed(AS_TRIANGLE)) { p->panel = P_NONE; as_input_consume(); return; }
    if (p->panel == P_EPISODES && p->meta_state == 1) {
        int dir = as_nav(AS_L) || as_nav(AS_LEFT) ? -1 : as_nav(AS_R) || as_nav(AS_RIGHT) ? 1 : 0;
        int seasons[MAX_SEASONS], ns = seasons_list(p, seasons), pos = 0;
        for (int k = 0; k < ns; k++) if (seasons[k] == p->season) pos = k;
        if (dir && pos + dir >= 0 && pos + dir < ns) {
            p->season = seasons[pos + dir];
            char t[64], s[160];
            int m = build_items(p, P_EPISODES, t, sizeof t, s, sizeof s);
            as_list_set(&p->plist, m, 0);
            p->plist.scroll_target = 0;
            as_input_consume();
            return;
        }
    }
    if (n) {
        as_list_nav(&p->plist, false, vis);
        if (as_pressed(AS_CONFIRM)) { PItem it = g_items[p->plist.index]; choose(p, &it); }
    }
    as_input_consume();
}

static void draw_panel(Player *p, bool input) {
    float open = as_spring(as_id("vn.pl.panel"), p->panel != P_NONE ? 1.f : 0.f, AS_SPRING_GLIDE);
    if (open < 0.01f) return;
    char title[64], sub[160];
    int n = build_items(p, p->panel != P_NONE ? p->panel : p->panel_last, title, sizeof title, sub, sizeof sub);
    if (p->plist.count != n) as_list_set(&p->plist, n, AS_CLAMP(p->plist.index, 0, n ? n - 1 : 0));
    const float rh = AS_H_ROW_DETAIL;
    AsRect pr = as_rect(AS_SCREEN_W - AS_MARGIN - AS_U(52), AS_U(2), AS_U(52), AS_SCREEN_H - AS_U(9));
    pr.x += (1 - open) * AS_U(6);
    AsRect c = as_sheet(pr, open, true);
    AsRect lr = c;
    as_cut_top(&lr, as_txt_h(AS_T_TITLE) + as_txt_h(AS_T_META) + AS_U(2));
    float vis = lr.h / rh;
    if (input && p->panel != P_NONE) panel_input(p, n, vis);
    as_alpha_push(open);
    as_txt_fit(AS_T_TITLE, title, c.x, c.y, c.w, TH->text, AS_AL_LEFT);
    as_txt_fit(AS_T_META, sub, c.x, c.y + as_txt_h(AS_T_TITLE), c.w, TH->text2, AS_AL_LEFT);
    if (p->panel == P_EPISODES && p->meta_state == 0) as_spinner(as_cx(lr), lr.y + AS_U(6), AS_U(3), TH->text2);
    float maxs = AS_MAX(0.f, n - vis);
    p->plist.scroll_target = AS_CLAMP(p->plist.scroll_target, 0, maxs);
    float pos = as_touch_scroll(as_id("vn.pl.plist"), lr, false, &p->plist.scroll_target, rh, maxs);
    as_clip_push(as_rect(lr.x - AS_U(2), lr.y - AS_HALF, lr.w + AS_U(4), lr.h + AS_HALF));
    for (int i = 0; i < n; i++) {
        float y = roundf(lr.y + (i - pos) * rh);
        if (y > as_bottom(lr) || y + rh < lr.y) continue;
        const PItem *it = &g_items[i];
        AsRowSpec row;
        memset(&row, 0, sizeof row);
        row.label = it->label;
        row.detail = it->detail[0] ? it->detail : NULL;
        row.selected = it->selected;
        row.acc = it->badge >= 0 ? AS_ACC_VALUE : AS_ACC_CHECK;
        row.on = it->selected;
        if (it->badge >= 0) row.value = vn_spacer(vn_compat_badge_w((Compat)it->badge));
        AsRect r = as_rect(lr.x - AS_U(2), y, lr.w + AS_U(4), rh);
        bool foc = p->panel != P_NONE && i == p->plist.index;
        AsGesture g = as_row(as_idx(as_id("vn.pl.prow"), i), r, &row, foc);
        if (it->badge >= 0) vn_compat_badge(as_right(r) - AS_U(2), as_cy(r) - (foc ? 2 : 0), (Compat)it->badge);
        if (g == AS_G_TAP && p->panel != P_NONE) {
            if (foc) { PItem copy = *it; choose(p, &copy); }
            else as_list_focus(&p->plist, i, vis);
        }
    }
    as_clip_pop();
    if (n > vis) as_scrollbar(lr, pos, vis, (float)n);
    as_alpha_pop();
}

/* ------------------------------------------------------------------ chrome pieces */

static void press(Player *p, int b) {
    p->idle = 0;
    switch (b) {
    case B_BOOST: p->zone = p->zone == Z_BOOST ? Z_BUTTONS : Z_BOOST; break;
    case B_BACK10: seek_by(p, -p->skip_ms); break;
    case B_PLAY: toggle_pause(p); break;
    case B_FWD10: seek_by(p, p->skip_ms); break;
    case B_NEXT: if (p->ctx.nq > 0) { save_progress(p, 0); account_changed(); play_next(p); } break;
    }
}

static bool opt_available(Player *p, int o) {
    switch (o) {
    case O_EPISODES: return p->meta_state >= 0;
    case O_AUDIO: return p->ctx.channel_ring || pl_audio_count() > 1;
    case O_QUALITY: return pl_quality_count() > 1;
    case O_SOURCE: return p->nstreams > 1;
    default: return true;
    }
}

static void opt_press(Player *p, int o) {
    static const int P[O_COUNT] = { P_EPISODES, P_SUBS, P_AUDIO, P_QUALITY, P_SOURCE, P_ASPECT, P_TOOLS };
    open_panel(p, P[o]);
}

static void opt_step(Player *p, int dir) {
    int o = p->opt;
    for (int k = 0; k < O_COUNT; k++) {
        o += dir;
        if (o < 0 || o >= O_COUNT) return;
        if (opt_available(p, o)) { p->opt = o; return; }
    }
}

static void draw_options(Player *p, float y) {
    char sub_l[64], quality_l[64], quality_value[48], asp_l[32];
    if (p->sub_sel >= 0 && p->sub_sel < p->nsubs) snprintf(sub_l, sizeof sub_l, "Subtitles  \xC2\xB7  %s", lang_label(p->subs[p->sub_sel].lang));
    else snprintf(sub_l, sizeof sub_l, "Subtitles");
    int q = pl_quality_current();
    if (q >= 0 && pl_quality_label(q, quality_value, sizeof quality_value) == 0)
        snprintf(quality_l, sizeof quality_l, "Quality  \xC2\xB7  %s", quality_value);
    else snprintf(quality_l, sizeof quality_l, "Quality");
    snprintf(asp_l, sizeof asp_l, "Aspect  \xC2\xB7  %s", pl_aspect_name(pl_aspect()));
    AsButtonSpec spec[O_COUNT] = {
        { "Episodes", as_icon_grid, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { sub_l, as_icon_list, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { "Audio", as_icon_music, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { quality_l, as_icon_wifi, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { "Source", as_icon_wifi, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { asp_l, as_icon_display, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
        { "Tools", as_icon_clock, AS_NO_BTN, AS_BTN_SECONDARY, false, true },
    };
    float total = 0;
    int shown = 0;
    for (int o = 0; o < O_COUNT; o++) if (opt_available(p, o)) { total += as_button_w(&spec[o]); shown++; }
    total += AS_U(2) * (shown - 1);
    float x = roundf(AS_SCREEN_W * 0.5f - total * 0.5f);
    for (int o = 0; o < O_COUNT; o++) {
        if (!opt_available(p, o)) continue;
        float w = as_button_w(&spec[o]);
        if (as_button(as_idx(as_id("vn.pl.opt"), o), as_rect(x, y, w, AS_H_BUTTON_SM), &spec[o], p->zone == Z_OPTIONS && p->opt == o) == AS_G_TAP) {
            p->zone = Z_OPTIONS;
            p->opt = o;
            opt_press(p, o);
        }
        x += w + AS_U(2);
    }
}

static void draw_subtitle(Player *p, bool chrome_up) {
    if (p->sub_sel < 0 || !p->ncues) return;
    int64_t subtitle_ms = (int64_t)shown_pos(p) - p->sub_offset;
    const SubCue *c = subtitle_ms >= 0 ? subs_at(p->cues, p->ncues, (uint64_t)subtitle_ms) : NULL;
    if (!c) return;
    char buf[600];
    snprintf(buf, sizeof buf, "%s", c->text);
    for (char *q = buf; *q; q++) if (*q == '\n') *q = ' ';
    const float mw = AS_U(92);
    float lw = ceilf(as_txt_w(p->sub_type, buf));
    float w = AS_MIN(lw, mw);
    float h = as_txt_wrap(p->sub_type, buf, 0, 0, mw, as_hexa(0, 0), AS_AL_CENTER, 3);
    float bottom = chrome_up ? AS_U(33) : AS_SCREEN_H - AS_U(3);
    AsRect box = as_rect(roundf(AS_SCREEN_W * 0.5f - w * 0.5f - AS_U(2)), roundf(bottom - h - AS_U(1)), w + AS_U(4), h + AS_U(2));
    as_fill(box, AS_R_SM, as_hexa(0x000000, 0.6f));
    as_txt_wrap(p->sub_type, buf, AS_SCREEN_W * 0.5f - mw * 0.5f, box.y + AS_U(1), mw, as_hex(0xFFFFFF), AS_AL_CENTER, 3);
}

static void draw_hud(Player *p) {
    float k = as_spring(as_id("vn.pl.hud"), p->hud_t > 0 ? 1.f : 0.f, AS_SPRING_SOFT);
    if (k < 0.01f || !p->hud) return;
    bool vol = p->hud == 1;
    int v = vol ? pl_volume() : pl_brightness();
    as_alpha_push(k);
    /* a tall pill: brightness on the left edge, volume on the right, like phone players */
    float w = AS_U(8), h = AS_U(22);
    float x = vol ? AS_SCREEN_W - AS_MARGIN - w : AS_MARGIN;
    AsRect r = as_rect(x, AS_U(12), w, h);   /* above the seek bar, clear of the controls */
    as_fill(r, w * 0.5f, as_hexa(0x000000, 0.65f));
    AsRect track = as_rect(r.x + w * 0.5f - 3, r.y + AS_U(3), 6, h - AS_U(9));
    as_fill(track, 3, as_hexa(0xFFFFFF, 0.25f));
    float fh = roundf(track.h * v / 100.f);
    as_fill(as_rect(track.x, as_bottom(track) - fh, track.w, fh), 3, TH->accent);
    if (vol) as_icon_volume(as_cx(r), as_bottom(r) - AS_U(3), AS_U(3), as_hex(0xFFFFFF));
    else as_icon_sun(as_cx(r), as_bottom(r) - AS_U(3), AS_U(3), as_hex(0xFFFFFF));
    char t[8];
    snprintf(t, sizeof t, "%d", v);
    as_txt(AS_T_TINY, t, as_cx(r), r.y - AS_U(3), as_hex(0xFFFFFF), AS_AL_CENTER);
    as_alpha_pop();
}

static void center_status(const char *title, const char *line, bool spin) {
    AsRect r = as_center(as_screen(), AS_U(64), AS_U(20));
    float y = r.y;
    if (spin) { as_spinner(as_cx(r), y + AS_U(3), AS_U(4), TH->text); y += AS_U(8); }
    as_txt(AS_T_TITLE, title, as_cx(r), y, TH->text, AS_AL_CENTER);
    y += as_txt_h(AS_T_TITLE) + AS_HALF;
    if (line) as_txt_wrap(AS_T_CALLOUT, line, r.x, y, r.w, TH->text2, AS_AL_CENTER, 3);
}

static void buffering_popup(float elapsed) {
    float open = as_spring(as_id("vn.pl.buffering"), elapsed >= 0.3f ? 1.f : 0.f, AS_SPRING_SOFT);
    if (open < 0.01f) return;
    AsRect r = as_center(as_screen(), AS_U(46), AS_U(15));
    as_alpha_push(open);
    as_fill(r, AS_R_MD, as_alpha(TH->surface1, 0.74f));
    as_spinner(as_cx(r), r.y + AS_U(4), AS_U(2), TH->accent_text);
    as_txt(AS_T_HEADING, "Buffering", as_cx(r), r.y + AS_U(7), TH->text, AS_AL_CENTER);
    as_txt(AS_T_META, "Waiting for stream data", as_cx(r), r.y + AS_U(10), TH->text2, AS_AL_CENTER);
    as_alpha_pop();
}

/* ------------------------------------------------------------------ frame */

static void player_frame(VnScreen *s) {
    Player *p = (Player *)s;
    AsMode saved = as_theme_mode();
    as_theme_set(AS_MODE_INK, as_theme_accent());
    pl_update();
    PlState st = pl_state();
    if (st == PL_PLAYING || st == PL_ENDED) {
        uint64_t position = pl_pos_ms();
        if (pl_dur_ms() && !p->transcoded) p->known_duration = pl_dur_ms();
        if (position && (pl_has_frame() || st == PL_ENDED)) {
            uint64_t elapsed = position + p->transcode_offset;
            /* The opener can briefly report the first frame before a resume seek lands. */
            if (!p->resuming || elapsed >= p->checkpoint || p->checkpoint - elapsed <= 3000) {
                p->checkpoint = elapsed;
                p->resuming = 0;
            }
        }
    }
    if (st == PL_PLAYING && pl_has_frame() && !p->first_frame) {
        p->first_frame = 1;
        p->first_frame_ms = now_ms() - p->opening_at;
        save_playback_report(p);
    }
    int connection_timed_out = st == PL_CONNECTING && now_ms() - p->opening_at >= CONNECT_TIMEOUT_MS;
    if (connection_timed_out) {
        if (*pl_format()) snprintf(p->report_format, sizeof p->report_format, "%s", pl_format());
        pl_startup_timeout();
        st = PL_FAILED;
    }
    if (st == PL_FAILED && !p->failure_saved) save_playback_report(p);
    int decoder_timed_out = st == PL_FAILED && strstr(pl_error(), "No video frame after") != NULL;
    const Stream *source = cur_stream(p);
    const char *quality_setting = settings_get("player.maxq");
    int fixed_hd = quality_setting && atoi(quality_setting) >= 720;
    int adaptive_source = source && (ms_url_is_manifest(source->url) || !strcmp(p->report_format, "HLS") ||
                                    !strcmp(p->report_format, "DASH"));
    if (p->ctx.live_tv && source) {
        if (st == PL_ENDED && p->first_frame && p->live_retries < 2 && !p->known_duration) {
            p->live_retries++;
            open_stream(p, source, 0);
            st = pl_state();
            vn_toast("Live feed ended · reconnecting");
        }
        if (st == PL_PLAYING && p->first_frame && !pl_paused() && !pl_waiting() && !pl_refilling()) {
            if (!p->healthy_since) p->healthy_since = now_ms();
            uint64_t healthy = now_ms() - p->healthy_since;
            if (healthy >= 60000) p->live_retries = 0;
            if (p->ctx.channel_ring && !p->live_marked && healthy >= 5000) {
                vn_channel_result(source->name, 1, p->live_slow);
                settings_set(p->ctx.channel_ring == 2 ? "livetv.last_sport" : "livetv.last_channel", source->name);
                p->live_marked = 1;
            }
        } else p->healthy_since = 0;
        if (st == PL_FAILED && p->live_retries < 2 && !strstr(pl_error(), "DRM") &&
            !strstr(pl_error(), "unsupported") && !strstr(pl_error(), "403")) {
            p->live_retries++;
            p->live_marked = 0;
            if (adaptive_source && (!source->fixed_height || source->fixed_height < -480)) {
                p->quality_limit = 480;
                p->live_slow = 1;
            }
            open_stream(p, source, 0);
            st = pl_state();
            vn_toast("Reconnecting to live channel");
        } else if (st == PL_FAILED && p->ctx.channel_ring && p->live_marked != -1) {
            vn_channel_result(source->name, 0, 0);
            p->live_marked = -1;
        }
    }
    if (st == PL_FAILED && !p->ctx.live_tv && !p->first_frame && !p->startup_fallback && !p->quality_limit &&
        !p->transcoded && fixed_hd && adaptive_source) {
        p->startup_fallback = 1;
        p->quality_limit = 480;
        open_stream(p, source, p->checkpoint);
        st = pl_state();
        vn_toast("Retrying this stream at lower quality");
    }
    int lower_hd = source && source->quality >= 720 ? lower_source(p) : -1;
    int fmovies_source = source && source->addon_name && !strcmp(source->addon_name, "Fmovies");
    if (st == PL_FAILED && !p->ctx.live_tv && !p->first_frame && !p->startup_fallback &&
        (p->ctx.video_id || p->ctx.fast_resume || connection_timed_out || decoder_timed_out || lower_hd >= 0 || fmovies_source)) {
        p->startup_fallback = 1;
        p->ctx.fast_resume = 0;
        for (int i = 0; i < p->nstreams; i++)
            if ((lower_hd >= 0 && i == lower_hd) ||
                (lower_hd < 0 && i != p->cur &&
                 (p->streams[i].compat == COMPAT_LIKELY ||
                  (fmovies_source && p->streams[i].compat == COMPAT_UNKNOWN &&
                   p->streams[i].addon_name && !strcmp(p->streams[i].addon_name, "Fmovies"))))) {
                switch_stream(p, i);
                vn_toast("Trying another source");
                st = pl_state();
                break;
            }
    }
    if (p->ctx.video_id && st == PL_PLAYING && pl_has_frame() && !p->bookmark_browsing) {
        if (!p->recovery_started || now_ms() - p->recovery_saved >= SAVE_EVERY_MS)
            record_recovery(p, cur_stream(p), 1);
    }
    if (st == PL_PLAYING && pl_has_frame() && p->audio_lang && *p->audio_lang && !p->audio_applied) {
        for (int i = 0; i < pl_audio_count(); i++)
            if (language_matches(pl_audio_language(i), p->audio_lang)) {
                p->audio_applied = 1;
                if (i != pl_audio_current()) pl_audio_select(i);
                break;
            }
    }
    if (st == PL_FAILED && !p->failure_saved) {
        if (p->checkpoint >= 5000) save_progress(p, 0);
        p->failure_saved = 1;
        if (p->ctx.video_id) vn_recovery_clear();
    }
    if (st == PL_FAILED && p->transcode_mode == 1 && !p->transcode_attempted && !p->transcoded) {
        p->transcode_attempted = 1;
        if (open_transcoded(p, cur_stream(p))) st = pl_state();
    }
    uint64_t dur = pl_dur_ms(), pos = pl_pos_ms();
    bool adaptive_retry = st == PL_FAILED && !p->transcoded && !p->quality_limit &&
                          ms_url_is_manifest(cur_stream(p)->url);
    int lower = st == PL_FAILED && !adaptive_retry ? lower_source(p) : -1;
    int segment = st == PL_PLAYING && !pl_paused() ? active_segment(p, pos, dur) : -1;
    if (p->replay_until && pos + 1000 < p->replay_until) p->replay_started = 1;
    if (p->replay_until && p->replay_started && p->seek_target < 0 && pos >= p->replay_until) {
        p->replay_until = 0;
        if (p->replay_sub_generation == p->sub_gen) load_sub(p, -1);
    }
    const PlayCtx *queued = p->ctx.tonight ? tonight_at(0) : NULL;
    const char *next_label = queued ? queued->name : p->ctx.nq ? p->ctx.q_labels[0] : NULL;
    const char *next_title = queued ? queued->ep_label : p->ctx.nq &&
        vn_episode_watched(p->ctx.meta_id, p->ctx.q_ids[0], -1, -1) ? p->ctx.q_titles[0] : NULL;
    bool can_next = (p->ctx.nq > 0 || queued) && !p->upnext_dismissed && !p->bookmark_browsing;
    if (!p->source_saved && st == PL_PLAYING && pl_has_frame() && pos >= 5000 && !p->resuming) {
        remember_source(p);
        p->source_saved = 1;
    }
    float dt = as_dt();
    if (st == PL_PLAYING && pl_waiting() && !pl_paused() && p->seek_target < 0)
        p->buffering_elapsed += dt;
    else p->buffering_elapsed = 0;

    /* Count deliberate live refill holds immediately, even with decoded
     * pictures still in the display ring. Keep the popup debounce separate. */
    int buffering = p->first_frame && st == PL_PLAYING && !pl_paused() &&
                    (pl_refilling() || p->buffering_elapsed >= 0.3f);
    if (buffering != p->was_buffering) {
        if (buffering) { p->buffering_events++; p->buffering_started = now_ms(); }
        else p->buffering_ms += now_ms() - p->buffering_started;
        p->was_buffering = buffering;
        save_playback_report(p);
    }
    if (p->first_frame && !p->download_next_requested && p->ctx.nq && net_is_wifi() &&
        p->known_duration && p->checkpoint >= p->known_duration / 2 && vn_setting_on("player.wifi_next_download", 0)) {
        const Stream *source = cur_stream(p);
        p->download_next_requested = 1;
        vn_download_episode(&p->ctx, source ? source->addon_name : NULL, 1);
    }

    if (p->ctx.live_tv && st == PL_PLAYING && !pl_paused() && p->live_retries < 2 &&
        (p->buffering_elapsed >= 18.f || (buffering && now_ms() - p->buffering_started >= 18000))) {
        p->live_retries++;
        if (adaptive_source && (!source->fixed_height || source->fixed_height < -480)) {
            p->quality_limit = 480;
            p->live_slow = 1;
        }
        p->live_marked = p->was_buffering = 0;
        open_stream(p, source, 0);
        st = pl_state();
        vn_toast("Live channel stalled · reconnecting");
    }
    if (!p->ctx.live_tv && p->buffering_elapsed >= 20.f && p->known_duration && !p->recovery_used) {
        p->recovery_used = 1;
        save_progress(p, 0);
        if (!p->quality_limit && fixed_hd && adaptive_source && !p->transcoded)
            p->quality_limit = 480;
        open_stream(p, cur_stream(p), p->checkpoint);
        p->buffering_elapsed = 0;
        st = pl_state();
        vn_toast("Reconnecting from your last position");
    }

    if (p->scrub_direction && (st != PL_PLAYING || p->panel != P_NONE)) {
        p->scrub_direction = 0;
        p->seek_target = -1;
    }
    if (p->seek_target >= 0 && !p->scrub_direction) {
        p->seek_commit -= dt;
        if (p->seek_commit <= 0) { pl_seek_ms((uint64_t)p->seek_target); p->seek_target = -1; }
    }
    if (p->ctx.video_id && st == PL_PLAYING && !pl_paused() && p->checkpoint >= 5000 &&
        (!progress_get(p->ctx.video_id) || now_ms() - p->last_save >= SAVE_EVERY_MS)) save_progress(p, 0);

    if (p->ctx.sleep_until && now_ms() >= p->ctx.sleep_until && st != PL_ENDED) {
        leave(p);
        vn_toast("Sleep timer ended");
        as_theme_set(saved, as_theme_accent());
        return;
    }
    if (st == PL_ENDED && !p->ended_handled) {
        p->ended_handled = 1;
        if (p->ctx.video_id) vn_recovery_clear();
        save_progress(p, 1);
        account_changed();
        if (can_next && p->autoplay && !p->sleep_at_end && (!p->ctx.sleep_until || now_ms() < p->ctx.sleep_until)) p->countdown = COUNTDOWN_S;
        else if (can_next) { vn_pop(); as_theme_set(saved, as_theme_accent()); return; }
        else { vn_pop(); as_theme_set(saved, as_theme_accent()); return; }
    }
    bool upnext = can_next && !p->upnext_dismissed && st == PL_PLAYING && dur > 120000 && pos + UPNEXT_LEAD_MS > dur;
    if (!opt_available(p, p->opt)) { p->opt = O_SUBS; }
    if (p->wait_manifests && g_manifests_pending == 0) {   /* add-ons are ready now: ask them */
        p->wait_manifests = 0;
        fetch_subs(p);
        fetch_meta(p);
    }

    /* ---------------- input */
    bool panel_open = p->panel != P_NONE;
    bool any = as_nav(AS_UP) || as_nav(AS_DOWN) || as_nav(AS_LEFT) || as_nav(AS_RIGHT) || as_pressed(AS_CONFIRM) || as_pressed(AS_TRIANGLE);
    if (p->countdown > 0) {
        if (p->ctx.sleep_until && now_ms() >= p->ctx.sleep_until) {
            vn_pop();
            as_theme_set(saved, as_theme_accent());
            return;
        }
        p->countdown -= dt;
        if (as_pressed(AS_CONFIRM) || p->countdown <= 0) { p->countdown = 0; play_next(p); as_theme_set(saved, as_theme_accent()); return; }
        if (as_pressed(AS_BACK)) { p->countdown = 0; vn_pop(); }
        as_input_consume();
    } else if (panel_open) {
        /* the panel handles its own input when drawn */
        if (as_pressed(AS_SQUARE)) toggle_pause(p);
    } else if (st == PL_FAILED) {
        if (as_pressed(AS_START)) vn_export_playback_report();
        if (as_pressed(AS_SELECT) && p->ctx.video_id && !p->ctx.direct_provider) {
            p->ctx.recovery_ms = p->checkpoint;
            VnScreen *fresh = scr_streams_create(&p->ctx, NULL, cur_stream(p)->addon_name, 0);
            if (fresh) vn_replace(2, fresh);
            as_theme_set(saved, as_theme_accent());
            return;
        }
        if (as_pressed(AS_TRIANGLE) && p->nstreams > 1) open_panel(p, P_SOURCE);
        else if (as_pressed(AS_BACK)) leave(p);
        else if (as_pressed(AS_SQUARE) && lower >= 0) {
            switch_stream(p, lower);
            st = pl_state();
        } else if (as_pressed(AS_CONFIRM) || (as_pressed(AS_SQUARE) && adaptive_retry)) {
            if (as_pressed(AS_SQUARE)) p->quality_limit = 360;
            p->live_retries = p->live_marked = 0;
            p->recovery_used = 0;
            p->startup_fallback = 0;
            p->seek_target = -1;
            open_stream(p, cur_stream(p), p->checkpoint);
            st = pl_state();
        }
    } else if (st == PL_CONNECTING || st == PL_IDLE || (st == PL_PLAYING && !p->first_frame)) {
        if (as_pressed(AS_BACK)) vn_pop();
    } else {
        bool was = p->chrome;
        p->idle = any ? 0 : p->idle + dt;
        if (as_pressed(AS_SQUARE)) toggle_pause(p);
        if (as_pressed(AS_TRIANGLE) && segment >= 0) {
            seek_by(p, segment_end(p, segment) - (int64_t)pos);
            as_theme_set(saved, as_theme_accent());
            return;
        }
        if (as_pressed(AS_SELECT)) {
            if (upnext) p->upnext_dismissed = 1;
            else p->stats_visible = !p->stats_visible;
        }
        if (p->ctx.channel_ring && p->nstreams > 1 && as_held(AS_L) != as_held(AS_R) &&
            (as_pressed(AS_L) || as_pressed(AS_R))) {
            switch_stream(p, (p->cur + p->nstreams + (as_pressed(AS_R) ? 1 : -1)) % p->nstreams);
            as_theme_set(saved, as_theme_accent());
            return;
        }
        int scrub = p->ctx.channel_ring ? 0 : as_held(AS_L) == as_held(AS_R) ? 0 : as_held(AS_L) ? -1 : 1;
        if (as_pressed(AS_L) && as_held(AS_R)) {
            p->scrub_direction = 0;
            p->seek_target = -1;
            catch_up(p);
        } else if (scrub) {
            if (scrub != p->scrub_direction) {
                p->scrub_held = 0;
                p->scrub_repeat = 0.4f;
                if (seek_by(p, scrub * p->skip_ms)) p->scrub_direction = scrub;
            } else {
                p->scrub_held += dt;
                p->scrub_repeat -= dt;
                if (p->scrub_repeat <= 0) {
                    seek_by(p, scrub * (p->scrub_held > 1.4f ? 60000 : 15000));
                    p->scrub_repeat = 0.18f;
                }
            }
            if (p->scrub_direction) p->idle = 0;
        } else if (p->scrub_direction) {
            p->scrub_direction = 0;
            p->seek_commit = 0;
        }
        if (upnext && as_pressed(AS_TRIANGLE)) { save_progress(p, 0); account_changed(); play_next(p); as_theme_set(saved, as_theme_accent()); return; }
        if (!was && any) {
            as_input_consume();     /* the waking press only wakes */
            p->zone = Z_BUTTONS;
            p->btn = B_PLAY;
        } else if (as_pressed(AS_BACK)) {
            if (p->zone == Z_BOOST) p->zone = Z_BUTTONS;
            else if (p->chrome && !pl_paused()) p->idle = 99;
            else leave(p);
        } else if (as_pressed(AS_TRIANGLE)) {
            p->zone = p->zone == Z_BOOST ? Z_BUTTONS : Z_BOOST;
        } else if (p->zone == Z_BOOST) {
            if (as_nav(AS_LEFT) || as_nav(AS_DOWN)) set_boost(p, p->boost - BOOST_STEP);
            if (as_nav(AS_RIGHT) || as_nav(AS_UP)) set_boost(p, p->boost + BOOST_STEP);
            if (as_pressed(AS_CONFIRM)) p->zone = Z_BUTTONS;
        } else if (p->zone == Z_SEEK) {
            if (as_nav(AS_LEFT)) seek_by(p, -p->skip_ms);
            if (as_nav(AS_RIGHT)) seek_by(p, p->skip_ms);
            if (as_nav(AS_DOWN)) p->zone = Z_BUTTONS;
            if (as_pressed(AS_CONFIRM)) toggle_pause(p);
        } else if (p->zone == Z_OPTIONS) {
            if (as_nav(AS_LEFT)) opt_step(p, -1);
            if (as_nav(AS_RIGHT)) opt_step(p, 1);
            if (as_nav(AS_UP)) p->zone = Z_BUTTONS;
            if (as_pressed(AS_CONFIRM)) opt_press(p, p->opt);
        } else {
            if (as_nav(AS_LEFT)) { p->btn--; if (p->btn < 0) p->btn = 0; }
            if (as_nav(AS_RIGHT)) { p->btn++; if (p->btn == B_NEXT && !can_next) p->btn--; if (p->btn >= B_COUNT) p->btn = B_COUNT - 1; }
            if (as_nav(AS_UP)) p->zone = Z_SEEK;
            if (as_nav(AS_DOWN)) p->zone = Z_OPTIONS;
            if (as_pressed(AS_CONFIRM)) press(p, p->btn);
        }
        p->chrome = pl_paused() || p->idle < (p->cinema ? 1.2f : CHROME_IDLE) || p->zone == Z_BOOST;
        if (!p->chrome) p->zone = Z_BUTTONS;
    }
    if (p->panel != P_NONE) { p->chrome = true; p->idle = 0; }

    /* ---------------- right stick: volume and brightness */
    {
        const AsInput *in = as_in();
        float ax = fabsf(in->rx) > 0.55f ? in->rx : 0.f, ay = fabsf(in->ry) > 0.55f ? in->ry : 0.f;
        if (ax || ay) {
            p->stick_t -= dt;
            if (p->stick_t <= 0) {
                p->stick_t = 0.09f;
                if (fabsf(ay) >= fabsf(ax)) { pl_set_volume(pl_volume() + (ay < 0 ? 4 : -4)); p->hud = 1; }
                else { pl_set_brightness(pl_brightness() + (ax > 0 ? 5 : -5)); p->hud = 2; p->touched_bright = 1; }
                p->hud_t = 1.2f;
            }
        } else p->stick_t = 0;
        if (p->hud_t > 0) p->hud_t -= dt;
    }

    /* ---------------- picture */
    as_clear(as_hex(0x000000));
    if (pl_has_frame()) pl_draw(as_screen());
    if (pl_dim() > 0.01f) as_fill(as_screen(), 0, as_hexa(0x000000, pl_dim()));
    AsRect scr = as_screen();
    if (as_touch_block(as_id("vn.pl.frame"), scr) == AS_G_TAP && st == PL_PLAYING) {
        float tx = as_in()->front.x, now = as_time();
        int side = tx < AS_SCREEN_W / 3.f ? -1 : tx > AS_SCREEN_W * 2.f / 3.f ? 1 : 0;
        if (p->panel != P_NONE) p->panel = P_NONE;
        else if (side && side == p->last_tap_side && now - p->last_tap_t < 0.35f) {
            int did_seek = seek_by(p, side * p->skip_ms);
            p->last_tap_t = 0;
            if (did_seek) {
                char t[48];
                snprintf(t, sizeof t, side < 0 ? "Back %d seconds" : "Forward %d seconds", p->skip_ms / 1000);
                as_toast_show(AS_TOAST_INFO, t);
            }
        } else {
            p->last_tap_t = now;
            p->last_tap_side = side;
            if (p->chrome && !pl_paused()) p->idle = 99; else p->idle = 0;
            p->chrome = pl_paused() || p->idle < (p->cinema ? 1.2f : CHROME_IDLE);
        }
    }

    if (st == PL_CONNECTING || st == PL_IDLE || (st == PL_PLAYING && !p->first_frame)) {
        char line[200];
        snprintf(line, sizeof(line), "%s%s%s", p->ctx.name ? p->ctx.name : "", p->ctx.ep_label ? "  \xC2\xB7  " : "", p->ctx.ep_label ? p->ctx.ep_label : "");
        center_status(p->startup_fallback ? "Trying another source" : "Connecting", line, true);
        as_txt(AS_T_META, "Back to cancel", AS_SCREEN_W / 2.f, AS_SCREEN_H / 2.f + AS_U(13), TH->text2, AS_AL_CENTER);
    } else if (st == PL_FAILED) {
        AsRect r = as_center(as_screen(), AS_U(72), AS_U(36));
        bool other = p->nstreams > 1;
        as_empty(r, as_icon_warning, "Can't play this stream", pl_error() && *pl_error() ? pl_error() : "The stream couldn't be opened. Try another one.",
                 AS_CONFIRM, "Retry");
        const char *actions = adaptive_retry || lower >= 0
            ? (other ? "□ Lower quality    △ Choose another stream" : "□ Lower quality")
            : (other ? "△ Choose another stream" : "Back to streams");
        as_txt(AS_T_META, actions,
               as_cx(r), as_bottom(r) + AS_U(2), TH->text2, AS_AL_CENTER);
        if (p->ctx.video_id && !p->ctx.direct_provider)
            as_txt(AS_T_META, "SELECT  Refresh link    START  Export report", as_cx(r), as_bottom(r) + AS_U(6), TH->text2, AS_AL_CENTER);
        else as_txt(AS_T_META, "START  Export report", as_cx(r), as_bottom(r) + AS_U(6), TH->text2, AS_AL_CENTER);
    } else if (st == PL_PLAYING && !p->scrub_direction) buffering_popup(p->buffering_elapsed);
    if (p->scrub_direction && p->seek_target >= 0) {
        uint64_t seconds = (uint64_t)p->seek_target / 1000;
        char target[32];
        snprintf(target, sizeof target, "%llu:%02llu", (unsigned long long)(seconds / 60),
                 (unsigned long long)(seconds % 60));
        AsRect pill = as_center(as_screen(), AS_U(18), AS_U(6));
        as_fill(pill, AS_R_MD, as_hexa(0x000000, 0.74f));
        as_txt_mid(AS_T_HEADING, target, pill, TH->text, AS_AL_CENTER);
    }

    /* ---------------- chrome */
    float show = as_spring(as_id("vn.pl.show"), (p->chrome && st == PL_PLAYING) || st == PL_CONNECTING ? 1.f : 0.f, AS_SPRING_SOFT);
    if (st == PL_PLAYING) draw_subtitle(p, show > 0.5f);
    if (show > 0.01f) {
        as_alpha_push(show);
        as_fill_v(as_rect(0, 0, AS_SCREEN_W, AS_U(16)), 0, as_hexa(0x000000, 0.75f), as_hexa(0x000000, 0));
        AsRect bar = as_frame_top();
        char meta[200] = "";
        if (p->ctx.ep_label) snprintf(meta, sizeof(meta), "%s", p->ctx.ep_label);
        if (*pl_format()) {
            size_t used = strlen(meta);
            snprintf(meta + used, sizeof meta - used, "%s%s", used ? " · " : "", pl_format());
        }
        vn_back_title(bar, p->ctx.name ? p->ctx.name : "", meta);

        if (st == PL_PLAYING && p->first_frame) {
            float sh = AS_U(38);
            as_fill_v(as_rect(0, AS_SCREEN_H - sh, AS_SCREEN_W, sh), 0, as_hexa(0x000000, 0), as_hexa(0x000000, 0.9f));
            float len_s = dur ? dur / 1000.f : 0.f;
            AsRect sr = as_rect(AS_MARGIN, AS_U(34), AS_SCREEN_W - AS_MARGIN * 2, AS_U(3) + as_txt_h(AS_T_META));
            float cur_s = shown_pos(p) / 1000.f;
            float np = as_seek(as_id("vn.pl.seek"), sr, cur_s, len_s > 0 ? len_s : 1.f, p->zone == Z_SEEK && p->panel == P_NONE);
            if (fabsf(np - cur_s) > 0.5f && len_s > 0) {
                p->seek_target = (int64_t)(np * 1000.f);
                p->seek_commit = 0.25f;
                p->zone = Z_SEEK;
                p->idle = 0;
            }

            const float cy = AS_U(45), cx = AS_SCREEN_W * 0.5f;
            struct { float x, d; AsIcon ic; } B[B_COUNT] = {
                { AS_MARGIN + AS_U(3), AS_U(6), as_icon_volume },
                { cx - AS_U(11), AS_U(6), as_icon_chevron_left },
                { cx, AS_U(8), pl_paused() ? as_icon_play : as_icon_pause },
                { cx + AS_U(11), AS_U(6), as_icon_chevron_right },
                { AS_SCREEN_W - AS_MARGIN - AS_U(3), AS_U(6), as_icon_next },
            };
            for (int i = 0; i < B_COUNT; i++) {
                if (i == B_NEXT && !can_next) continue;
                bool f = p->panel == P_NONE && ((p->zone == Z_BUTTONS && p->btn == i) || (i == B_BOOST && p->zone == Z_BOOST));
                if (as_icon_button(as_idx(as_id("vn.pl.btn"), i), B[i].x, cy, B[i].d, B[i].ic, i == B_PLAY, f) == AS_G_TAP) {
                    p->zone = Z_BUTTONS;
                    p->btn = i;
                    press(p, i);
                }
            }
            char sk[8];
            snprintf(sk, sizeof sk, "%d", p->skip_ms / 1000);
            as_txt(AS_T_TINY, sk, B[B_BACK10].x, cy + AS_U(3) + AS_HALF, TH->text3, AS_AL_CENTER);
            as_txt(AS_T_TINY, sk, B[B_FWD10].x, cy + AS_U(3) + AS_HALF, TH->text3, AS_AL_CENTER);
            if (p->boost > 100) {
                char bl[16];
                snprintf(bl, sizeof(bl), "%d%%", p->boost);
                as_badge(B[B_BOOST].x + AS_U(4), cy, bl, true, AS_AL_LEFT);
            }
            if (can_next) as_txt(AS_T_TINY, p->ctx.q_labels[0] ? p->ctx.q_labels[0] : "Next", B[B_NEXT].x, cy + AS_U(3) + AS_HALF, TH->text3, AS_AL_CENTER);

            draw_options(p, AS_U(52));

            /* audio boost panel */
            float bo = as_spring(as_id("vn.pl.boost"), p->zone == Z_BOOST ? 1.f : 0.f, AS_SPRING_GLIDE);
            if (bo > 0.01f) {
                as_alpha_push(bo);
                AsRect pr = as_rect(AS_MARGIN, AS_U(16), AS_U(44), AS_U(15));
                AsRect c = as_sheet(pr, bo, true);
                char v[48];
                snprintf(v, sizeof(v), "%d%%", p->boost);
                as_txt(AS_T_HEADING, "Audio boost", c.x, c.y, TH->text, AS_AL_LEFT);
                as_txt(AS_T_HEADING, v, as_right(c), c.y, p->boost > 100 ? TH->accent_text : TH->text2, AS_AL_RIGHT);
                float val = (p->boost - BOOST_MIN) / (float)(BOOST_MAX - BOOST_MIN);
                float nv = as_slider(as_id("vn.pl.boost.s"), as_rect(c.x, c.y + AS_U(4), c.w, AS_U(3)), val, p->zone == Z_BOOST);
                if (fabsf(nv - val) > 0.001f) {
                    int pct = BOOST_MIN + (int)lroundf(nv * (BOOST_MAX - BOOST_MIN) / BOOST_STEP) * BOOST_STEP;
                    set_boost(p, pct);
                    p->zone = Z_BOOST;
                    p->idle = 0;
                }
                as_alpha_pop();
            }

            AsHint h[5];
            int nh = 0;
            if (p->panel != P_NONE) {
                h[nh++] = (AsHint){ AS_UP, AS_DOWN, "Move" };
                if (p->panel == P_EPISODES) h[nh++] = (AsHint){ AS_L, AS_R, "Season" };
                h[nh++] = (AsHint){ AS_CONFIRM, 0, "Select" };
                h[nh++] = (AsHint){ AS_BACK, 0, "Close" };
            } else if (p->zone == Z_BOOST) { h[nh++] = (AsHint){ AS_LEFT, AS_RIGHT, "Adjust" }; h[nh++] = (AsHint){ AS_BACK, 0, "Done" }; }
            else {
                h[nh++] = (AsHint){ AS_L, AS_R, p->ctx.channel_ring ? "Channel" : "Seek" };
                if (!upnext) h[nh++] = (AsHint){ AS_SELECT, 0, "Stats" };
                h[nh++] = (AsHint){ AS_SQUARE, 0, pl_paused() ? "Play" : "Pause" };
                h[nh++] = (AsHint){ AS_TRIANGLE, 0, segment == 0 ? "Skip intro" : segment == 1 ? "Skip outro" : upnext ? "Play next" : "Audio boost" };
                h[nh++] = (AsHint){ AS_BACK, 0, pl_paused() ? "Exit" : "Hide" };
            }
            if (p->panel == P_NONE) as_hints(as_frame_hints(), h, nh);
            else as_hints(as_rect(AS_MARGIN, as_frame_hints().y, AS_SCREEN_W - AS_MARGIN * 2 - AS_U(54), AS_H_HINTS), h, nh);
        }
        as_alpha_pop();
    }

    if (p->stats_visible && st == PL_PLAYING && p->panel == P_NONE) {
        char lines[3][96];
        if (pl_stats(lines)) {
            float step = as_txt_h(AS_T_META) + AS_HALF;
            AsRect box = as_rect(AS_MARGIN, AS_U(12), AS_U(54), step * (lines[2][0] ? 3 : 2) + AS_U(3));
            as_fill(box, AS_R_MD, as_hexa(0x080E18, 0.84f));
            for (int i = 0; i < 3 && lines[i][0]; ++i)
                as_txt_fit(AS_T_META, lines[i], box.x + AS_U(2), box.y + AS_U(1) + step * i,
                           box.w - AS_U(4), as_hex(i ? 0xFFFFFF : 0x86EAD7), AS_AL_LEFT);
        }
    }
    draw_hud(p);

    /* side panel (also reachable from the error screen: Source) */
    draw_panel(p, true);

    if (segment >= 0 && p->panel == P_NONE) {
        AsRect button = as_rect(AS_SCREEN_W - AS_MARGIN - AS_U(32), AS_U(24), AS_U(32), AS_H_BUTTON);
        AsButtonSpec spec = { .label = segment == 0 ? "Skip intro" : "Skip outro" };
        if (as_button(as_id("vn.pl.skip.segment"), button, &spec, true) == AS_G_TAP)
            seek_by(p, segment_end(p, segment) - (int64_t)pos);
    }

    /* "Up next" card in the last 30 s */
    float un = as_spring(as_id("vn.pl.upnext"), upnext && p->countdown <= 0 && p->panel == P_NONE ? 1.f : 0.f, AS_SPRING_SOFT);
    if (un > 0.01f && can_next) {
        as_alpha_push(un);
        AsRect r = as_rect(AS_SCREEN_W - AS_MARGIN - AS_U(36), AS_U(11) + (1 - un) * AS_U(2), AS_U(36), AS_U(11));
        as_surface(r, AS_R_LG, AS_RAISED, 0.5f);
        as_txt(AS_T_META, "Up next", r.x + AS_U(2), r.y + AS_U(2), TH->accent_text, AS_AL_LEFT);
        char t[200];
        snprintf(t, sizeof(t), "%s%s%s", next_label ? next_label : "", next_title ? "  \xC2\xB7  " : "", next_title ? next_title : "");
        as_txt_fit(AS_T_LABEL, t, r.x + AS_U(2), r.y + AS_U(5), r.w - AS_U(4), TH->text, AS_AL_LEFT);
        if (as_touch_item(as_id("vn.pl.upnext.t"), r, 0) == AS_G_TAP) { save_progress(p, 0); account_changed(); play_next(p); as_alpha_pop(); as_theme_set(saved, as_theme_accent()); return; }
        as_alpha_pop();
    }

    /* end-of-episode countdown */
    if (p->countdown > 0 && can_next) {
        as_scrim(0.7f);
        AsRect c = as_sheet(as_center(as_screen(), AS_U(60), AS_U(26)), 1.f, true);
        as_txt(AS_T_META, "Up next", c.x, c.y, TH->accent_text, AS_AL_LEFT);
        as_txt_fit(AS_T_TITLE, next_label ? next_label : "Next episode", c.x, c.y + AS_U(3), c.w, TH->text, AS_AL_LEFT);
        if (next_title) as_txt_fit(AS_T_CALLOUT, next_title, c.x, c.y + AS_U(3) + as_txt_h(AS_T_TITLE), c.w, TH->text2, AS_AL_LEFT);
        float k = 1.f - p->countdown / COUNTDOWN_S;
        as_progress(as_id("vn.pl.count"), as_rect(c.x, as_bottom(c) - AS_H_BUTTON - AS_U(3), c.w, AS_HALF), k);
        char pl_lab[48];
        snprintf(pl_lab, sizeof(pl_lab), "Play now (%d)", (int)ceilf(p->countdown));
        AsButtonSpec go = { pl_lab, NULL, AS_CONFIRM, AS_BTN_PRIMARY, false, false };
        AsButtonSpec no = { "Cancel", NULL, AS_BACK, AS_BTN_QUIET, false, false };
        AsRect b1 = as_rect(c.x, as_bottom(c) - AS_H_BUTTON, as_button_w(&go), AS_H_BUTTON);
        AsRect b2 = as_rect(as_right(b1) + AS_U(2), b1.y, as_button_w(&no), AS_H_BUTTON);
        if (as_button(as_id("vn.pl.go"), b1, &go, true) == AS_G_TAP) { p->countdown = 0; play_next(p); as_theme_set(saved, as_theme_accent()); return; }
        if (as_button(as_id("vn.pl.no"), b2, &no, false) == AS_G_TAP) { p->countdown = 0; vn_pop(); }
    }
    as_theme_set(saved, as_theme_accent());
}

static void player_close(VnScreen *s) {
    Player *p = (Player *)s;
    save_playback_report(p);
    pl_restore_brightness();   /* back to the system setting */
    if (pl_state() == PL_PLAYING && !p->ended_handled && !p->resuming) save_progress(p, 0);
    pl_close();
    pl_audio_delay(0);
    img_playback(0);
    if (p->ctx.video_id) {
        vn_recovery_clear();
        if (p->checkpoint >= 5000 && account_signed_in() && net_is_connected()) account_sync_now();
    }
}

static void player_destroy(VnScreen *s) {
    Player *p = (Player *)s;
    free(p->audio_lang);
    free(p->sub_lang);
    playctx_clear(&p->ctx);
    for (int i = 0; i < p->nstreams; i++) stream_free_fields(&p->streams[i]);
    free(p->streams);
    subs_free_list(p->subs, p->nsubs);
    subs_free_cues(p->cues, p->ncues);
    meta_free(p->meta);
}

VnScreen *scr_player_create(const StreamList *list, int index, const PlayCtx *ctx) {
    if (!list || index < 0 || index >= list->count) return NULL;
    Player *p = calloc(1, sizeof(Player));
    if (!p) return NULL;
    p->base.frame = player_frame;
    p->base.close = player_close;
    p->base.destroy = player_destroy;
    playctx_copy(&p->ctx, ctx);
    p->streams = calloc((size_t)list->count, sizeof(Stream));
    if (!p->streams) {
        playctx_clear(&p->ctx);
        free(p);
        return NULL;
    }
    for (int i = 0; i < list->count; i++) {
        stream_copy(&p->streams[i], &list->items[i]);
        if ((list->items[i].url && !p->streams[i].url) ||
            (ctx->channel_ring && !p->streams[i].name)) {
            p->nstreams = i + 1;
            player_destroy(&p->base);
            free(p);
            return NULL;
        }
    }
    p->nstreams = list->count;
    p->cur = index;
    p->seek_target = -1;
    p->btn = B_PLAY;
    p->opt = O_SUBS;
    p->sub_sel = -1;
    p->sub_auto = 1;
    p->audio_lang = series_language(p, "audio-language", NULL);
    p->sub_lang = series_language(p, "sub-language", NULL);
    p->last_save = now_ms();
    const char *b = settings_get("player.boost");
    p->boost = b ? AS_CLAMP(atoi(b), BOOST_MIN, BOOST_MAX) : 100;
    pl_set_boost(p->boost);
    const char *a = settings_get("player.aspect");
    pl_set_aspect(a ? atoi(a) : PL_AR_FIT);
    const char *sk = settings_get("player.skip");
    p->skip_ms = AS_CLAMP(sk ? atoi(sk) : 10, 5, 60) * 1000;
    const char *tm = settings_get("player.transcode_mode");
    p->transcode_mode = tm && strncmp(list->items[index].url, "file://", 7) ? CLAMP(atoi(tm), 0, 2) : 0;
    p->autoplay = vn_setting_on("player.autoplay", 1);
    const char *sz = settings_get("player.subsize");
    int zi = sz ? AS_CLAMP(atoi(sz), 0, 2) : 1;
    p->sub_type = zi == 0 ? AS_T_BODY : zi == 2 ? AS_T_TITLE : AS_T_HEADING;
    uint64_t resume = 0;
    const Progress *pr = ctx->video_id ? progress_get(ctx->video_id) : NULL;
    if (progress_is_resumable(pr)) {
        resume = pr->position_ms;
        p->known_duration = pr->duration_ms;
    }
    if (ctx->recovery_ms) resume = ctx->recovery_ms;
    p->cinema = vn_setting_on("player.cinema", 0);
    img_playback(1);
    img_clear();   /* give the decoder the memory the artwork was using */
    const Stream *st = &list->items[index];
    open_stream(p, st, resume);
    bookmark_load(p);
    load_manual_segments(p, 0);
    if (str_starts_with(st->url, "file://ux0:data/video/")) {
        char *subtitle = str_printf("%s.srt", st->url);
        FILE *local = subtitle ? fopen(subtitle + 7, "rb") : NULL;
        if (local) {
            fclose(local);
            p->subs = calloc(1, sizeof *p->subs);
            if (p->subs) {
                p->subs[0] = (SubTrack){ .id = xstrdup("offline"), .url = subtitle,
                                         .lang = xstrdup("und"), .addon = xstrdup("Offline subtitles") };
                subtitle = NULL;
                p->nsubs = 1;
                if (strcmp(pref_lang(p), "off")) load_sub(p, 0);
            }
        }
        free(subtitle);
        return &p->base;
    }
    fetch_segments(p);
    p->wait_manifests = g_manifests_pending > 0;
    if (p->wait_manifests) p->meta_state = p->ctx.type && !strcmp(p->ctx.type, "series") ? 0 : -1;   /* asked once ready */
    else { fetch_subs(p); fetch_meta(p); }
    return &p->base;
}
