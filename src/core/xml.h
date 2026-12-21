/* Small DOM XML parser: enough for Kodi's addon.xml, addons.xml, settings.xml and
 * Stalker/Xtream replies. Entities, CDATA and comments are handled; DTDs are skipped. */
#ifndef NUVIO_XML_H
#define NUVIO_XML_H

#include <stddef.h>

typedef struct XAttr {
    char *name, *value;
    struct XAttr *next;
} XAttr;

typedef struct XNode {
    char *name;            /* element name (NULL for the document root) */
    char *text;            /* concatenated character data directly inside this element */
    XAttr *attrs;
    struct XNode *child, *last, *next, *parent;
} XNode;

XNode *xml_parse(const char *s, size_t len);    /* NULL on error; returns a root whose children are the top elements */
void xml_free(XNode *n);

const char *xml_attr(const XNode *n, const char *name);          /* NULL if missing */
XNode *xml_child(const XNode *n, const char *name);              /* first child element with that name */
XNode *xml_next(const XNode *n, const char *name);               /* next sibling with that name */
const char *xml_child_text(const XNode *n, const char *name);    /* text of the first such child, NULL if none */
/* Like xml_child_text, preferring lang="en_GB" / "en" / no lang among several (summary, description). */
const char *xml_child_text_lang(const XNode *n, const char *name);

char *xml_escape(const char *s);   /* for writing settings.xml; caller frees */

#endif
