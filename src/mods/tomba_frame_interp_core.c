/* Tomba display-rate frame interpolation: frame records and the in-between
 * frame builder. See tomba_frame_interp_core.h for the model. */
#include "tomba_frame_interp_core.h"
/* The one shared PS1 UV sampling model (runtime/src), so in-between frames
 * sample exactly the texels the native GL path samples. */
#include "../src/gpu_uv.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static int32_t sext11(uint32_t v) { return ((int32_t)(v << 21)) >> 21; }

/* ------------------------------------------------------------------------
 * GP0 packet shapes
 * ---------------------------------------------------------------------- */

/* Number of words of the command starting at words[0], or 0 when the packet
 * ends early. Polylines run to their terminator. */
static unsigned command_words(const uint32_t *w, unsigned avail) {
    const uint32_t op = w[0] >> 24;
    unsigned n = 1;
    if (op == 0x02) n = 3;
    else if (op >= 0x20 && op < 0x40) {
        const unsigned nv = (op & 0x08) ? 4 : 3, tex = (op & 0x04) != 0,
                       gouraud = (op & 0x10) != 0;
        n = 1 + nv * (1 + tex) + (gouraud ? nv - 1 : 0);
    } else if (op >= 0x40 && op < 0x60) {
        const unsigned gouraud = (op & 0x10) != 0;
        if (op & 0x08) {
            /* Polyline: vertices until a 0x5xxx5xxx terminator word. */
            n = 0;
            for (unsigned k = 3; k < avail; ++k)
                if ((w[k] & 0xF000F000u) == 0x50005000u) { n = k + 1; break; }
            if (!n) return 0;
        } else {
            n = gouraud ? 4 : 3;
        }
    } else if (op >= 0x60 && op < 0x80) {
        const unsigned size = (op >> 3) & 3, tex = (op & 0x04) != 0;
        n = 2 + tex + (size == 0);
    } else if (op >= 0xA0 && op < 0xC0) {
        /* CPU->VRAM: header, position, size, then the halfwords two per word. */
        if (avail < 3) return 0;
        const uint32_t w16 = w[2] & 0xFFFFu, h16 = w[2] >> 16;
        const uint32_t wd = ((w16 - 1u) & 0x3FFu) + 1u, ht = ((h16 - 1u) & 0x1FFu) + 1u;
        n = 3u + (unsigned)((wd * ht + 1u) / 2u);
    } else if (op >= 0x80 && op < 0xE0) {
        n = 0xFFFF; /* VRAM copy / readback: refused by the caller */
    }
    return n <= avail ? n : 0;
}

/* Vertex positions (draw-relative) of one packet, in command/vertex order. */
static unsigned packet_vertices(const uint32_t *w, unsigned nwords,
                                double *xy, unsigned cap) {
    unsigned i = 0, nv = 0;
    while (i < nwords) {
        const unsigned n = command_words(w + i, nwords - i);
        if (!n || n == 0xFFFF) return nv;
        const uint32_t op = w[i] >> 24;
        if (op >= 0x20 && op < 0x40) {
            const unsigned count = (op & 0x08) ? 4 : 3, tex = (op & 0x04) != 0,
                           gouraud = (op & 0x10) != 0;
            unsigned k = i + 1;
            for (unsigned v = 0; v < count; ++v) {
                if (v && gouraud) ++k;
                if (nv < cap) {
                    xy[nv * 2] = sext11(w[k] & 0x7FF);
                    xy[nv * 2 + 1] = sext11((w[k] >> 16) & 0x7FF);
                }
                ++nv; ++k;
                if (tex) ++k;
            }
        } else if (op >= 0x40 && op < 0x60) {
            const unsigned gouraud = (op & 0x10) != 0;
            unsigned k = i + 1;
            const unsigned end = i + n - ((op & 0x08) ? 1 : 0);
            unsigned v = 0;
            while (k < end) {
                if (v && gouraud) { ++k; if (k >= end) break; }
                if (nv < cap) {
                    xy[nv * 2] = sext11(w[k] & 0x7FF);
                    xy[nv * 2 + 1] = sext11((w[k] >> 16) & 0x7FF);
                }
                ++nv; ++k; ++v;
            }
        } else if (op >= 0x60 && op < 0x80) {
            if (nv < cap) {
                xy[nv * 2] = sext11(w[i + 1] & 0x7FF);
                xy[nv * 2 + 1] = sext11((w[i + 1] >> 16) & 0x7FF);
            }
            ++nv;
        }
        i += n;
    }
    return nv;
}

/* Same producer shape: command codes and sizes, texture coordinates, CLUT,
 * page and sprite sizes. Positions and colours are free to differ. */
static int same_shape(const uint32_t *a, unsigned na, const uint32_t *b, unsigned nb) {
    if (na != nb) return 0;
    unsigned i = 0;
    while (i < na) {
        const unsigned n = command_words(a + i, na - i);
        if (!n || n == 0xFFFF || command_words(b + i, nb - i) != n) return 0;
        const uint32_t op = a[i] >> 24;
        if ((b[i] >> 24) != op) return 0;
        if (op >= 0x20 && op < 0x40) {
            const unsigned count = (op & 0x08) ? 4 : 3, tex = (op & 0x04) != 0,
                           gouraud = (op & 0x10) != 0;
            unsigned k = i + 1;
            for (unsigned v = 0; v < count; ++v) {
                if (v && gouraud) ++k;
                ++k;
                if (tex) {
                    /* uv + CLUT (vertex 0) / uv + texpage (vertex 1). */
                    const uint32_t mask = v < 2 ? 0xFFFFFFFFu : 0x0000FFFFu;
                    if ((a[k] & mask) != (b[k] & mask)) return 0;
                    ++k;
                }
            }
        } else if (op >= 0x60 && op < 0x80) {
            unsigned k = i + 2;
            if (op & 0x04) { if (a[k] != b[k]) return 0; ++k; }
            if (((op >> 3) & 3) == 0 && a[k] != b[k]) return 0;
        } else if (op >= 0xE0) {
            if (a[i] != b[i]) return 0;
        } else if (op >= 0x40 && op < 0x60) {
            /* Lines have no texture; the code and length already match. */
        } else if (op == 0x02) {
            if (a[i + 1] != b[i + 1] || a[i + 2] != b[i + 2]) return 0;
        }
        i += n;
    }
    return 1;
}

/* ------------------------------------------------------------------------
 * Records
 * ---------------------------------------------------------------------- */

void tfi_frame_begin(TfiFrame *frame, uint64_t seq) {
    frame->seq = seq;
    frame->scene = 0;
    frame->refuse = 0;
    frame->refuse_packet = -1;
    frame->nuploads = 0;
    frame->topdown = 0;
    frame->cam2d[0] = frame->cam2d[1] = 0;
    memset(&frame->env, 0, sizeof frame->env);
    memset(&frame->wide, 0, sizeof frame->wide);
    frame->h = frame->ofx = frame->ofy = 0;
    memset(&frame->camera, 0, sizeof frame->camera);
    frame->npackets = frame->nwords = frame->nspans = 0;
    frame->nowners = frame->nmodels = 0;
    /* Owner 0 is the anonymous stage: anything allocated before the first
     * observed producer, or outside the primitive buffer. */
    TfiOwner *o = &frame->owners[frame->nowners++];
    memset(o, 0, sizeof *o);
    o->kind = TFI_OWNER_STATIC;
}

