#ifndef NUVIO_ADDON_H
#define NUVIO_ADDON_H

/* Stremio add-on protocol client (manifest, catalog, meta, stream). */

typedef struct {
    char *name;
    char **types;
    int ntypes;
    char **prefixes;
    int nprefixes;
    int has_types, has_prefixes; /* resource object declared its own lists */
} AddonResource;

typedef struct {
    char *type;
    char *id;
    char *name;
    int supports_search;
    int search_required;
    int requires_other_extra; /* some required extra other than search */
    char **genres;            /* "genre" extra options (Discover filter) */
    int ngenres;
    int supports_genre, genre_required;
    int supports_skip;        /* paging with skip=N */
    int other_required;       /* a required extra other than search / genre (not browsable) */
} AddonCatalog;

typedef struct {
    char *manifest_url;
    char *base_url;
    int loaded;     /* manifest fetched + parsed */
    int failed;     /* fetch failed */
    int enabled;    /* installed but may be excluded from all resource lookups */
    char *id, *name, *version, *description, *logo;
    char **types;
    int ntypes;
    char **prefixes;
    int nprefixes;
    AddonResource *res;
    int nres;
    AddonCatalog *cats;
    int ncats;
} Addon;

typedef struct {
    char *id, *type, *name, *poster, *release;
    char *background, *logo, *description, *genres;
    float rating;
} MetaPreview;

typedef struct {
    MetaPreview *items;
    int count;
} MetaList;

typedef struct {
    char *id;
    char *title;
    char *overview;
    char *released;
    char *thumbnail;
    int season, episode;
} Video;

typedef struct {
    char *id, *type, *name, *poster, *background, *description, *logo;
    char *release, *runtime, *genres, *rating, *cast, *trailer_id;
    Video *videos;
    int nvideos;
} Meta;

typedef enum { COMPAT_LIKELY = 0, COMPAT_UNKNOWN = 1, COMPAT_UNLIKELY = 2 } Compat;

typedef struct {
    char *addon_name;
    char *name;   /* short label, e.g. "Torrentio\n1080p" */
    char *binge_group;
    char *title;  /* long description */
    char *url;
    char **hdr_names, **hdr_values;
    int nhdr;
    Compat compat;
    int quality; /* vertical resolution guess, 0 unknown */
    int fixed_height; /* HLS height, negative for a strict cap, 0 for player settings */
    int downloadable; /* provider explicitly permits direct-file downloads */
    char *filename; /* behaviorHints.filename, when provided */
} Stream;

typedef struct {
    Stream *items;
    int count;
    int hidden_unsupported; /* torrents / youtube / external links */
} StreamList;

/* --- manifest --- */
char *addon_normalize_url(const char *input);      /* stremio:// -> https://, adds manifest.json */
char *addon_base_from_manifest(const char *manifest_url);
Addon *addon_new(const char *manifest_url);
int addon_parse_manifest(Addon *a, const char *json, unsigned long len); /* 0 ok */
int addon_fetch_manifest(Addon *a);                 /* blocking network, 0 ok */
void addon_free(Addon *a);
int addon_supports(const Addon *a, const char *resource, const char *type, const char *id);

/* --- URLs --- */
char *addon_resource_url(const Addon *a, const char *resource, const char *type,
                         const char *id, const char *extra /* may be NULL */);

/* --- parsing --- */
int metalist_parse(MetaList *out, const char *json, unsigned long len);
void metalist_free(MetaList *l);
Meta *meta_parse(const char *json, unsigned long len);
void meta_free(Meta *m);
int streams_parse(StreamList *out, const char *addon_name, const char *json, unsigned long len);
void streams_append(StreamList *dst, StreamList *src); /* moves items, frees src arrays */
void streams_sort(StreamList *l);
void streamlist_free(StreamList *l);
void stream_free_fields(Stream *s);
int stream_label_quality(const char *text);
Compat stream_compat(const char *text, int not_web_ready, int *quality_out);

/* --- blocking fetches (call from worker threads) --- */
int addon_fetch_catalog(const Addon *a, const AddonCatalog *c, const char *extra, MetaList *out);
Meta *addon_fetch_meta(const Addon *a, const char *type, const char *id);
int addon_fetch_streams(const Addon *a, const char *type, const char *id, StreamList *out);

#endif
