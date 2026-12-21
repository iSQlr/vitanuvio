#ifndef VN_VIDEO_SURFACES_H
#define VN_VIDEO_SURFACES_H

/* Two extra surfaces travel between the decoder ring and display. A surface
 * leaves the display only after the caller fences previous presentations.
 * Indices in the decode ring are owned by the caller and never appear here. */
typedef struct {
    int current, retired, spare[2], available;
} VnSurfaces;

static inline VnSurfaces vn_surfaces_init(int slots) {
    return (VnSurfaces){ -1, -1, { slots, slots + 1 }, 2 };
}

static inline int vn_surfaces_need_fence(const VnSurfaces *p) {
    return p->available == 0;
}

/* Only after a successful fence and relock of both prior display surfaces. */
static inline void vn_surfaces_recycle(VnSurfaces *p) {
    p->spare[0] = p->retired;
    p->spare[1] = p->current;
    p->available = 2;
    p->retired = p->current = -1;
}

static inline int vn_surfaces_present(VnSurfaces *p, int decoded) {
    p->retired = p->current;
    p->current = decoded;
    return p->spare[--p->available];
}
#endif
