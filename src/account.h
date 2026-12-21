#ifndef NUVIO_ACCOUNT_H
#define NUVIO_ACCOUNT_H

#include <stdint.h>

/* Nuvio account state, background sync, and asynchronous profile management.
 * Public functions are called on the main thread. */

typedef enum { SYNC_IDLE, SYNC_RUNNING, SYNC_OK, SYNC_ERROR } SyncState;

void account_init(void);
void account_tick(void);                 /* call once per frame */
int account_signed_in(void);
const char *account_email(void);
int account_profile(void);
const char *account_profile_name(void);
int account_profile_count(void);
const char *account_profile_name_at(int i, int *index_out);
const char *account_profile_color_at(int i);   /* "#RRGGBB" from Nuvio, or NULL */
const char *account_profile_avatar_at(int i);  /* avatar picture URL from Nuvio, or NULL */
const char *account_profile_avatar_bg_at(int i);
const char *account_profile_avatar_id_at(int i);
int account_profile_pin_enabled_at(int i);
int account_profile_pos(void);                 /* position of the active profile in the list */
/* Startup: the store must read the active profile's files before anything loads them. */
void account_select_store(void);
void account_set_profile(int index);     /* switches profile and resyncs */
int account_avatar_count(void);
const char *account_avatar_id_at(int i);
const char *account_avatar_name_at(int i);
void account_profile_add(const char *name);
void account_profile_rename(int index, const char *name);
void account_profile_set_avatar(int index, int avatar_index); /* -1 selects initials */
void account_profile_delete(int index); /* non-primary profiles only */
void account_profile_set_pin(int index, const char *pin, const char *current_pin);
void account_profile_clear_pin(int index, const char *current_pin);
void account_profile_verify_pin(int index, const char *pin);
int account_profile_operation_state(void); /* 0 idle, 1 running, 2 succeeded, -1 failed */
const char *account_profile_operation_message(void);

typedef void (*AccountCallback)(int ok, const char *message, void *ud);
void account_sign_in(const char *email, const char *password, int create, AccountCallback cb, void *ud);
void account_sign_out(void);

/* QR sign-in (Nuvio's device link): show account_qr_url() as a QR code; the phone approves. */
typedef enum { QR_IDLE, QR_STARTING, QR_WAITING, QR_EXCHANGING, QR_DONE, QR_FAILED, QR_EXPIRED } QrState;
void account_qr_start(void);
void account_qr_stop(void);
QrState account_qr_state(void);
const char *account_qr_url(void);     /* what the QR code holds */
const char *account_qr_code(void);    /* code to type at account_qr_link() */
const char *account_qr_link(void);
const char *account_qr_message(void);
int account_qr_seconds_left(void);    /* -1 unknown */

void account_sync_now(void);
void account_changed(void);              /* local data changed: push soon */
void account_addons_changed(void);       /* add-on list changed locally */
SyncState account_sync_state(void);
const char *account_sync_message(void);
uint64_t account_last_sync(void);        /* epoch milliseconds of the last success */
const char *account_last_sync_error(void);

/* Bumped whenever progress/library/watched data changes (screens refresh). */
extern int g_local_version;

#endif
