#ifndef TOMBA_FRAME_INTERP_CORE_H
#define TOMBA_FRAME_INTERP_CORE_H
/*
 * Tomba display-rate frame interpolation: host-only frame records and the
 * in-between frame builder. No guest execution, no guest memory pointers and
 * no graphics API here; the plugin (tomba_frame_interp_plugin.c) fills records
 * from guest RAM at the game's own flip and hands the triangles to the
 * framework's private presentation target (presentation_gpu.h).
 *
 * Correspondence never comes from screen positions or draw order. Every
 * packet in Tomba's ordering table was allocated from the game's bump
 * allocator (NEXT_PRIM, scratchpad 0x1F800164) inside one producer call that
 * the plugin observed: an object draw function (owner = the TObj, its slot
 * generation and type), a model drawer (owner + face list + the GTE transform
 * the game loaded for it), or a fixed UI/scene stage. A packet's identity is
 * (owner, emission ordinal inside that owner). Motion comes from the owner's
 * source state in both frames:
 *
 *   LERP       the owner emitted the same packet shapes (codes, texture
 *              coordinates, CLUT, page, sprite size) in both frames: each
 *              packet's vertices move between their two drawn positions.
 *   ANCHOR     the shapes changed (a new animation cel): the newer cels move
 *              with the owner's source anchor (its 16.16 world position
 *              through the view camera, or its screen position).
 *   REPROJECT  a model packet: its vertices are taken back to model space with
 *              the newer GTE transform and the packet's own OT depth, then
 *              sampled between the two transforms. Camera-only motion of world
 *              geometry is therefore exact up to the per-face average depth.
 *   NONE       unknown producers, UI, cuts, new or vanished owners.
 *
 * Nothing extrapolates: f in [0,1] always lies between two completed frames.
 */
#include <stddef.h>
#include <stdint.h>
#include "presentation_gpu.h"
#include "presentation_wide.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    TFI_MAX_PACKETS = 8192,
    TFI_MAX_WORDS = 65536,
    TFI_MAX_SPANS = 2048,
    TFI_MAX_OWNERS = 1024,
    TFI_MAX_MODELS = 512,
    TFI_OT_ENTRIES = 0x328,
    TFI_MAX_TRIANGLES = 32768,
    TFI_MAX_UPLOADS = 32
};

enum TfiOwnerKind {
    TFI_OWNER_STATIC = 0,     /* UI / unknown: never moves in between */
    TFI_OWNER_OBJECT = 1,     /* object without a usable anchor: LERP only */
    TFI_OWNER_WORLD = 2,      /* object projected from its world position */
    TFI_OWNER_SCREEN = 3,     /* object drawn at its screen position */
    TFI_OWNER_UI = 4          /* fixed screen stage (HUD, fades, menus): never moves */
};

typedef struct TfiView {
    /* Row-major GTE rotation (already divided by 4096) and translation. */
    double r[9], t[3];
} TfiView;

typedef struct TfiOwner {
    uint64_t key;             /* identity: address | generation<<32 | type<<56 */
    uint8_t kind;
    uint8_t has_anchor;
    double anchor[2];         /* drawn-screen anchor (draw-relative pixels) */
    uint32_t first, count;    /* packet indices into TfiFrame.by_owner */
} TfiOwner;

typedef struct TfiModel {
    uint64_t key;             /* owner key ^ face-list address */
    uint32_t owner;
    TfiView view;             /* GTE R/T at the drawer's entry */
    int32_t ot_base;          /* OT index of the drawer's ot argument */
    double zsf3, zsf4;        /* GTE ZSF3/ZSF4 (OTZ scale) */
} TfiModel;

typedef struct TfiSpan {
    uint32_t start;           /* physical NEXT_PRIM at the producer's entry */
    uint32_t owner;           /* index into owners */
    int32_t model;            /* index into models, -1 for none */
} TfiSpan;

typedef struct TfiPacket {
    uint32_t addr;            /* physical address of the tag */
    uint32_t word;            /* first GP0 word in TfiFrame.words */
    uint16_t nwords;
    uint16_t bucket;          /* OT index the packet hangs from */
    uint32_t owner;
    int32_t model;
    uint32_t ordinal;         /* emission ordinal inside its owner */
} TfiPacket;

typedef struct TfiEnv {
    int clip_x0, clip_y0, clip_x1, clip_y1;   /* inclusive VRAM draw area */
    int ofs_x, ofs_y;
    uint32_t e1, e2;          /* texpage/dither, texture window */
    int isbg;
    uint32_t bg;              /* GP0 colour (r | g<<8 | b<<16) */
} TfiEnv;