static int find_owner(const TfiFrame *frame, uint64_t key) {
    for (uint32_t i = frame->nowners; i-- > 1;)
        if (frame->owners[i].key == key) return (int)i;
    return -1;
}

static int push_span(TfiFrame *frame, uint32_t start, uint32_t owner, int32_t model) {
    if (frame->nspans) {
        TfiSpan *last = &frame->spans[frame->nspans - 1];
        if (start < last->start) { frame->refuse = 1; return 0; }
        if (start == last->start) {
            /* The previous producer emitted nothing: replace it. */
            last->owner = owner; last->model = model;
            return 1;
        }
        if (last->owner == owner && last->model == model) return 1;
    }
    if (frame->nspans >= TFI_MAX_SPANS) { frame->refuse = 1; return 0; }
    TfiSpan *s = &frame->spans[frame->nspans++];
    s->start = start; s->owner = owner; s->model = model;
    return 1;
}

int tfi_frame_owner(TfiFrame *frame, uint32_t start, uint64_t key, int kind,
                    int has_anchor, double ax, double ay) {
    int index = find_owner(frame, key);
    if (index >= 0 && has_anchor && !frame->owners[index].has_anchor) {
        /* A generic producer (drawObject, getObjectRenderKind) saw the object
         * first; the specific drawer knows how it is positioned. */
        TfiOwner *o = &frame->owners[index];
        o->kind = (uint8_t)kind;
        o->has_anchor = 1;
        o->anchor[0] = ax;
        o->anchor[1] = ay;
    }
    if (index < 0) {
        if (frame->nowners >= TFI_MAX_OWNERS) { frame->refuse = 1; return -1; }
        index = (int)frame->nowners++;
        TfiOwner *o = &frame->owners[index];
        memset(o, 0, sizeof *o);
        o->key = key;
        o->kind = (uint8_t)kind;
        o->has_anchor = (uint8_t)(has_anchor != 0);
        o->anchor[0] = ax;
        o->anchor[1] = ay;
    }
    if (!push_span(frame, start, (uint32_t)index, -1)) return -1;
    return index;
}

int tfi_frame_model(TfiFrame *frame, uint32_t start, uint64_t key,
                    const TfiView *view, int32_t ot_base, double zsf3, double zsf4) {
    const uint32_t owner = frame->nspans ? frame->spans[frame->nspans - 1].owner : 0;
    const uint64_t full = key ^ (frame->owners[owner].key * 0x9E3779B97F4A7C15ull);
    int index = -1;
    for (uint32_t i = 0; i < frame->nmodels; ++i)
        if (frame->models[i].key == full) { index = (int)i; break; }
    if (index < 0) {
        if (frame->nmodels >= TFI_MAX_MODELS) { frame->refuse = 1; return -1; }
        index = (int)frame->nmodels++;
        TfiModel *m = &frame->models[index];
        m->key = full;
        m->owner = owner;
        m->view = *view;
        m->ot_base = ot_base;
        m->zsf3 = zsf3;
        m->zsf4 = zsf4;
    }
    if (!push_span(frame, start, owner, index)) return -1;
    return index;
}

int tfi_frame_packet(TfiFrame *frame, uint32_t addr, uint16_t bucket,
                     const uint32_t *words, uint16_t nwords) {
    if (frame->npackets >= TFI_MAX_PACKETS ||
        frame->nwords + nwords > TFI_MAX_WORDS) {
        frame->refuse = 1;
        return 0;
    }
    TfiPacket *p = &frame->packets[frame->npackets++];
    p->addr = addr;
    p->word = frame->nwords;
    p->nwords = nwords;
    p->bucket = bucket;
    p->owner = 0;
    p->model = -1;
    p->ordinal = 0;
    memcpy(frame->words + frame->nwords, words, (size_t)nwords * 4u);
    memset(frame->wide_words + frame->nwords, 0,
           (size_t)nwords * sizeof frame->wide_words[0]);
    frame->nwords += nwords;
    return 1;
}

static const TfiFrame *s_sort_frame;
static int by_owner_cmp(const void *pa, const void *pb) {
    const TfiPacket *a = &s_sort_frame->packets[*(const uint32_t *)pa];
    const TfiPacket *b = &s_sort_frame->packets[*(const uint32_t *)pb];
    if (a->owner != b->owner) return a->owner < b->owner ? -1 : 1;
    if (a->addr != b->addr) return a->addr < b->addr ? -1 : 1;
    return 0;
}

/* Note a CPU->VRAM upload (GP0 A0h) of a packet; other commands pass. Returns
 * 0 (refuse the record) when the upload writes into this frame's draw area or
 * there are more uploads than the record can carry. */
static int record_upload(TfiFrame *frame, const uint32_t *c) {
    const uint32_t op = c[0] >> 24;
    if (op < 0xA0 || op >= 0xC0) return 1;
    const int x = (int)(c[1] & 0x3FFu), y = (int)((c[1] >> 16) & 0x1FFu);
    const int wd = (int)((((c[2] & 0xFFFFu) - 1u) & 0x3FFu) + 1u);
    const int ht = (int)((((c[2] >> 16) - 1u) & 0x1FFu) + 1u);
    const int x1 = x + wd - 1, y1 = y + ht - 1;
    if (x1 > 1023 || y1 > 511) return 0;   /* wraps around VRAM: not modelled */
    if (x <= frame->env.clip_x1 && x1 >= frame->env.clip_x0 &&
        y <= frame->env.clip_y1 && y1 >= frame->env.clip_y0) return 0;
    if (frame->nuploads >= TFI_MAX_UPLOADS) return 0;
    int16_t *r = frame->uploads[frame->nuploads++];
    r[0] = (int16_t)x; r[1] = (int16_t)y; r[2] = (int16_t)x1; r[3] = (int16_t)y1;
    return 1;
}

/* Attribute each packet to the producer span that allocated it. Packets
 * outside [lo, hi) (not from the bump allocator) stay anonymous. */
int tfi_frame_seal(TfiFrame *frame, uint32_t lo, uint32_t hi) {
    for (uint32_t i = 0; i < frame->npackets; ++i) {
        TfiPacket *p = &frame->packets[i];
        const uint32_t *w = frame->words + p->word;
        /* GP0 validation: VRAM transfers in the OT change textures in the
         * middle of the frame; a single retained version cannot show them. */
        unsigned k = 0;
        while (k < p->nwords) {
            const unsigned n = command_words(w + k, p->nwords - k);
            if (!n || n == 0xFFFF || !record_upload(frame, w + k)) {
                if (!frame->refuse) frame->refuse_packet = (int32_t)i;
                frame->refuse = 1;
                break;
            }
            k += n;
        }
        p->owner = 0;
        p->model = -1;
        if (p->addr < lo || p->addr >= hi || !frame->nspans ||
            p->addr < frame->spans[0].start) continue;
        uint32_t a = 0, b = frame->nspans;
        while (b - a > 1) {
            const uint32_t m = (a + b) / 2;
            if (frame->spans[m].start <= p->addr) a = m; else b = m;
        }
        p->owner = frame->spans[a].owner;
        p->model = frame->spans[a].model;
    }
    for (uint32_t i = 0; i < frame->npackets; ++i) frame->by_owner[i] = i;
    s_sort_frame = frame;
    qsort(frame->by_owner, frame->npackets, sizeof frame->by_owner[0], by_owner_cmp);
    s_sort_frame = NULL;
    for (uint32_t i = 0; i < frame->nowners; ++i) {
        frame->owners[i].first = 0;
        frame->owners[i].count = 0;
    }
    for (uint32_t i = 0; i < frame->npackets; ++i) {
        TfiPacket *p = &frame->packets[frame->by_owner[i]];
        TfiOwner *o = &frame->owners[p->owner];
        if (!o->count) o->first = i;
        p->ordinal = o->count++;
    }
    return !frame->refuse;
}

