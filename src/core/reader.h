#ifndef NUVIO_READER_H
#define NUVIO_READER_H

#include <stdint.h>

/* HTTP-backed random-access reader with read-ahead cache, used as the
 * AvPlayer "file". A background thread keeps one sequential HTTP stream open
 * and fills 256 KiB chunks ahead of the playback position. */
typedef struct Reader Reader;

/* Blocking: connects and determines size. Returns NULL on failure and writes a
 * human-readable reason into err. */
Reader *reader_open(const char *url, char **hdr_names, char **hdr_values, int nhdr,
                    char *err, int errlen);
Reader *reader_open_file(const char *path, char *err, int errlen);
int reader_read(Reader *r, uint8_t *buf, uint64_t pos, uint32_t len);
uint64_t reader_size(Reader *r);
int reader_is_waiting(Reader *r);  /* playback is blocked on network */
/* Fraction (0..1) of the file buffered contiguously from the current read point. */
float reader_buffered_frac(Reader *r);
void reader_signal_quit(Reader *r); /* wake/stop everything; reads fail afterwards */
void reader_release(Reader *r);    /* drop caller's reference */

#endif
