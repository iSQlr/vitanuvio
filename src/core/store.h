#ifndef NUVIO_STORE_H
#define NUVIO_STORE_H

#include <stdint.h>
#include "common.h"

#define DEFAULT_ADDON_URL "https://v3-cinemeta.strem.io/manifest.json"

/* Which Nuvio profile's files are read and written (1..6); reload everything after a change. */
void store_set_profile(int profile);
int store_profile(void);
void store_set_backend(const char *backend);
const char *store_dir(void);

/* Add-on list: one manifest URL per line in DATA_DIR/addons.txt */
int store_load_addon_urls(char ***urls_out);           /* returns count */
int store_save_addon_urls(char **urls, int count);

/* Watch progress ("continue watching") */
typedef struct {
    char *video_id;   /* id passed to /stream (movie id or series episode id) */
    char *meta_id;
    char *type;
    char *name;
    char *poster;
    char *episode_label; /* "S1E2" or NULL */
    uint64_t position_ms;
    uint64_t duration_ms;
    uint64_t updated;    /* sequence number, higher = newer */
    int next_up;         /* placeholder for the next episode (not started yet) */
    uint64_t last_watched; /* epoch ms (account sync) */
    int dirty;           /* changed locally since last push */
    int removed;         /* deliberate removal awaiting or acknowledged by Nuvio */
} Progress;

void progress_load(void);
void progress_save(void);
const Progress *progress_get(const char *video_id);
/* Latest entry for a meta id (for continue watching / details screen). */
const Progress *progress_latest_for_meta(const char *meta_id);
void progress_update(const char *video_id, const char *meta_id, const char *type,
                     const char *name, const char *poster, const char *episode_label,
                     uint64_t position_ms, uint64_t duration_ms);
void progress_remove(const char *video_id);
int progress_reset(const char *video_id);
void progress_remote_delete(const char *video_id, const char *meta_id, int season, int episode);
/* Marks the episode after a finished one as "up next" in Continue Watching. */
void progress_set_next_up(const char *video_id, const char *meta_id, const char *type,
                          const char *name, const char *poster, const char *episode_label);
/* Account sync helpers */
int progress_dirty_list(const Progress **out, int max);
void progress_mark_clean(const char *video_id, uint64_t last_watched);
/* Merge a server entry (applied only if newer than the local one). Returns 1 if changed. */
int progress_merge_remote(const char *video_id, const char *meta_id, const char *type,
                          int season, int episode, uint64_t position, uint64_t duration,
                          uint64_t last_watched);
void progress_set_info(const char *meta_id, const char *name, const char *poster); /* fill names */
/* Parse "tt123:1:5" -> season 1, episode 5. Returns 1 on success. */
int video_id_episode(const char *video_id, int *season, int *episode);
/* Continue-watching list: one entry per meta, newest first, unfinished only. */
int progress_continue_list(const Progress **out, int max);
int progress_is_resumable(const Progress *p);
int progress_is_current_episode(const char *meta_id, const char *video_id);
void progress_free_all(void);

/* Library / watchlist (DATA_DIR/library.json) */

/* Everything the Nuvio library keeps for an item beyond its title and poster, so an item
 * written back by VitaNuvio keeps all of it (the upsert replaces the whole row). */
typedef struct {
    char *background, *description, *release_info, *addon_base_url, *poster_shape;
    char *genres_json;     /* JSON array text, e.g. ["Drama","Thriller"] */
    double imdb_rating;    /* < 0: none */
    uint64_t added_at;     /* epoch ms (0 unknown) */
    int runtime_minutes;   /* cached locally from add-on metadata */
} LibMeta;
void libmeta_init(LibMeta *m);
void libmeta_copy(LibMeta *dst, const LibMeta *src);
void libmeta_free(LibMeta *m);
char *genres_csv_to_json(const char *csv);   /* "Drama, Thriller" -> ["Drama","Thriller"] */
/* append ,"background":...,"genres":[...] for the fields that are set (Nuvio API names) */
void library_meta_json(StrBuf *b, const LibMeta *m);

typedef struct {
    char *id, *type, *name, *poster;
    uint64_t added;   /* sequence, higher = newer */
    LibMeta meta;
} LibraryItem;

void library_load(void);
void library_save(void);
int library_has(const char *id);
int library_toggle(const char *id, const char *type, const char *name, const char *poster); /* new state */
int library_toggle_item(const LibraryItem *proto);   /* same, keeping proto's metadata; returns new state */
const LibraryItem *library_get(const char *id);
int library_list(const LibraryItem **out, int max);  /* newest first */
void library_free_all(void);
/* Pending changes made while signed in, pushed on next sync */
typedef struct {
    char *id, *type, *name, *poster;
    int add;
    uint64_t at;   /* epoch ms */
    LibMeta meta;
} LibraryOp;
int library_pending(const LibraryOp **out);
void library_pending_drop(int n);          /* remove the first n (pushed) ops */
/* Replace local library with a server snapshot (newest first), then re-apply pending ops. */
void library_replace_items(const LibraryItem *items, int n);
/* Apply one server delta event (no pending op is recorded). Call library_save() after a batch. */
void library_apply(const LibraryItem *it, int remove);

/* Watched history (from server + local completions) */
typedef struct { int season, episode; } WatchedItem;
typedef struct {
    char *meta_id, *type, *title;
    int season, episode, watched;
    uint64_t changed_at;
} WatchedChange;

void watched_queue(const char *meta_id, const char *type, const char *title,
                   const WatchedItem *items, int count, int watched);
int watched_pending(WatchedChange *out, int max);
const WatchedChange *watched_pending_at(int index);
void watched_flush_changes(void);
void watched_merge_change(const char *id, int season, int episode, int watched);
void watched_ack(const WatchedChange *changes, int count);
void watched_changes_free(WatchedChange *changes, int count);

void watched_load(void);
void watched_replace(char **keys, int n);   /* keys: "id" or "id_s1e2" */
void watched_add(const char *meta_id, int season, int episode);
void watched_set_many(const char *meta_id, const WatchedItem *items, int count, int watched);
const char *watched_recent_title(const char *key);
void watched_note_title(const char *key, const char *title);
void watched_flush_titles(void);
int watched_recent(const char **keys, int max);
int watched_recent_episode(const char *meta_id, WatchedItem *episode);
int watched_has(const char *meta_id, int season, int episode);

/* Small key/value settings (DATA_DIR/settings.json) */
void settings_load(void);
const char *settings_get(const char *key);          /* NULL if unset */
void settings_set(const char *key, const char *value); /* saves immediately */
void settings_free_all(void);

#endif
