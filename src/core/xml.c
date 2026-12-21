#include "xml.h"
#include "common.h"

#include <stdlib.h>
#include <string.h>
#include <ctype.h>

typedef struct {
    const char *p, *e;
} P;

static void put_utf8(StrBuf *b, unsigned cp) {
    char t[5] = { 0 };
    if (cp < 0x80) t[0] = (char)cp;
    else if (cp < 0x800) { t[0] = (char)(0xC0 | (cp >> 6)); t[1] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { t[0] = (char)(0xE0 | (cp >> 12)); t[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[2] = (char)(0x80 | (cp & 0x3F)); }
    else { t[0] = (char)(0xF0 | (cp >> 18)); t[1] = (char)(0x80 | ((cp >> 12) & 0x3F)); t[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); t[3] = (char)(0x80 | (cp & 0x3F)); }
    sb_append(b, t);
}

/* Appends s[0..n) to b, decoding entities. */
static void decode_into(StrBuf *b, const char *s, size_t n) {
    const char *e = s + n;
    char tmp[2] = { 0, 0 };
    while (s < e) {
        if (*s == '&') {
            const char *semi = memchr(s, ';', (size_t)(e - s));
            if (semi && semi - s < 12) {
                size_t l = (size_t)(semi - s - 1);
                const char *nm = s + 1;
                unsigned cp = 0;
                int ok = 1;
                if (l == 2 && !strncmp(nm, "lt", 2)) cp = '<';
                else if (l == 2 && !strncmp(nm, "gt", 2)) cp = '>';
                else if (l == 3 && !strncmp(nm, "amp", 3)) cp = '&';
                else if (l == 4 && !strncmp(nm, "quot", 4)) cp = '"';
                else if (l == 4 && !strncmp(nm, "apos", 4)) cp = '\'';
                else if (l > 1 && nm[0] == '#') cp = (unsigned)(nm[1] == 'x' || nm[1] == 'X' ? strtoul(nm + 2, NULL, 16) : strtoul(nm + 1, NULL, 10));
                else ok = 0;
                if (ok && cp) { put_utf8(b, cp); s = semi + 1; continue; }
            }
        }
        if (b->len + 1 >= b->cap) {   /* single chars: grow via sb_append */
            tmp[0] = *s;
            sb_append(b, tmp);
        } else {
            b->s[b->len++] = *s;
            b->s[b->len] = 0;
        }
        s++;
    }
}

static char *decode(const char *s, size_t n) {
    StrBuf b = { 0 };
    sb_append(&b, "");
    decode_into(&b, s, n);
    return b.s;
}

static int is_name(char c) { return isalnum((unsigned char)c) || c == '_' || c == '-' || c == ':' || c == '.' || (unsigned char)c >= 0x80; }
static void skip_ws(P *p) { while (p->p < p->e && isspace((unsigned char)*p->p)) p->p++; }

static int skip_until(P *p, const char *end) {
    size_t n = strlen(end);
    while ((size_t)(p->e - p->p) >= n) {
        if (!memcmp(p->p, end, n)) { p->p += n; return 1; }
        p->p++;
    }
    p->p = p->e;
    return 0;
}

static void add_text(XNode *n, const char *s, size_t len, int raw) {
    if (!len) return;
    StrBuf b = { 0 };
    sb_append(&b, n->text ? n->text : "");
    if (raw) {
        char *t = xstrndup(s, len);
        sb_append(&b, t);
        free(t);
    } else decode_into(&b, s, len);
    free(n->text);
    n->text = b.s;
}

static void append_child(XNode *parent, XNode *c) {
    c->parent = parent;
    if (parent->last) parent->last->next = c; else parent->child = c;
    parent->last = c;
}

XNode *xml_parse(const char *s, size_t len) {
    if (!s) return NULL;
    P p = { s, s + len };
    if (len >= 3 && (unsigned char)s[0] == 0xEF && (unsigned char)s[1] == 0xBB && (unsigned char)s[2] == 0xBF) p.p += 3;
    XNode *root = calloc(1, sizeof(XNode));
    if (!root) return NULL;
    XNode *cur = root;
    unsigned depth = 0;
    while (p.p < p.e) {
        if (*p.p != '<') {
            const char *t = p.p;
            while (p.p < p.e && *p.p != '<') p.p++;
            if (cur != root) add_text(cur, t, (size_t)(p.p - t), 0);
            continue;
        }
        if (p.p + 4 <= p.e && !memcmp(p.p, "<!--", 4)) { p.p += 4; skip_until(&p, "-->"); continue; }
        if (p.p + 9 <= p.e && !memcmp(p.p, "<![CDATA[", 9)) {
            p.p += 9;
            const char *t = p.p;
            int closed = skip_until(&p, "]]>");
            const char *te = closed ? p.p - 3 : p.p;
            if (cur != root) add_text(cur, t, (size_t)(te - t), 1);
            continue;
        }
        if (p.p + 2 <= p.e && (p.p[1] == '?' || p.p[1] == '!')) {
            if (p.p[1] == '?') skip_until(&p, "?>");
            else {   /* <!DOCTYPE ...> possibly with [ ... ] */
                int depth = 0;
                while (p.p < p.e) {
                    if (*p.p == '[') depth++;
                    else if (*p.p == ']') depth--;
                    else if (*p.p == '>' && depth <= 0) { p.p++; break; }
                    p.p++;
                }
            }
            continue;
        }
        if (p.p + 2 <= p.e && p.p[1] == '/') {   /* closing tag */
            p.p += 2;
            while (p.p < p.e && *p.p != '>') p.p++;
            if (p.p < p.e) p.p++;
            if (cur != root) { cur = cur->parent; depth--; }
            continue;
        }
        /* opening tag */
        p.p++;
        const char *nm = p.p;
        while (p.p < p.e && is_name(*p.p)) p.p++;
        if (p.p == nm) continue;   /* stray '<' */
        XNode *n = calloc(1, sizeof(XNode));
        if (!n) { xml_free(root); return NULL; }
        append_child(cur, n);
        n->name = xstrndup(nm, (size_t)(p.p - nm));
        XAttr *alast = NULL;
        int selfclose = 0;
        for (;;) {
            skip_ws(&p);
            if (p.p >= p.e) break;
            if (*p.p == '/') { selfclose = 1; p.p++; continue; }
            if (*p.p == '>') { p.p++; break; }
            const char *an = p.p;
            while (p.p < p.e && is_name(*p.p)) p.p++;
            if (p.p == an) { p.p++; continue; }
            XAttr *a = calloc(1, sizeof(XAttr));
            if (!a) { xml_free(root); return NULL; }
            if (alast) alast->next = a; else n->attrs = a;
            alast = a;
            a->name = xstrndup(an, (size_t)(p.p - an));
            if (!a->name) { xml_free(root); return NULL; }
            skip_ws(&p);
            if (p.p < p.e && *p.p == '=') {
                p.p++;
                skip_ws(&p);
                if (p.p < p.e && (*p.p == '"' || *p.p == '\'')) {
                    char q = *p.p++;
                    const char *v = p.p;
                    while (p.p < p.e && *p.p != q) p.p++;
                    a->value = decode(v, (size_t)(p.p - v));
                    if (p.p < p.e) p.p++;
                } else {
                    const char *v = p.p;
                    while (p.p < p.e && !isspace((unsigned char)*p.p) && *p.p != '>' && *p.p != '/') p.p++;
                    a->value = decode(v, (size_t)(p.p - v));
                }
            } else a->value = xstrdup("");
        }
        if (!selfclose) {
            if (++depth > 64) { xml_free(root); return NULL; }
            cur = n;
        }
    }
    if (!root->child) { xml_free(root); return NULL; }
    return root;
}

void xml_free(XNode *n) {
    while (n) {
        XNode *next = n->next;
        xml_free(n->child);
        for (XAttr *a = n->attrs; a;) { XAttr *an = a->next; free(a->name); free(a->value); free(a); a = an; }
        free(n->name);
        free(n->text);
        free(n);
        n = next;
    }
}

const char *xml_attr(const XNode *n, const char *name) {
    for (XAttr *a = n ? n->attrs : NULL; a; a = a->next) if (!strcmp(a->name, name)) return a->value;
    return NULL;
}

XNode *xml_child(const XNode *n, const char *name) {
    for (XNode *c = n ? n->child : NULL; c; c = c->next) if (c->name && (!name || !strcmp(c->name, name))) return c;
    return NULL;
}

XNode *xml_next(const XNode *n, const char *name) {
    for (XNode *c = n ? n->next : NULL; c; c = c->next) if (c->name && (!name || !strcmp(c->name, name))) return c;
    return NULL;
}

const char *xml_child_text(const XNode *n, const char *name) {
    XNode *c = xml_child(n, name);
    return c ? (c->text ? c->text : "") : NULL;
}

const char *xml_child_text_lang(const XNode *n, const char *name) {
    const char *best = NULL;
    int score = -1;
    for (XNode *c = xml_child(n, name); c; c = xml_next(c, name)) {
        const char *l = xml_attr(c, "lang");
        int s = !l ? 2 : !strcmp(l, "en_GB") || !strcmp(l, "en_gb") ? 3 : !strncmp(l, "en", 2) ? 2 : 0;
        if (s > score) { score = s; best = c->text ? c->text : ""; }
    }
    return best;
}

char *xml_escape(const char *s) {
    StrBuf b = { 0 };
    sb_append(&b, "");
    for (; s && *s; s++) {
        switch (*s) {
        case '<': sb_append(&b, "&lt;"); break;
        case '>': sb_append(&b, "&gt;"); break;
        case '&': sb_append(&b, "&amp;"); break;
        case '"': sb_append(&b, "&quot;"); break;
        default: { char t[2] = { *s, 0 }; sb_append(&b, t); }
        }
    }
    return b.s;
}
