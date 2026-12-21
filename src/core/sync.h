#ifndef NUVIO_SYNC_H
#define NUVIO_SYNC_H

/* Nuvio account API client (https://nuvio.tv/docs/server-api).
 * All functions are blocking: call them from worker threads only. */

#include <stdint.h>
#include "store.h"

#define NUVIO_API_BASE "https://api.nuvio.tv"
/* Public publishable key, as published in the Nuvio server API docs. */
#define NUVIO_API_KEY  "sb_publishable_1Clq8rlTVACkdcZuqr6_AD__xUUC_EN"

typedef struct {
    char *backend_url, *publishable_key;
    char *access_token;
    char *refresh_token;
    char *email;
    char *user_id;
    uint64_t expires_at;   /* epoch seconds; 0 = unknown */
    int profile;           /* profile index 1..6 */
    int refreshed;         /* set by API calls when tokens changed */
} Session;

void session_copy(Session *dst, const Session *src);
void session_clear(Session *s);
int session_valid(const Session *s);

/* Error text for the UI is written to err. Return 0 on success. */
int api_discover_server(const char *address, Session *out, char *err, int errlen);
int api_sign_in(const char *email, const char *password, int create_account, Session *out,
                char *err, int errlen);
int api_refresh(Session *s, char *err, int errlen);
void api_sign_out(Session *s);

typedef struct {
    int index;
    char *name;
    char *color;              /* avatar_color_hex */
    char *avatar_url;         /* picture, resolved through the avatar catalog; NULL = initial on colour */
    char *avatar_bg;          /* the catalog's background colour for the picture, or NULL */
    char *avatar_id;
    char *background_id;
    char *background_url;
    int uses_primary_addons;  /* this profile shares profile 1's add-ons */
    int uses_primary_plugins;
    int pin_enabled;
} ApiProfile;
int api_pull_profiles(Session *s, ApiProfile **out, int *count);
int api_push_profiles(Session *s, const ApiProfile *profiles, int count);
int api_delete_profile(Session *s, int profile_id);
void api_profiles_free(ApiProfile *p, int n);

typedef struct {
    char *id;
    char *name;
    char *url;
    char *background_id;
    char *background_url;
    char *background_color;
} ApiAvatar;
int api_pull_avatar_catalog(Session *s, ApiAvatar **out, int *count);
void api_avatars_free(ApiAvatar *avatars, int count);
int api_verify_profile_pin(Session *s, int profile_id, const char *pin);
int api_set_profile_pin(Session *s, int profile_id, const char *pin, const char *current_pin);
int api_clear_profile_pin(Session *s, int profile_id);

typedef struct {
    char *url;
    char *name;
    int enabled;
    int sort_order;
} ApiAddon;
int api_pull_addons(Session *s, ApiAddon **out, int *count);      /* ordered by sort_order */
int api_push_addons(Session *s, const ApiAddon *addons, int count); /* full replace */
void api_addons_free(ApiAddon *a, int n);

typedef struct {
    char *content_id, *content_type, *video_id;
    int season, episode;   /* -1 when absent */
    uint64_t position, duration, last_watched;
    int removed;
    uint64_t event_id;
} ApiProgress;
int api_pull_progress(Session *s, ApiProgress **out, int *count);
int api_push_progress(Session *s, const ApiProgress *entries, int count);
void api_progress_free(ApiProgress *p, int n);

typedef struct {
    char *content_id, *content_type, *name, *poster;
    uint64_t added_at;
    LibMeta meta;            /* every other field Nuvio keeps (sent back unchanged) */
} ApiLibraryItem;
/* One change since a cursor: an upsert carries the item, a delete only its identity. */
typedef struct {
    ApiLibraryItem item;
    long event_id;
    int remove;
} ApiLibraryEvent;
void api_set_client_id(const char *id);   /* stable per installation (p_origin_client_id) */
int api_pull_library(Session *s, ApiLibraryItem **out, int *count);   /* snapshot, newest first */
int api_library_cursor(Session *s, long *cursor);                       /* highest event id */
/* events after since, oldest first; *max_event gets the highest id seen (>= since) */
int api_pull_library_delta(Session *s, long since, ApiLibraryEvent **out, int *count, long *max_event);
void api_library_events_free(ApiLibraryEvent *e, int n);
int api_upsert_library(Session *s, const ApiLibraryItem *items, int count);
int api_delete_library(Session *s, const ApiLibraryItem *keys, int count);
void api_library_free(ApiLibraryItem *l, int n);

typedef struct {
    char *content_id, *content_type;
    int season, episode;   /* -1 when absent */
    int removed;
    uint64_t event_id;
    char *title;
} ApiWatched;
int api_push_watched(Session *s, const WatchedChange *changes, int count, int watched);
int api_watch_cursor(Session *s, int history, uint64_t *cursor);
int api_pull_progress_delta(Session *s, uint64_t since, ApiProgress **out, int *count);
int api_pull_watched_delta(Session *s, uint64_t since, ApiWatched **out, int *count);
int api_pull_watched(Session *s, ApiWatched **out, int *count);
void api_watched_free(ApiWatched *w, int n);

/* Exposed for tests */
/* Collections: the profile's whole collections array as JSON text ("[]" when none). */
char *api_pull_tv_home(Session *s);
int api_pull_collections(Session *s, char **json_out);
int api_push_collections(Session *s, const char *json_array);   /* full replace */

/* QR sign-in, as in the Nuvio TV app: the device starts a login session, shows its link as a
 * QR code, polls until the phone approves it, then exchanges it for a normal session. */
typedef struct {
    char *device_code, *user_code;
    char *url;              /* verification_uri_complete: what the QR code holds */
    char *link;             /* verification_uri: where to type user_code by hand */
    char *expires_at;       /* ISO-8601 */
    int interval;           /* seconds between polls */
} QrSession;
int api_qr_start(const char *nonce, const char *device_name, QrSession *out, char *err, int errlen);
int api_qr_poll(const char *code, const char *nonce, char *status, int status_len, int *interval);
int api_qr_exchange(const char *code, const char *nonce, Session *out, char *err, int errlen);
void qr_session_clear(QrSession *q);
uint64_t iso8601_to_epoch(const char *s);   /* 0 when unparsable */

char *api_error_message(const char *body, int status);

#endif