/* ------------------------------------------------------------------------
 * Projection
 * ---------------------------------------------------------------------- */

void tfi_view_from_gte(TfiView *view, const uint32_t c[8]) {
    const int16_t r11 = (int16_t)c[0], r12 = (int16_t)(c[0] >> 16);
    const int16_t r13 = (int16_t)c[1], r21 = (int16_t)(c[1] >> 16);
    const int16_t r22 = (int16_t)c[2], r23 = (int16_t)(c[2] >> 16);
    const int16_t r31 = (int16_t)c[3], r32 = (int16_t)(c[3] >> 16);
    const int16_t r33 = (int16_t)c[4];
    const int16_t r[9] = { r11, r12, r13, r21, r22, r23, r31, r32, r33 };
    for (unsigned i = 0; i < 9; ++i) view->r[i] = r[i] / 4096.0;
    for (unsigned i = 0; i < 3; ++i) view->t[i] = (double)(int32_t)c[5 + i];
}

static void view_apply(const TfiView *v, const double p[3], double out[3]) {
    for (unsigned row = 0; row < 3; ++row)
        out[row] = v->r[row * 3] * p[0] + v->r[row * 3 + 1] * p[1] +
                   v->r[row * 3 + 2] * p[2] + v->t[row];
}

static int view_unapply(const TfiView *v, const double q[3], double out[3]) {
    const double *m = v->r;
    const double c00 = m[4] * m[8] - m[5] * m[7];
    const double c01 = m[5] * m[6] - m[3] * m[8];
    const double c02 = m[3] * m[7] - m[4] * m[6];
    const double det = m[0] * c00 + m[1] * c01 + m[2] * c02;
    if (!isfinite(det) || fabs(det) < 1e-6) return 0;
    const double d[3] = { q[0] - v->t[0], q[1] - v->t[1], q[2] - v->t[2] };
    const double inv[9] = {
        c00 / det, (m[2] * m[7] - m[1] * m[8]) / det, (m[1] * m[5] - m[2] * m[4]) / det,
        c01 / det, (m[0] * m[8] - m[2] * m[6]) / det, (m[2] * m[3] - m[0] * m[5]) / det,
        c02 / det, (m[1] * m[6] - m[0] * m[7]) / det, (m[0] * m[4] - m[1] * m[3]) / det
    };
    for (unsigned row = 0; row < 3; ++row)
        out[row] = inv[row * 3] * d[0] + inv[row * 3 + 1] * d[1] + inv[row * 3 + 2] * d[2];
    return 1;
}

int tfi_project(const TfiView *view, double h, double ofx, double ofy,
                const double world[3], double screen[2], double *depth) {
    double v[3];
    view_apply(view, world, v);
    if (!(v[2] >= 1.0) || h <= 0) return 0;
    screen[0] = ofx + h * v[0] / v[2];
    screen[1] = ofy + h * v[1] / v[2];
    if (depth) *depth = v[2];
    return isfinite(screen[0]) && isfinite(screen[1]);
}

/* ------------------------------------------------------------------------
 * The in-between frame
 * ---------------------------------------------------------------------- */

int tfi_pair_ok(const TfiFrame *older, const TfiFrame *newer,
                int display_x, int display_y) {
    if (!older || !newer || older->refuse || newer->refuse) return 0;
    if (newer->seq != older->seq + 1) return 0;
    if (older->scene != newer->scene) return 0;
    if (older->env.clip_x1 - older->env.clip_x0 != newer->env.clip_x1 - newer->env.clip_x0 ||
        older->env.clip_y1 - older->env.clip_y0 != newer->env.clip_y1 - newer->env.clip_y0) return 0;
    if (!psx_presentation_wide_compatible(&older->wide, &newer->wide)) return 0;
    if (older->wide.active && (older->wide.width <= 0 || older->wide.width > 1024)) return 0;
    if (older->env.clip_x0 != display_x || older->env.clip_y0 != display_y) return 0;
    if (older->h != newer->h || older->ofx != newer->ofx || older->ofy != newer->ofy) return 0;
    /* A camera cut is not motion: the view translation jumped further than
     * any scroll in one frame. */
    double d2 = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const double d = newer->camera.t[i] - older->camera.t[i];
        d2 += d * d;
    }
    return d2 <= 512.0 * 512.0;
}

enum { MOTION_NONE, MOTION_LERP, MOTION_TRANSLATE, MOTION_REPROJECT };

typedef struct Motion {
    int kind;
    const uint32_t *old_words;     /* LERP: the older packet */
    unsigned old_nwords;
    double dx, dy;                 /* TRANSLATE */
    const TfiModel *old_model, *new_model; /* REPROJECT */
} Motion;

typedef struct Builder {
    const TfiFrame *older, *newer;
    const TfiBuildParams *params;
    TfiOutput *out;
    double f;
    int shift_x, shift_y;
    /* GP0 state while walking the newer OT. */
    uint32_t e1, e2;
    int clip[4], ofs_x, ofs_y, mask_set, mask_check;
    /* Owner decisions for this build. */
    int *owner_motion;             /* per newer owner: MOTION_* */
    int *owner_old;                /* matching older owner index or -1 */
    double *owner_delta;           /* TRANSLATE offsets, 2 per owner */
    PsxPresentationWidePrimitive wide_primitive;
    int wide_phase, wide_backdrop;
    int wide_cover;
    double cover_left, cover_width;
    uint32_t cover_color;
} Builder;

static void flat_cover(Builder *b, double x, double width, uint32_t color) {
    const PsxPresentationWideLayout *wide = &b->older->wide;
    if (!wide->active || !psx_presentation_wide_flat_cover(
            x, width, wide->native_x, wide->native_width)) return;
    b->wide_cover = 1;
    b->cover_left = x;
    b->cover_width = width;
    b->cover_color = color;
}

/* The native mono-quad path routes semi-transparent axis-aligned boxes to
 * its flat-rectangle renderer, regardless of corner emission order. */
