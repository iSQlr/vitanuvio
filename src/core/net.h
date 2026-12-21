#ifndef NUVIO_NET_H
#define NUVIO_NET_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *name;
    const char *value;
} HttpHeader;

int net_init(void);
void net_fini(void);
int net_is_connected(void);
int net_is_wifi(void);

/* Simple GET. Returns HTTP status (>0) or negative error. *out is NUL-terminated,
 * caller frees. Response larger than max_len fails. */
int http_get(const char *url, const HttpHeader *hdrs, int nhdrs,
             char **out, size_t *out_len, size_t max_len);

/* Generic request (GET/POST/...). body may be NULL. Same return contract as
 * http_get; non-2xx bodies are returned too so callers can read error JSON. */
int http_request(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                 const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len);

int http_request_verified(const char *method, const char *url, const HttpHeader *hdrs, int nhdrs,
                          const char *body, size_t body_len, char **out, size_t *out_len, size_t max_len);

/* Streaming GET from a byte offset (for the video player). */
typedef struct HttpStream HttpStream;

/* status_out: HTTP status. total_out: full resource size if known else 0.
 * start_out: byte offset the body actually starts at (0 if server ignored Range). */
HttpStream *hs_open(const char *url, const HttpHeader *hdrs, int nhdrs, uint64_t offset,
                    int *status_out, uint64_t *total_out, uint64_t *start_out);
int hs_read(HttpStream *s, void *buf, size_t len); /* bytes, 0 = EOF, <0 = error */
void hs_abort(HttpStream *s);                      /* thread-safe: unblocks hs_read */
void hs_close(HttpStream *s);

#endif
