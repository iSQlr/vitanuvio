/* Nuvio collections, stored and edited as JSON. */
#include "collections.h"
#include "store.h"
#include "common.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

int g_coll_version = 0;
static JNode *g_root;     /* J_ARR of collections */
static int g_dirty;

static char *path(void) { return str_printf("%s/collections.json", store_dir()); }

static JNode *ensure_root(void) {
    if (!g_root || g_root->type != J_ARR) { json_free(g_root); g_root = json_new(J_ARR); }
    return g_root;
}

void coll_load(void) {
    char *p = path();
    size_t len = 0;
    char *data = file_read_all(p, &len);
    free(p);
    json_free(g_root);
    g_root = NULL;
    g_dirty = 0;
    if (data) {
        JNode *f = json_parse(data, len);
        if (f && f->type == J_OBJ) {
            g_dirty = json_bool(f, "dirty", 0);
            JNode *arr = json_arr(f, "collections");
            if (arr) {   /* detach the array from the file object */
                char *t = json_dump(arr);
                if (t) g_root = json_parse(t, strlen(t));
                free(t);
            }
        }
        json_free(f);
        free(data);
    }
    ensure_root();
    g_coll_version++;
}

static void write_file(void) {
    char *arr = json_dump(ensure_root());
    char *doc = str_printf("{\"dirty\":%s,\"collections\":%s}", g_dirty ? "true" : "false", arr ? arr : "[]");
    char *p = path();
    if (doc) file_write_all(p, doc, strlen(doc));
    free(p);
    free(doc);
    free(arr);
}

void coll_save(void) {
    g_dirty = 1;
    write_file();
    g_coll_version++;
}

int coll_count(void) { return ensure_root()->len; }
JNode *coll_at(int i) { return json_at(ensure_root(), i); }
const char *coll_title(const JNode *c) { const char *t = json_str(c, "title"); return t && *t ? t : "Untitled collection"; }
int coll_pinned(const JNode *c) { return json_bool(c, "pinToTop", 0); }

static char *new_id(const char *prefix) {
    static unsigned n;
    return str_printf("%s-vita-%llu-%u", prefix, (unsigned long long)epoch_ms(), ++n);
}

JNode *coll_add(const char *title) {
    JNode *c = json_new(J_OBJ);
    char *id = new_id("collection");
    json_set_str(c, "id", id);
    free(id);
    json_set_str(c, "title", title);
    json_set_bool(c, "pinToTop", 0);
    json_set_str(c, "viewMode", "TABBED_GRID");
    json_set_bool(c, "showAllTab", 1);
    json_set_node(c, "folders", json_new(J_ARR));
    json_append(ensure_root(), c);
    return c;
}

void coll_remove(int i) { json_remove_at(ensure_root(), i); }
void coll_move(int i, int delta) { json_move(ensure_root(), i, i + delta); }

static JNode *folders(const JNode *c) { return json_arr(c, "folders"); }
int coll_folder_count(const JNode *c) { JNode *f = folders(c); return f ? f->len : 0; }
JNode *coll_folder(const JNode *c, int i) { return json_at(folders(c), i); }

JNode *coll_add_folder(JNode *c, const char *title) {
    JNode *arr = folders(c);
    if (!arr) arr = json_set_node(c, "folders", json_new(J_ARR));
    JNode *f = json_new(J_OBJ);
    char *id = new_id("folder");
    json_set_str(f, "id", id);
    free(id);
    json_set_str(f, "title", title);
    json_set_str(f, "tileShape", "POSTER");
    json_set_bool(f, "hideTitle", 0);
    json_set_node(f, "catalogSources", json_new(J_ARR));
    json_append(arr, f);
    return f;
}

void coll_remove_folder(JNode *c, int i) { json_remove_at(folders(c), i); }

int folder_source_count(const JNode *f) { JNode *s = json_arr(f, "catalogSources"); return s ? s->len : 0; }

int folder_source(const JNode *f, int i, const char **addon_id, const char **type, const char **catalog_id) {
    JNode *s = json_at(json_arr(f, "catalogSources"), i);
    if (!s) return 0;
    *addon_id = json_str(s, "addonId");
    *type = json_str(s, "type");
    *catalog_id = json_str(s, "catalogId");
    return *addon_id && *type && *catalog_id;
}

static int find_source(const JNode *f, const char *addon_id, const char *type, const char *catalog_id) {
    int n = folder_source_count(f);
    for (int i = 0; i < n; i++) {
        const char *a, *t, *c;
        if (folder_source(f, i, &a, &t, &c) && !strcmp(a, addon_id) && !strcmp(t, type) && !strcmp(c, catalog_id)) return i;
    }
    return -1;
}

int folder_has_source(const JNode *f, const char *addon_id, const char *type, const char *catalog_id) {
    return find_source(f, addon_id, type, catalog_id) >= 0;
}

void folder_toggle_source(JNode *f, const char *addon_id, const char *type, const char *catalog_id) {
    JNode *arr = json_arr(f, "catalogSources");
    if (!arr) arr = json_set_node(f, "catalogSources", json_new(J_ARR));
    int i = find_source(f, addon_id, type, catalog_id);
    if (i >= 0) { json_remove_at(arr, i); return; }
    JNode *s = json_new(J_OBJ);
    json_set_str(s, "addonId", addon_id);
    json_set_str(s, "type", type);
    json_set_str(s, "catalogId", catalog_id);
    json_append(arr, s);
}

int coll_dirty(void) { return g_dirty; }
char *coll_dump(void) { return json_dump(ensure_root()); }

void coll_mark_pushed(const char *pushed_json) {
    char *now = coll_dump();
    if (now && pushed_json && !strcmp(now, pushed_json)) { g_dirty = 0; write_file(); }
    free(now);
}

void coll_replace(const char *json_array, int force) {
    if ((g_dirty && !force) || !json_array) return;
    g_dirty = 0;
    JNode *n = json_parse(json_array, strlen(json_array));
    if (!n || n->type != J_ARR) { json_free(n); return; }
    char *old = coll_dump();
    int same = old && !strcmp(old, json_array);
    free(old);
    json_free(g_root);
    g_root = n;
    write_file();
    if (!same) g_coll_version++;
}