static int quad_rect(const double x[4], const double y[4], double *left,
                     double *top, double *width, double *height) {
    double x0 = x[0], x1 = x[0], y0 = y[0], y1 = y[0];
    for (unsigned i = 1; i < 4; ++i) {
        if (x[i] < x0) x0 = x[i];
        if (x[i] > x1) x1 = x[i];
        if (y[i] < y0) y0 = y[i];
        if (y[i] > y1) y1 = y[i];
    }
    if (!(x1 > x0 && y1 > y0)) return 0;
    unsigned corners = 0;
    for (unsigned i = 0; i < 4; ++i) {
        if ((x[i] != x0 && x[i] != x1) || (y[i] != y0 && y[i] != y1)) return 0;
        corners |= 1u << ((x[i] == x1 ? 1u : 0u) | (y[i] == y1 ? 2u : 0u));
    }
    if (corners != 15u) return 0;
    *left = x0; *top = y0; *width = x1 - x0; *height = y1 - y0;
    return 1;
}

static uint32_t push_material(Builder *b, const PsxPresentationMaterial *m) {
    TfiOutput *o = b->out;
    if (o->material_count && !memcmp(&o->materials[o->material_count - 1], m, sizeof *m))
        return o->material_count - 1;
    if (o->material_count >= o->material_cap) return UINT32_MAX;
    o->materials[o->material_count] = *m;
    return o->material_count++;
}

static int push_triangle(Builder *b, uint32_t material,
                         const PsxPresentationDrawVertex v[3]) {
    TfiOutput *o = b->out;
    if (material == UINT32_MAX || o->triangle_count >= o->triangle_cap) return 0;
    PsxPresentationTriangle *t = &o->triangles[o->triangle_count++];
    memset(t, 0, sizeof *t);
    t->identity = o->triangle_count;
    t->resource = material;
    t->flags = PSX_PRESENTATION_AFFINE_UV;
    for (unsigned i = 0; i < 3; ++i) {
        t->vertices[i] = v[i];
        const PsxPresentationWideLayout *wide = &b->older->wide;
        if (b->wide_cover) {
            t->vertices[i].x = (v[i].x - b->cover_left) * wide->width / b->cover_width;
            /* wide_flat_rect_direct uses the native 15-bit colour basis. */
            for (unsigned ch = 0; ch < 3; ++ch)
                t->vertices[i].color[ch] =
                    (float)(((b->cover_color >> (ch * 8)) & 0xFFu) & 0xF8u) / 255.0f;
            continue;
        }
        t->vertices[i].x = psx_presentation_wide_x(wide, &b->wide_primitive,
                                                 b->wide_backdrop, v[i].x);
        if (wide->active && !b->wide_primitive.cancel_view_shift)
            t->vertices[i].x += (b->newer->wide.view_shift - wide->view_shift) * b->f;
    }
    return 1;
}

static void base_material(Builder *b, PsxPresentationMaterial *m) {
    memset(m, 0, sizeof *m);
    m->semi = -1;
    int clip[4];
    memcpy(clip, b->clip, sizeof clip);
    psx_presentation_wide_clip(&b->older->wide, clip);
    if (b->wide_cover) { clip[0] = 0; clip[2] = b->older->wide.width - 1; }
    for (unsigned i = 0; i < 4; ++i) m->clip[i] = (int16_t)clip[i];
    m->texture_window = b->e2 & 0xFFFFFu;
    m->filter = b->params->filter;
    m->texture_version = b->params->texture_version;
    if (b->mask_set) m->flags |= PSX_PRESENTATION_MASK_SET;
    if (b->mask_check) m->flags |= PSX_PRESENTATION_MASK_CHECK;
}

static uint16_t valid_texpage(uint32_t tp) {
    tp &= 0x1FFu;
    if (((tp >> 7) & 3) == 3) tp = (tp & ~0x180u) | 0x100u; /* reserved: 15-bit */
    return (uint16_t)tp;
}

static void color_of(uint32_t c, float out[4]) {
    out[0] = (float)(c & 0xFF) / 255.0f;
    out[1] = (float)((c >> 8) & 0xFF) / 255.0f;
    out[2] = (float)((c >> 16) & 0xFF) / 255.0f;
    out[3] = 1.0f;
}

/* Move one draw-relative vertex by the packet's motion. */
static void move_vertex(const Builder *b, const Motion *mo, unsigned index,
                        const TfiPacket *p, unsigned packet_vertices_count,
                        const double *old_xy, double *x, double *y) {
    (void)p;
    switch (mo->kind) {
    case MOTION_LERP:
        if (index < packet_vertices_count) {
            *x = old_xy[index * 2] + (*x - old_xy[index * 2]) * b->f;
            *y = old_xy[index * 2 + 1] + (*y - old_xy[index * 2 + 1]) * b->f;
        }
        break;
    case MOTION_TRANSLATE:
        *x += mo->dx;
        *y += mo->dy;
        break;
    case MOTION_REPROJECT: {
        const TfiFrame *nf = b->newer;
        const TfiModel *nm = mo->new_model, *om = mo->old_model;
        const int quad = packet_vertices_count >= 4;
        const int otz = (int)p->bucket - nm->ot_base;
        if (otz <= 0) break;
        double z;
        const double zsf = quad ? nm->zsf4 : nm->zsf3;
        if (zsf > 0) z = (double)otz * 4096.0 / (zsf * (quad ? 4.0 : 3.0));
        else z = (double)otz * 4.0;
        if (!(z >= 1.0)) break;
        const double vn[3] = { (*x - nf->ofx) * z / nf->h, (*y - nf->ofy) * z / nf->h, z };
        double local[3], vo[3];
        if (!view_unapply(&nm->view, vn, local)) break;
        view_apply(&om->view, local, vo);
        double vf[3];
        for (unsigned i = 0; i < 3; ++i) vf[i] = vo[i] + (vn[i] - vo[i]) * b->f;
        if (!(vo[2] >= 1.0) || !(vf[2] >= 1.0)) break;
        const double ox = nf->ofx + nf->h * vo[0] / vo[2];
        const double oy = nf->ofy + nf->h * vo[1] / vo[2];
        if (fabs(ox - *x) > b->params->max_step || fabs(oy - *y) > b->params->max_step) break;
        *x = nf->ofx + nf->h * vf[0] / vf[2];
        *y = nf->ofy + nf->h * vf[1] / vf[2];
        break;
    }
    default:
        break;
    }
}