typedef struct TfiFrame {
    uint64_t seq;
    uint32_t scene;           /* area/section word; a change is a cut */
    int refuse;               /* VRAM transfers, overflow: never a pair */
    int32_t refuse_packet;    /* first packet the GP0 validation refused, or -1 */
    /* CPU->VRAM uploads (GP0 A0h) inside the OT, inclusive VRAM rects
     * x0,y0,x1,y1. The retained texture version is taken before DrawOTag, so
     * it lacks these texels: in-between images leave out the primitives that
     * sample them (the native image shows them one present later). */
    uint32_t nuploads;
    int16_t uploads[TFI_MAX_UPLOADS][4];
    TfiEnv env;
    PsxPresentationWideLayout wide;
    double h, ofx, ofy;       /* GTE projection */
    TfiView camera;           /* VIEW_CAMERA at the scene start */
    /* Top-down map areas (overlay INFO2): the 2D camera in map pixels. The
     * map layers and scenery are drawn at map - camera by handlers that have
     * no producer hook; in between they follow the camera. */
    int topdown;
    double cam2d[2];
    uint32_t npackets, nwords, nspans, nowners, nmodels;
    TfiPacket packets[TFI_MAX_PACKETS];        /* OT (draw) order */
    uint32_t by_owner[TFI_MAX_PACKETS];        /* packet indices grouped by owner, emission order */
    uint32_t words[TFI_MAX_WORDS];
    /* Captured on the emulation thread; only command-start entries are used. */
    PsxPresentationWidePrimitive wide_words[TFI_MAX_WORDS];
    TfiSpan spans[TFI_MAX_SPANS];
    TfiOwner owners[TFI_MAX_OWNERS];
    TfiModel models[TFI_MAX_MODELS];
} TfiFrame;

/* ---- Building a record (emulation thread) ---- */
void tfi_frame_begin(TfiFrame *frame, uint64_t seq);
/* A producer starts at physical NEXT_PRIM `start`. Returns the owner index,
 * or -1 when the record is full (the record then refuses). Consecutive
 * markers for the same key keep one owner; a later marker of the same key
 * (an owner drawn twice) also maps to it. */
int tfi_frame_owner(TfiFrame *frame, uint32_t start, uint64_t key, int kind,
                    int has_anchor, double ax, double ay);
/* A model drawer inside the current producer. */
int tfi_frame_model(TfiFrame *frame, uint32_t start, uint64_t key,
                    const TfiView *view, int32_t ot_base, double zsf3, double zsf4);
/* Append one OT packet in draw order. Returns 0 when full (refuses). */
int tfi_frame_packet(TfiFrame *frame, uint32_t addr, uint16_t bucket,
                     const uint32_t *words, uint16_t nwords);
/* Attribute packets to spans, group them by owner and validate the GP0
 * stream. [buffer_lo, buffer_hi) is the physical range of this frame's
 * primitive buffer; packets outside it have no observed producer. Returns 1
 * when the record can take part in a pair. */
int tfi_frame_seal(TfiFrame *frame, uint32_t buffer_lo, uint32_t buffer_hi);

/* ---- GTE-style projection used for anchors (host doubles) ---- */
int tfi_project(const TfiView *view, double h, double ofx, double ofy,
                const double world[3], double screen[2], double *depth);
void tfi_view_from_gte(TfiView *view, const uint32_t ctrl[8]);

/* ---- The in-between frame (render thread) ---- */
typedef struct TfiOutput {
    PsxPresentationTriangle *triangles;
    PsxPresentationMaterial *materials;
    uint32_t triangle_cap, material_cap;
    uint32_t triangle_count, material_count;
    /* Statistics of the last build. */
    uint32_t lerp, anchored, reprojected, still, refused, camera;
    /* Optional diagnostics: when non-NULL (TFI_MAX_PACKETS entries), the
     * motion each newer packet received (1 lerp, 2 anchor, 3 reproject,
     * 4 camera, 0 none). */
    uint8_t *packet_motion;
    /* Diagnostics: polygon vertices shared by several packets of one owner
     * in the newer frame whose own in-between positions differed (welded to
     * the first; tomba_frame_interp_core.c vmap_weld). split_at: newer x, y,
     * owner, distance welded in 1/100 px. */
    uint32_t splits;
    int32_t split_at[8][4];
} TfiOutput;

typedef struct TfiBuildParams {
    uint64_t texture_version; /* newer record's retained VRAM */
    int display_x, display_y; /* displayed (older) buffer origin */
    uint8_t filter;           /* presentation filter for these primitives */
    double max_step;          /* larger per-frame motions are cuts, pixels */
    /* VRAM colour basis of the native renderer (c5_to_float): 0 = k*8/255
     * ([video] accurate_blending, the default), 1 = k/31. A GP0(02h) fill is a
     * 15-bit VRAM write; the in-between image must show the same colour. */
    uint8_t basis31;
} TfiBuildParams;

/* Is (older, newer) an interpolable pair shown at display (x, y)? */
int tfi_pair_ok(const TfiFrame *older, const TfiFrame *newer,
                int display_x, int display_y);
/* Build the newer frame's packets at blend f (0 = older, 1 = newer) into
 * out, at the displayed buffer's VRAM position. 0 means: refuse, keep the
 * native image. */
int tfi_build(const TfiFrame *older, const TfiFrame *newer, double f,
              const TfiBuildParams *params, TfiOutput *out);

/* The framework's display-rate alpha (0.5 at the native present through 1.0
 * at the next one) as this title's blend between the displayed frame and the
 * already completed next one. */
static inline double tfi_blend_from_alpha(double alpha) {
    double f = 2.0 * alpha - 1.0;
    return f < 0.0 ? 0.0 : f > 1.0 ? 1.0 : f;
}

#ifdef __cplusplus
}
#endif
#endif
