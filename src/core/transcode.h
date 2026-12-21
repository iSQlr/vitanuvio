#ifndef NUVIO_TRANSCODE_H
#define NUVIO_TRANSCODE_H

#include "addon.h"

#include <stddef.h>

int vn_transcode_server_valid(const char *server);
char *vn_transcode_url(const char *server, const Stream *stream, char *err, size_t errlen);

#endif