static void emit_fill(Builder *b, int x, int y, int w, int h, uint32_t color) {
    if (w <= 0 || h <= 0) return;
    PsxPresentationMaterial m;
    base_material(b, &m);
    m.flags &= ~(uint32_t)(PSX_PRESENTATION_MASK_SET | PSX_PRESENTATION_MASK_CHECK);
    m.clip[0] = (int16_t)(x < 0 ? 0 : x > 1023 ? 1023 : x);
    m.clip[1] = (int16_t)(y < 0 ? 0 : y > 511 ? 511 : y);
    m.clip[2] = (int16_t)(x + w - 1 > 1023 ? 1023 : x + w - 1);
    m.clip[3] = (int16_t)(y + h - 1 > 511 ? 511 : y + h - 1);
    int clip[4] = { m.clip[0], m.clip[1], m.clip[2], m.clip[3] };
    psx_presentation_wide_clip(&b->older->wide, clip);
    for (unsigned i = 0; i < 4; ++i) m.clip[i] = (int16_t)clip[i];
    m.filter = 0;
    const uint32_t mat = push_material(b, &m);
    const PsxPresentationWidePrimitive saved_primitive = b->wide_primitive;
    const int saved_backdrop = b->wide_backdrop;
    if (b->older->wide.active && x <= b->older->wide.native_x &&
        x + w >= b->older->wide.native_x + b->older->wide.native_width) {
        memset(&b->wide_primitive, 0, sizeof b->wide_primitive);
        b->wide_primitive.cancel_view_shift = 1;
        b->wide_backdrop = 1;
    }
    /* A fill writes 15-bit VRAM: drop the low three bits per channel and
     * expand in the native renderer's basis, or the in-between background
     * differs from the native one (Tomba's sky #6097F9 shows as 96,144,248). */
    float c[4];
    for (unsigned ch = 0; ch < 3; ++ch) {
        const unsigned k = ((color >> (ch * 8)) & 0xFFu) >> 3;
        c[ch] = b->params->basis31 ? (float)k / 31.0f : (float)(k << 3) / 255.0f;
    }
    c[3] = 1.0f;
    PsxPresentationDrawVertex v[4];
    memset(v, 0, sizeof v);
    const double xs[4] = { x, x + w, x, x + w }, ys[4] = { y, y, y + h, y + h };
    for (unsigned i = 0; i < 4; ++i) {
        v[i].x = xs[i]; v[i].y = ys[i]; v[i].reciprocal_z = 1;
        memcpy(v[i].color, c, sizeof c);
    }
    const PsxPresentationDrawVertex t0[3] = { v[0], v[1], v[2] }, t1[3] = { v[1], v[2], v[3] };
    push_triangle(b, mat, t0);
    push_triangle(b, mat, t1);
    b->wide_primitive = saved_primitive;
    b->wide_backdrop = saved_backdrop;
}

static int rect_hits_upload(const TfiFrame *f, int x0, int y0, int x1, int y1) {
    for (uint32_t i = 0; i < f->nuploads; ++i) {
        const int16_t *r = f->uploads[i];
        if (x0 <= r[2] && x1 >= r[0] && y0 <= r[3] && y1 >= r[1]) return 1;
    }
    return 0;
}

/* Does a textured primitive read texels or CLUT entries that an upload inside
 * this frame's OT replaced? Those are missing from the retained version.
 * Conservative: a texture window means the whole page. */
static int samples_upload(const Builder *b, uint32_t texpage, uint16_t clut,
                          int umin, int vmin, int umax, int vmax) {
    const TfiFrame *f = b->newer;
    if (!f->nuploads) return 0;
    const int depth = (int)((texpage >> 7) & 3);
    const int px = (int)(texpage & 15u) * 64, py = (int)((texpage >> 4) & 1u) * 256;
    if (b->e2 & 0xFFFFFu) { umin = vmin = 0; umax = vmax = 255; }
    if (umin < 0) umin = 0;
    if (vmin < 0) vmin = 0;
    if (umax > 255) umax = 255;
    if (vmax > 255) vmax = 255;
    const int shift = depth == 0 ? 2 : depth == 1 ? 1 : 0;
    if (rect_hits_upload(f, px + (umin >> shift), py + vmin, px + (umax >> shift), py + vmax))
        return 1;
    if (depth < 2) {
        const int cx = (int)(clut & 0x3Fu) * 16, cy = (int)((clut >> 6) & 0x1FFu);
        if (rect_hits_upload(f, cx, cy, cx + (depth == 0 ? 15 : 255), cy)) return 1;
    }
    return 0;
}

/* Emit every command of one newer packet with its motion. */
/* Shared vertices. A polygon vertex at one newer-frame screen position,
 * shared by several packets of one owner, is one mesh vertex there: the
 * native image draws those packets watertight. Its in-between position must
 * be one position too, or the packets crack apart (Tomba's houses in motion:
 * sky and grass lines along their edges). The first packet's position wins;
 * later packets weld to it. TfiOutput.splits counts welds that moved a
 * vertex, split_at the first few (newer x, y, owner, distance x100). */
enum { VMAP = 8192 };
static struct { int32_t nx, ny; double x, y; uint32_t owner, used; } s_vmap[VMAP];
static uint32_t s_vmap_gen;
static void vmap_weld(Builder *b, int nx, int ny, uint32_t owner, double *x, double *y) {
    uint32_t h = ((uint32_t)nx * 73856093u ^ (uint32_t)ny * 19349663u ^ owner * 83492791u) & (VMAP - 1);
    for (unsigned probe = 0; probe < 32; ++probe, h = (h + 1) & (VMAP - 1)) {
        if (s_vmap[h].used != s_vmap_gen) {
            s_vmap[h].used = s_vmap_gen; s_vmap[h].nx = nx; s_vmap[h].ny = ny;
            s_vmap[h].x = *x; s_vmap[h].y = *y; s_vmap[h].owner = owner;
            return;
        }
        if (s_vmap[h].nx == nx && s_vmap[h].ny == ny && s_vmap[h].owner == owner) {
            const double dx = s_vmap[h].x - *x, dy = s_vmap[h].y - *y;
            if (dx != 0 || dy != 0) {
                TfiOutput *o = b->out;
                if (o->splits < 8) {
                    o->split_at[o->splits][0] = nx; o->split_at[o->splits][1] = ny;
                    o->split_at[o->splits][2] = (int32_t)owner;
                    o->split_at[o->splits][3] = (int32_t)(100.0 * sqrt(dx * dx + dy * dy));
                }
                o->splits++;
            }
            *x = s_vmap[h].x; *y = s_vmap[h].y;
            return;
        }
    }
}

static int emit_packet(Builder *b, const TfiPacket *p, const Motion *mo) {
    const uint32_t *w = b->newer->words + p->word;
    double old_xy[2 * 64];
    unsigned old_count = 0;
    if (mo->kind == MOTION_LERP)
        old_count = packet_vertices(mo->old_words, mo->old_nwords, old_xy, 64);
    unsigned vindex = 0;
    unsigned i = 0;
    while (i < p->nwords) {
        const unsigned n = command_words(w + i, p->nwords - i);
        if (!n || n == 0xFFFF) return 0;
        const uint32_t *c = w + i;
        const uint32_t op = c[0] >> 24;
        b->wide_cover = 0;
        b->wide_primitive = b->newer->wide_words[p->word + i];
        psx_presentation_wide_phase_note(&b->wide_phase, op);
        b->wide_backdrop = psx_presentation_wide_backdrop(&b->older->wide,
            &b->wide_primitive, b->wide_phase, op);
        if (op == 0xE1) b->e1 = c[0] & 0x3FFFu;
        else if (op == 0xE2) b->e2 = c[0] & 0xFFFFFu;
        else if (op == 0xE3) {
            b->clip[0] = (int)(c[0] & 0x3FF) + b->shift_x;
            b->clip[1] = (int)((c[0] >> 10) & 0x1FF) + b->shift_y;
        } else if (op == 0xE4) {
            b->clip[2] = (int)(c[0] & 0x3FF) + b->shift_x;
            b->clip[3] = (int)((c[0] >> 10) & 0x1FF) + b->shift_y;
        } else if (op == 0xE5) {
            b->ofs_x = sext11(c[0] & 0x7FF) + b->shift_x;
            b->ofs_y = sext11((c[0] >> 11) & 0x7FF) + b->shift_y;
        } else if (op == 0xE6) {
            b->mask_set = (c[0] & 1) != 0;
            b->mask_check = (c[0] & 2) != 0;
        } else if (op == 0x02) {
            const int x = (int)(c[1] & 0x3F0) + b->shift_x;
            const int y = (int)((c[1] >> 16) & 0x1FF) + b->shift_y;
            const int fw = (int)(((c[2] & 0x3FF) + 0xF) & ~0xFu);
            const int fh = (int)((c[2] >> 16) & 0x1FF);
            emit_fill(b, x, y, fw, fh, c[0] & 0xFFFFFFu);
        } else if (op >= 0x20 && op < 0x40) {
            const unsigned count = (op & 0x08) ? 4 : 3, tex = (op & 0x04) != 0,
                           gouraud = (op & 0x10) != 0, semi = (op & 0x02) != 0,
                           raw = tex && (op & 0x01);
            double xs[4], ys[4];
            int nraw[4][2];
            int us[4] = {0}, vs[4] = {0};
            uint32_t colors[4];
            uint16_t clut = 0, tp = 0;
            unsigned k = 1;
            for (unsigned v = 0; v < count; ++v) {
                colors[v] = (v && gouraud) ? c[k++] & 0xFFFFFFu : c[0] & 0xFFFFFFu;
                double x = sext11(c[k] & 0x7FF), y = sext11((c[k] >> 16) & 0x7FF);
                nraw[v][0] = (int)x + b->ofs_x; nraw[v][1] = (int)y + b->ofs_y;
                move_vertex(b, mo, vindex, p, old_count ? old_count : (count),
                            old_xy, &x, &y);
                ++vindex;
                xs[v] = x + b->ofs_x;
                ys[v] = y + b->ofs_y;
                ++k;
                if (tex) {
                    us[v] = (int)(c[k] & 0xFF);
                    vs[v] = (int)((c[k] >> 8) & 0xFF);
                    if (v == 0) clut = (uint16_t)(c[k] >> 16);
                    if (v == 1) tp = (uint16_t)(c[k] >> 16);
                    ++k;
                }
            }
            if (b->older->wide.active && !tex && !gouraud && count == 4) {
                double x, y, width, height;
                if (quad_rect(xs, ys, &x, &y, &width, &height)) {
                    const int full_display = xs[0] == xs[2] && xs[1] == xs[3] &&
                        ys[0] == ys[1] && ys[2] == ys[3] &&
                        xs[1] > xs[0] && ys[2] > ys[0] &&
                        xs[0] <= b->ofs_x && xs[1] >= b->ofs_x + b->older->wide.native_width &&
                        ys[0] <= b->ofs_y && ys[2] >= b->ofs_y +
                            b->older->env.clip_y1 - b->older->env.clip_y0 + 1;
                    if (semi || full_display) flat_cover(b, x, width, c[0]);
                    if (b->wide_cover) {
                        /* Match the native flat-rectangle route, including
                         * corner order, so the cover blends exactly once. */
                        xs[0] = xs[2] = x; xs[1] = xs[3] = x + width;
                        ys[0] = ys[1] = y; ys[2] = ys[3] = y + height;
                    }
                }
            }
            PsxPresentationMaterial m;
            base_material(b, &m);
            if (tex) {
                b->e1 = (b->e1 & ~0x1FFu) | (tp & 0x1FFu);
                m.flags |= PSX_PRESENTATION_TEXTURED;
                if (raw) m.flags |= PSX_PRESENTATION_RAW_TEXTURE;
                m.texpage = valid_texpage(tp);
                m.clut_x = (uint16_t)((clut & 0x3F) * 16);
                m.clut_y = (uint16_t)((clut >> 6) & 0x1FF);
                if (semi) m.semi = (int16_t)((tp >> 5) & 3);
            } else if (semi) {
                m.semi = (int16_t)((b->e1 >> 5) & 3);
            }
            if ((b->e1 & 0x200) && (gouraud || (tex && !raw)))
                m.flags |= PSX_PRESENTATION_DITHER;
            if (!tex) m.filter = 0;
            if (tex) {
                int u0 = 255, v0 = 255, u1 = 0, v1 = 0;
                for (unsigned v = 0; v < count; ++v) {
                    if (us[v] < u0) u0 = us[v];
                    if (us[v] > u1) u1 = us[v];
                    if (vs[v] < v0) v0 = vs[v];
                    if (vs[v] > v1) v1 = vs[v];
                }
                /* Texture page state above still changed, as on hardware. */
                if (samples_upload(b, tp, clut, u0, v0, u1, v1)) { i += n; continue; }
            }
            if (p->owner)   /* owner 0: anonymous packets, no shared identity */
                for (unsigned v = 0; v < count; ++v)
                    vmap_weld(b, nraw[v][0], nraw[v][1], p->owner, &xs[v], &ys[v]);
            const unsigned tris = count == 4 ? 2 : 1;
            for (unsigned t = 0; t < tris; ++t) {
                const unsigned idx[3] = { t, t + 1, t + 2 };
                int ix[3], iy[3], tu[3], tv[3], lim[4] = { 0, 0, 255, 255 };
                for (unsigned j = 0; j < 3; ++j) {
                    ix[j] = (int)lround(xs[idx[j]]);
                    iy[j] = (int)lround(ys[idx[j]]);
                    tu[j] = us[idx[j]];
                    tv[j] = vs[idx[j]];
                }
                if (tex) psx_uv_tri_center_sample(ix, iy, tu, tv, 0, lim);
                PsxPresentationMaterial mt = m;
                for (unsigned j = 0; j < 4; ++j)
                    mt.uv_limits[j] = (uint16_t)(lim[j] < 0 ? 0 : lim[j] > 255 ? 255 : lim[j]);
                const uint32_t mat = push_material(b, &mt);
                PsxPresentationDrawVertex dv[3];
                memset(dv, 0, sizeof dv);
                /* Native pixel grid, as every native image: GTE screen
                 * coordinates are integers, and Tomba's meshes have
                 * T-junctions (a vertex on a neighbour's edge) that only
                 * close on that grid. Fractional in-between positions
                 * opened them into 1 px holes along polygon edges every
                 * other refresh. Shared vertices round identically. */
                for (unsigned j = 0; j < 3; ++j) {
                    dv[j].x = ix[j];
                    dv[j].y = iy[j];
                    dv[j].reciprocal_z = 1;
                    dv[j].uv[0] = (float)tu[j];
                    dv[j].uv[1] = (float)tv[j];
                    color_of(colors[idx[j]], dv[j].color);
                }
                if (!push_triangle(b, mat, dv)) return 0;
            }
        } else if (op >= 0x40 && op < 0x60) {
            const unsigned gouraud = (op & 0x10) != 0, semi = (op & 0x02) != 0;
            const unsigned end = n - ((op & 0x08) ? 1 : 0);
            double px = 0, py = 0;
            uint32_t pc = 0;
            unsigned k = 1, v = 0;
            PsxPresentationMaterial m;
            base_material(b, &m);
            m.filter = 0;
            if (semi) m.semi = (int16_t)((b->e1 >> 5) & 3);
            if ((b->e1 & 0x200) && gouraud) m.flags |= PSX_PRESENTATION_DITHER;
            const uint32_t mat = push_material(b, &m);
            while (k < end) {
                uint32_t color = c[0] & 0xFFFFFFu;
                if (v && gouraud) { color = c[k++] & 0xFFFFFFu; if (k >= end) break; }
                double x = sext11(c[k] & 0x7FF), y = sext11((c[k] >> 16) & 0x7FF);
                move_vertex(b, mo, vindex, p, old_count ? old_count : 64, old_xy, &x, &y);
                ++vindex;
                x = (double)lround(x + b->ofs_x); y = (double)lround(y + b->ofs_y);   /* native grid */
                if (v) {
                    /* One-pixel-wide quad along the segment. */
                    const int horizontal = fabs(x - px) >= fabs(y - py);
                    const double ex = horizontal ? 0 : 1, ey = horizontal ? 1 : 0;
                    PsxPresentationDrawVertex q[4];
                    memset(q, 0, sizeof q);
                    const double qx[4] = { px, x, px + ex, x + ex }, qy[4] = { py, y, py + ey, y + ey };
                    const uint32_t qc[4] = { pc, color, pc, color };
                    for (unsigned j = 0; j < 4; ++j) {
                        q[j].x = qx[j]; q[j].y = qy[j]; q[j].reciprocal_z = 1;
                        color_of(qc[j], q[j].color);
                    }
                    const PsxPresentationDrawVertex t0[3] = { q[0], q[1], q[2] },
                                                    t1[3] = { q[1], q[2], q[3] };
                    if (!push_triangle(b, mat, t0) || !push_triangle(b, mat, t1)) return 0;
                }
                px = x; py = y; pc = color;
                ++k; ++v;
            }
        } else if (op >= 0x60 && op < 0x80) {
            const unsigned size = (op >> 3) & 3, tex = (op & 0x04) != 0,
                           semi = (op & 0x02) != 0, raw = tex && (op & 0x01);
            double x = sext11(c[1] & 0x7FF), y = sext11((c[1] >> 16) & 0x7FF);
            move_vertex(b, mo, vindex, p, old_count ? old_count : 1, old_xy, &x, &y);
            ++vindex;
            /* Native grid: a sprite at a half pixel samples its texels half a
             * pixel off the native image's and shimmers against it. */
            x = (double)lround(x + b->ofs_x); y = (double)lround(y + b->ofs_y);
            unsigned k = 2;
            int u0 = 0, v0 = 0;
            uint16_t clut = 0;
            if (tex) {
                u0 = (int)(c[k] & 0xFF);
                v0 = (int)((c[k] >> 8) & 0xFF);
                clut = (uint16_t)(c[k] >> 16);
                ++k;
            }
            int rw, rh;
            if (size == 0) { rw = (int)(c[k] & 0x3FF); rh = (int)((c[k] >> 16) & 0x1FF); }
            else if (size == 1) rw = rh = 1;
            else if (size == 2) rw = rh = 8;
            else rw = rh = 16;
            if (rw > 0 && rh > 0 && tex &&
                samples_upload(b, b->e1, clut, u0, v0, u0 + rw - 1, v0 + rh - 1)) {
                i += n;
                continue;
            }
            if (rw > 0 && rh > 0) {
                if (!tex) flat_cover(b, x, rw, c[0]);
                PsxPresentationMaterial m;
                base_material(b, &m);
                int u1 = u0 + rw, v1 = v0 + rh, lim[4] = { 0, 0, 255, 255 };
                if (tex) {
                    m.flags |= PSX_PRESENTATION_TEXTURED;
                    if (raw) m.flags |= PSX_PRESENTATION_RAW_TEXTURE;
                    m.texpage = valid_texpage(b->e1);
                    m.clut_x = (uint16_t)((clut & 0x3F) * 16);
                    m.clut_y = (uint16_t)((clut >> 6) & 0x1FF);
                    psx_uv_rect_limits(u0, v0, u1, v1, lim);
                    psx_uv_rect_mirror_offset(&u0, &v0, &u1, &v1);
                } else {
                    m.filter = 0;
                }
                if (semi) m.semi = (int16_t)((b->e1 >> 5) & 3);
                for (unsigned j = 0; j < 4; ++j)
                    m.uv_limits[j] = (uint16_t)(lim[j] < 0 ? 0 : lim[j] > 255 ? 255 : lim[j]);
                const uint32_t mat = push_material(b, &m);
                PsxPresentationDrawVertex q[4];
                memset(q, 0, sizeof q);
                const double qx[4] = { x, x + rw, x, x + rw }, qy[4] = { y, y, y + rh, y + rh };
                const int qu[4] = { u0, u1, u0, u1 }, qv[4] = { v0, v0, v1, v1 };
                for (unsigned j = 0; j < 4; ++j) {
                    q[j].x = qx[j]; q[j].y = qy[j]; q[j].reciprocal_z = 1;
                    q[j].uv[0] = (float)qu[j]; q[j].uv[1] = (float)qv[j];
                    color_of(c[0] & 0xFFFFFFu, q[j].color);
                }
                const PsxPresentationDrawVertex t0[3] = { q[0], q[1], q[2] },
                                                t1[3] = { q[1], q[2], q[3] };
                if (!push_triangle(b, mat, t0) || !push_triangle(b, mat, t1)) return 0;
            }
        }
        i += n;
    }
    return 1;
}

typedef struct KeyIndex { uint64_t key; int32_t index; } KeyIndex;

static uint64_t mix64(uint64_t x) {
    x ^= x >> 33; x *= 0xff51afd7ed558ccdull; x ^= x >> 33;
    x *= 0xc4ceb93fe53b84f9ull; x ^= x >> 33;
    return x;
}

/* Open-addressed table, 2048 slots (> 2 x TFI_MAX_OWNERS). */
static void table_build(KeyIndex *t, unsigned cap, const uint64_t *keys,
                        unsigned stride_bytes, unsigned count, unsigned first) {
    for (unsigned i = 0; i < cap; ++i) t[i].index = -1;
    for (unsigned i = first; i < count; ++i) {
        const uint64_t key = *(const uint64_t *)((const char *)keys + (size_t)i * stride_bytes);
        unsigned h = (unsigned)mix64(key) & (cap - 1);
        while (t[h].index >= 0) h = (h + 1) & (cap - 1);
        t[h].key = key;
        t[h].index = (int32_t)i;
    }
}
static int table_find(const KeyIndex *t, unsigned cap, uint64_t key) {
    unsigned h = (unsigned)mix64(key) & (cap - 1);
    while (t[h].index >= 0) {
        if (t[h].key == key) return t[h].index;
        h = (h + 1) & (cap - 1);
    }
    return -1;
}

static double owner_max_lerp_step(const TfiFrame *nf, const TfiOwner *no,
                                  const TfiFrame *of, const TfiOwner *oo) {
    double worst = 0, a[128], c[128];
    for (uint32_t i = 0; i < no->count; ++i) {
        const TfiPacket *np = &nf->packets[nf->by_owner[no->first + i]];
        const TfiPacket *op = &of->packets[of->by_owner[oo->first + i]];
        const unsigned na = packet_vertices(nf->words + np->word, np->nwords, a, 64);
        const unsigned nc = packet_vertices(of->words + op->word, op->nwords, c, 64);
        const unsigned n = na < nc ? na : nc;
        for (unsigned k = 0; k < n && k < 64; ++k) {
            const double dx = fabs(a[k * 2] - c[k * 2]), dy = fabs(a[k * 2 + 1] - c[k * 2 + 1]);
            if (dx > worst) worst = dx;
            if (dy > worst) worst = dy;
        }
    }
    return worst;
}

int tfi_build(const TfiFrame *older, const TfiFrame *newer, double f,
              const TfiBuildParams *params, TfiOutput *out) {
    if (!older || !newer || !params || !out || !(f >= 0.0 && f <= 1.0)) return 0;
    if (!tfi_pair_ok(older, newer, params->display_x, params->display_y)) return 0;
    out->triangle_count = out->material_count = 0;
    out->lerp = out->anchored = out->reprojected = out->still = out->refused = out->camera = 0;
    out->splits = 0;
    if (++s_vmap_gen == 0) { memset(s_vmap, 0, sizeof s_vmap); s_vmap_gen = 1; }

    static KeyIndex owner_table[2048], model_table[1024];
    static int owner_motion[TFI_MAX_OWNERS], owner_old[TFI_MAX_OWNERS];
    static double owner_delta[TFI_MAX_OWNERS * 2];
    table_build(owner_table, 2048, &older->owners[0].key, sizeof(TfiOwner), older->nowners, 1);
    table_build(model_table, 1024, &older->models[0].key, sizeof(TfiModel), older->nmodels, 0);

    Builder b;
    memset(&b, 0, sizeof b);
    b.older = older; b.newer = newer; b.params = params; b.out = out; b.f = f;
    b.shift_x = older->env.clip_x0 - newer->env.clip_x0;
    b.shift_y = older->env.clip_y0 - newer->env.clip_y0;
    b.owner_motion = owner_motion; b.owner_old = owner_old; b.owner_delta = owner_delta;

    /* Owner decisions. */
    for (uint32_t i = 0; i < newer->nowners; ++i) {
        const TfiOwner *no = &newer->owners[i];
        owner_motion[i] = MOTION_NONE;
        owner_old[i] = -1;
        owner_delta[i * 2] = owner_delta[i * 2 + 1] = 0;
        if (i == 0 || no->kind == TFI_OWNER_STATIC || no->kind == TFI_OWNER_UI) continue;
        const int oi = table_find(owner_table, 2048, no->key);
        if (oi < 0) continue;
        const TfiOwner *oo = &older->owners[oi];
        owner_old[i] = oi;
        int same = no->count == oo->count && no->count > 0;
        for (uint32_t k = 0; same && k < no->count; ++k) {
            const TfiPacket *np = &newer->packets[newer->by_owner[no->first + k]];
            const TfiPacket *op = &older->packets[older->by_owner[oo->first + k]];
            same = same_shape(newer->words + np->word, np->nwords,
                              older->words + op->word, op->nwords);
        }
        if (same && owner_max_lerp_step(newer, no, older, oo) <= params->max_step) {
            owner_motion[i] = MOTION_LERP;
            continue;
        }
        if (no->has_anchor && oo->has_anchor) {
            const double dx = oo->anchor[0] - no->anchor[0];
            const double dy = oo->anchor[1] - no->anchor[1];
            if (fabs(dx) <= params->max_step && fabs(dy) <= params->max_step) {
                owner_motion[i] = MOTION_TRANSLATE;
                owner_delta[i * 2] = dx * (1.0 - f);
                owner_delta[i * 2 + 1] = dy * (1.0 - f);
            }
        }
    }

    /* Initial GP0 state: the newer frame's PutDrawEnv, moved onto the
     * displayed buffer. */
    b.e1 = newer->env.e1;
    b.e2 = newer->env.e2;
    b.clip[0] = newer->env.clip_x0 + b.shift_x;
    b.clip[1] = newer->env.clip_y0 + b.shift_y;
    b.clip[2] = newer->env.clip_x1 + b.shift_x;
    b.clip[3] = newer->env.clip_y1 + b.shift_y;
    b.ofs_x = newer->env.ofs_x + b.shift_x;
    b.ofs_y = newer->env.ofs_y + b.shift_y;
    if (newer->env.isbg)
        emit_fill(&b, b.clip[0], b.clip[1], b.clip[2] - b.clip[0] + 1,
                  b.clip[3] - b.clip[1] + 1, newer->env.bg);

    /* 2D camera of the top-down areas: screen = map - camera, so at blend f
     * a map-fixed packet sits (camera_new - camera_old) * (1 - f) from its
     * newer position. A larger jump than any scroll is a cut: no motion. */
    int cam_ok = 0;
    double cam_dx = 0, cam_dy = 0;
    if (older->topdown && newer->topdown) {
        const double ddx = newer->cam2d[0] - older->cam2d[0];
        const double ddy = newer->cam2d[1] - older->cam2d[1];
        if (fabs(ddx) <= params->max_step && fabs(ddy) <= params->max_step) {
            cam_ok = 1;
            cam_dx = ddx * (1.0 - f);
            cam_dy = ddy * (1.0 - f);
        }
    }

    for (uint32_t i = 0; i < newer->npackets; ++i) {
        const TfiPacket *p = &newer->packets[i];
        Motion mo;
        memset(&mo, 0, sizeof mo);
        const int om = owner_motion[p->owner];
        if (om == MOTION_LERP) {
            const TfiOwner *oo = &older->owners[owner_old[p->owner]];
            const TfiPacket *op = &older->packets[older->by_owner[oo->first + p->ordinal]];
            mo.kind = MOTION_LERP;
            mo.old_words = older->words + op->word;
            mo.old_nwords = op->nwords;
            out->lerp++;
        } else if (p->model >= 0) {
            const TfiModel *nm = &newer->models[p->model];
            const int oi = owner_old[p->owner] >= 0 || p->owner == 0 ?
                table_find(model_table, 1024, nm->key) : -1;
            if (oi >= 0) {
                mo.kind = MOTION_REPROJECT;
                mo.new_model = nm;
                mo.old_model = &older->models[oi];
                out->reprojected++;
            } else {
                out->still++;
            }
        } else if (om == MOTION_TRANSLATE) {
            mo.kind = MOTION_TRANSLATE;
            mo.dx = owner_delta[p->owner * 2];
            mo.dy = owner_delta[p->owner * 2 + 1];
            out->anchored++;
        } else if (cam_ok && (p->owner == 0 ||
                              newer->owners[p->owner].kind == TFI_OWNER_STATIC)) {
            /* Top-down map layers and scenery: drawn at map - camera. */
            mo.kind = MOTION_TRANSLATE;
            mo.dx = cam_dx;
            mo.dy = cam_dy;
            out->camera++;
        } else {
            out->still++;
        }
        if (out->packet_motion)
            out->packet_motion[i] = (uint8_t)(mo.kind == MOTION_LERP ? 1 :
                mo.kind == MOTION_REPROJECT ? 3 :
                mo.kind == MOTION_TRANSLATE ? (om == MOTION_TRANSLATE ? 2 : 4) : 0);
        if (!emit_packet(&b, p, &mo)) { out->refused++; return 0; }
    }
    return 1;
}
