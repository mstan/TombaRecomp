/*
 * Tomba display-rate frame interpolation (SCUS-94236).
 *
 * The game keeps its native 60 Hz logic and every native image. Between two
 * native presents the framework's display-rate path asks this producer for
 * extra images; each one is the newer completed frame's ordering table
 * redrawn at blend f between the displayed frame and that newer frame
 * (tomba_frame_interp_core.h). No guest code runs and no guest state changes.
 *
 * Why a completed pair is available: Tomba builds the OT for frame
 * j during logic, issues DrawOTag(j) at the next FlipFrame and only shows it
 * one flip later. When the native image j is presented, frame j+1 has already
 * been captured at its FlipFrame. The blend therefore moves toward the next
 * original image; nothing is predicted. Presentation scheduling and its
 * native-frame hold remain the shared engine's responsibility.
 *
 * Addresses (USA, from the Tombi-Decomp matching decompilation, MIT):
 *   FlipFrame 0x80016940; OT_FRAMEBUFFER 0x8009CA10 (stride 0xD10:
 *   0x328-entry reverse OT, DISPENV +0xCA0, DRAWENV +0xCB4); primitive
 *   buffer LOAD_BUFFER_ALT 0x800B3188 + index * 0xC000; scratchpad:
 *   VIEW_CAMERA 0x1F8000C0, NEXT_PRIM 0x1F800164, CURRENT_OT 0x1F8001E0,
 *   FRAME_BUFFER_INDEX 0x1F8001F4; GAME area/section word 0x8009BCC8.
 *
 * Requirements: OpenGL with the render and present threads. Presentation rate
 * is independent of native gameplay cadence; the shared wide layout also
 * carries the Widescreen mod's margins and HUD placement into extra images.
 */
#include "mod_plugins.h"
#include "cpu_state.h"
#include "presentation_gpu.h"
#include "gpu_render.h"
#include "gpu.h"
#include "gpu_gl_renderer.h"
#include "tomba_frame_interp_core.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

#define PKG "tomba.enhancement.geometry-interpolation"
#define FEATURE "geometry-interpolation"
#define PLUGIN "tomba.geometry-interpolation"

/* ---- Guest layout (SCUS-94236) ---- */
#define FLIP_FRAME            0x80016940u
#define OT_FRAMEBUFFER        0x8009CA10u
#define OT_STRIDE             0xD10u
#define OT_DRAWENV            0xCB4u
#define PRIM_BUFFER           0x800B3188u
#define PRIM_BUFFER_STRIDE    0xC000u
#define SP_VIEW_CAMERA        0x1F8000C0u
#define SP_NEXT_PRIM          0x1F800164u
#define SP_CURRENT_OT         0x1F8001E0u
#define SP_FRAME_BUFFER_INDEX 0x1F8001F4u
#define GAME_AREA_SECTION     0x8009BCC8u
#define SP_CAMERA_2D_X        0x1F800176u   /* SCREEN_ORIGIN_X[0] */
#define SP_CAMERA_2D_Y        0x1F80017Au

#define SLOTS 6
enum { SLOT_FREE, SLOT_BUILDING, SLOT_SUBMITTED, SLOT_READY };

typedef struct Slot {
    TfiFrame *frame;
    _Atomic int state;
    uint64_t version;       /* render thread only */
    int pinned;             /* render thread only */
} Slot;

static Slot s_slots[SLOTS];
static int s_enabled;

static int frame_rate_value(const char *value) {
    static const struct { const char *value; int fps; } choices[] = {
        { "display", 0 }, { "360", 360 }, { "240", 240 }, { "180", 180 },
        { "165", 165 }, { "144", 144 }, { "120", 120 }, { "60", 60 }
    };
    for (size_t i = 0; value && i < sizeof choices / sizeof choices[0]; ++i)
        if (!strcmp(value, choices[i].value)) return choices[i].fps;
    return -1;
}

static int frame_rate_changed(const char *option, const char *value) {
    if (!s_enabled || !option || strcmp(option, "frame-rate")) return 0;
    const int fps = frame_rate_value(value);
    return fps >= 0 ? psx_presentation_gpu_set_target_fps(fps) : 0;
}
static int s_building = -1;            /* emulation thread */
static uint64_t s_seq = 1;             /* emulation thread */
static int s_camera_valid;             /* this frame's VIEW_CAMERA is captured */

/* Render thread. */
static int s_latch_old = -1, s_latch_new = -1;
static int s_latch_x, s_latch_y;
static TfiOutput s_out;
static uint64_t s_built, s_refused;

/* Diagnostics, read by the "tomba_fi_stats" mod command (debug-server
 * thread): plain atomic counters, no behaviour depends on them. */
static _Atomic uint64_t st_flips, st_dropped, st_refused_records, st_snap_ok, st_snap_fail;
static _Atomic uint64_t st_present, st_latched, st_unlatched, st_stale, st_stale_max;
static _Atomic uint64_t st_last_snap_seq, st_built, st_build_refused, st_reused;
static _Atomic uint64_t st_ref_marker, st_ref_ot, st_ref_seal, st_rate_gated;
static _Atomic uint64_t st_build_ns, st_render_ns, st_prepare_max_ns, st_last_tris, st_last_slow;
static _Atomic uint64_t st_last_motion;   /* lerp | anchored<<16 | reprojected<<32 | still<<48 */
static _Atomic uint64_t st_last_camera;
static _Atomic uint64_t st_cam_samples, st_cam_moving, st_cam_last; /* dx | dy<<16 | f*1000<<32 */
static _Atomic uint64_t st_td_anchor_ok, st_td_anchor_fail;
static _Atomic uint64_t st_map_match, st_map_mismatch, st_map_last;
static _Atomic uint64_t st_slow2, st_slow4, st_build_max_ns, st_render_max_ns;
static int s_diag_check_map;
static uint8_t s_packet_motion[TFI_MAX_PACKETS];
static char s_pkt_text[1000];
static uint64_t diag_now_ns(void) {
#ifdef _WIN32
    /* MinGW's msvcrt headers have no timespec_get. */
    LARGE_INTEGER now, per_second;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&per_second);
    return (uint64_t)((double)now.QuadPart * 1e9 / (double)per_second.QuadPart);
#else
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
#endif
}
static char s_bad_text[256];   /* last refused packet (diagnostic text only) */
static char s_split_text[1024]; /* last in-between's shared-vertex splits */

static int stats_command(const char *args, char *reply, int cap) {
    if (args && !strcmp(args, "packets")) {
        (void)snprintf(reply, (size_t)cap, "%s", s_pkt_text[0] ? s_pkt_text : "none");
        return 0;
    }
    if (args && !strcmp(args, "diag")) {
        (void)snprintf(reply, (size_t)cap,
            "map_match=%llu map_mismatch=%llu map_dx=%d map_dy=%d slow2=%llu slow4=%llu "
            "build_max_ns=%llu render_max_ns=%llu",
            (unsigned long long)st_map_match, (unsigned long long)st_map_mismatch,
            (int)(int16_t)(st_map_last & 0xFFFF), (int)(int16_t)((st_map_last >> 16) & 0xFFFF),
            (unsigned long long)st_slow2, (unsigned long long)st_slow4,
            (unsigned long long)st_build_max_ns, (unsigned long long)st_render_max_ns);
        return 0;
    }
    if (args && !strcmp(args, "splits")) {
        (void)snprintf(reply, (size_t)cap, "%s", s_split_text[0] ? s_split_text : "none");
        return 0;
    }
    if (args && !strcmp(args, "bad")) {
        (void)snprintf(reply, (size_t)cap, "%s", s_bad_text[0] ? s_bad_text : "none");
        return 0;
    }
    return snprintf(reply, (size_t)cap,
        "target_fps=%d flips=%llu dropped=%llu refused_records=%llu snap_ok=%llu snap_fail=%llu "
        "present=%llu latched=%llu unlatched=%llu stale=%llu stale_max=%llu reused=%llu "
        "built=%llu build_refused=%llu ref_marker=%llu ref_ot=%llu ref_seal=%llu rate_gated=%llu "
        "build_ns=%llu render_ns=%llu prepare_max_ns=%llu last_tris=%llu last_slow=%llu "
        "m_lerp=%llu m_anchor=%llu m_reproj=%llu m_still=%llu m_camera=%llu "
        "cam_samples=%llu cam_moving=%llu cam_dx=%d cam_dy=%d f_milli=%u "
        "td_anchor_ok=%llu td_anchor_fail=%llu",
        psx_presentation_gpu_target_fps(),
        (unsigned long long)st_flips, (unsigned long long)st_dropped,
        (unsigned long long)st_refused_records, (unsigned long long)st_snap_ok,
        (unsigned long long)st_snap_fail, (unsigned long long)st_present,
        (unsigned long long)st_latched, (unsigned long long)st_unlatched,
        (unsigned long long)st_stale, (unsigned long long)st_stale_max,
        (unsigned long long)st_reused, (unsigned long long)st_built,
        (unsigned long long)st_build_refused, (unsigned long long)st_ref_marker,
        (unsigned long long)st_ref_ot, (unsigned long long)st_ref_seal,
        (unsigned long long)st_rate_gated, (unsigned long long)st_build_ns,
        (unsigned long long)st_render_ns, (unsigned long long)st_prepare_max_ns,
        (unsigned long long)st_last_tris, (unsigned long long)st_last_slow,
        (unsigned long long)(st_last_motion & 0xFFFF), (unsigned long long)((st_last_motion >> 16) & 0xFFFF),
        (unsigned long long)((st_last_motion >> 32) & 0xFFFF),
        (unsigned long long)(st_last_motion >> 48),
        (unsigned long long)st_last_camera, (unsigned long long)st_cam_samples,
        (unsigned long long)st_cam_moving, (int)(int16_t)(st_cam_last & 0xFFFF),
        (int)(int16_t)((st_cam_last >> 16) & 0xFFFF),
        (unsigned)((st_cam_last >> 32) & 0xFFFF),
        (unsigned long long)st_td_anchor_ok, (unsigned long long)st_td_anchor_fail) > 0 ? 0 : -1;
}

/* Object slot generations: a freed and reused slot is a new lifetime. */
#define GEN_CAP 4096u
static struct { uint32_t addr; uint32_t gen; } s_gen[GEN_CAP];

static uint32_t phys(uint32_t a) { return a & 0x1FFFFFFFu; }

static uint32_t *gen_slot(uint32_t addr) {
    addr = phys(addr);
    uint32_t h = (addr * 2654435761u) & (GEN_CAP - 1);
    for (uint32_t probe = 0; probe < GEN_CAP; ++probe) {
        if (s_gen[h].addr == addr) return &s_gen[h].gen;
        if (!s_gen[h].addr) { s_gen[h].addr = addr; s_gen[h].gen = 0; return &s_gen[h].gen; }
        h = (h + 1) & (GEN_CAP - 1);
    }
    return NULL;
}

static TfiFrame *building(void) {
    return s_building >= 0 ? s_slots[s_building].frame : NULL;
}

static uint32_t next_prim(void) {
    return phys(psx_mod_read_word(SP_NEXT_PRIM));
}

static void read_view(TfiView *view, uint32_t base) {
    for (unsigned i = 0; i < 9; ++i)
        view->r[i] = (int16_t)psx_mod_read_half(base + i * 2u) / 4096.0;
    for (unsigned i = 0; i < 3; ++i)
        view->t[i] = (double)(int32_t)psx_mod_read_word(base + 0x14u + i * 4u);
}

static void capture_camera(TfiFrame *frame, const CPUState *cpu) {
    read_view(&frame->camera, SP_VIEW_CAMERA);
    frame->h = (double)(cpu->gte_ctrl[26] & 0xFFFFu);
    frame->ofx = (double)(int32_t)cpu->gte_ctrl[24] / 65536.0;
    frame->ofy = (double)(int32_t)cpu->gte_ctrl[25] / 65536.0;
    s_camera_valid = 1;
}

/* ---- Producer markers ---- */

enum AnchorKind { ANCHOR_NONE, ANCHOR_WORLD, ANCHOR_SCREEN };

static void mark_object(CPUState *cpu, uint32_t object, int anchor_kind) {
    TfiFrame *frame = building();
    if (!frame || !object) return;
    if (!s_camera_valid) capture_camera(frame, cpu);
    const uint32_t *gen = gen_slot(object);
    const uint64_t key = (uint64_t)phys(object) |
        ((uint64_t)(gen ? *gen & 0xFFFFu : 0xFFFFu) << 32) |
        ((uint64_t)psx_mod_read_byte(object + 2) << 48) |
        ((uint64_t)psx_mod_read_byte(object + 3) << 56);
    const double a = (int16_t)psx_mod_read_half(object + 0x12);
    const double y = (int16_t)psx_mod_read_half(object + 0x16);
    double b = (int16_t)psx_mod_read_half(object + 0x1A);
    double anchor[2] = { 0, 0 };
    int has_anchor = 0, kind = TFI_OWNER_OBJECT;
    if (anchor_kind == ANCHOR_SCREEN) {
        anchor[0] = a; anchor[1] = y;
        has_anchor = 1;
        kind = TFI_OWNER_SCREEN;
    } else if (anchor_kind == ANCHOR_WORLD) {
        /* The sprite drawers' own rule: area 5 section 1 quarters depth. */
        if (psx_mod_read_word(GAME_AREA_SECTION) == 0x10005u) b = (double)((int)b >> 2);
        const double world[3] = { a, y, b };
        has_anchor = tfi_project(&frame->camera, frame->h, frame->ofx, frame->ofy,
                                 world, anchor, NULL);
        kind = TFI_OWNER_WORLD;
    }
    tfi_frame_owner(frame, next_prim(), key, kind, has_anchor, anchor[0], anchor[1]);
}

static int is_ui_stage(uint32_t stage) {
    return stage == 0x8004FB54u ||   /* drawScreenFade */
           stage == 0x8004E3ECu ||   /* drawHudIfShown */
           stage == 0x8004F5A4u ||   /* drawPauseMenu */
           stage == 0x8004E244u;     /* drawLetterboxOverlay */
}

static void mark_static(uint32_t stage) {
    TfiFrame *frame = building();
    if (!frame) return;
    tfi_frame_owner(frame, next_prim(), 0xFF00000000000000ull | stage,
                    is_ui_stage(stage) ? TFI_OWNER_UI : TFI_OWNER_STATIC, 0, 0, 0);
}

/* Top-down map areas run the INFO2 overlay engine (Tombi-Decomp
 * docs/CIVILIZACION.md): AREA05 s0/s2, AREA08 s0/s2, AREA19 s2 and the
 * AREA11/16/17/18 s0 sections. topdownRefreshMap / topdownMapObjHandler place
 * the map layers from the 2D camera, SCREEN_ORIGIN_X (scratchpad 0x176) and
 * scratchpad 0x17A. The area word is section << 16 | area. */
static int is_topdown_area(uint32_t game) {
    switch (game) {
    case 0x00005u: case 0x20005u: case 0x00008u: case 0x20008u: case 0x20013u:
    case 0x0000Bu: case 0x00010u: case 0x00011u: case 0x00012u:
        return 1;
    default:
        return 0;
    }
}

static void on_world_object(CPUState *cpu, uint32_t address) {
    (void)address; mark_object(cpu, cpu->gpr[4], ANCHOR_WORLD);
}
static void on_screen_object(CPUState *cpu, uint32_t address) {
    (void)address; mark_object(cpu, cpu->gpr[4], ANCHOR_SCREEN);
}
static void on_plain_object(CPUState *cpu, uint32_t address) {
    (void)address; mark_object(cpu, cpu->gpr[4], ANCHOR_NONE);
}
static int is_topdown_area(uint32_t game);
/* topdownDrawObjectSprite (INFO2 overlay, USA 0x800EB490) draws the top-down
 * areas' villagers and objects, topdownDrawRotatedSprite (USA 0x800EAA5C) the
 * player (Tombi-Decomp src/i0nfo2/). Both RTPS the TObj's world position
 * through VIEW_CAMERA and add the cel's offsets. Other overlays occupy the
 * same addresses in other areas, so the hook only acts in a top-down map. */
static void on_topdown_object(CPUState *cpu, uint32_t address) {
    (void)address;
    if (!is_topdown_area(psx_mod_read_word(GAME_AREA_SECTION))) return;
    TfiFrame *frame = building();
    const uint32_t object = cpu->gpr[4];
    if (!frame || !object) return;
    if (!s_camera_valid) capture_camera(frame, cpu);
    /* The drawer is about to RTPS (a, y, b) through VIEW_CAMERA with the
     * GTE's current H/OFX/OFY, and every vertex is that point plus the cel's
     * offsets. Project here, with the values it will use, rather than with
     * the frame's scene-start camera: the top-down engine moves the view
     * after the scene starts. */
    TfiView view;
    read_view(&view, SP_VIEW_CAMERA);
    const double h = (double)(cpu->gte_ctrl[26] & 0xFFFFu);
    const double ofx = (double)(int32_t)cpu->gte_ctrl[24] / 65536.0;
    const double ofy = (double)(int32_t)cpu->gte_ctrl[25] / 65536.0;
    const double world[3] = {
        (int16_t)psx_mod_read_half(object + 0x12),
        (int16_t)psx_mod_read_half(object + 0x16),
        (int16_t)psx_mod_read_half(object + 0x1A),
    };
    double screen[2] = { 0, 0 };
    const int ok = tfi_project(&view, h, ofx, ofy, world, screen, NULL);
    atomic_fetch_add(ok ? &st_td_anchor_ok : &st_td_anchor_fail, 1);
    const uint32_t *gen = gen_slot(object);
    const uint64_t key = (uint64_t)phys(object) |
        ((uint64_t)(gen ? *gen & 0xFFFFu : 0xFFFFu) << 32) |
        ((uint64_t)psx_mod_read_byte(object + 2) << 48) |
        ((uint64_t)psx_mod_read_byte(object + 3) << 56);
    tfi_frame_owner(frame, next_prim(), key, TFI_OWNER_SCREEN, ok, screen[0], screen[1]);
}

static void on_static_stage(CPUState *cpu, uint32_t address) {
    (void)cpu; mark_static(address);
}

static void on_scene_start(CPUState *cpu, uint32_t address) {
    TfiFrame *frame = building();
    if (!frame) return;
    capture_camera(frame, cpu);
    mark_static(address);
}

static void on_area_models(CPUState *cpu, uint32_t address) {
    TfiFrame *frame = building();
    (void)address;
    if (!frame) return;
    if (!s_camera_valid) capture_camera(frame, cpu);
    /* World geometry of the current area: one owner, models by face list. */
    tfi_frame_owner(frame, next_prim(), 0xFE00000000000000ull | psx_mod_read_word(GAME_AREA_SECTION),
                    TFI_OWNER_OBJECT, 0, 0, 0);
}

/* drawModel(f, ot, ...), drawModelVtx(f, ot, ...), drawModelUnlit(f, ot): the
 * GTE already holds the transform the game will project these faces with. */
static void on_model(CPUState *cpu, uint32_t address) {
    TfiFrame *frame = building();
    (void)address;
    if (!frame) return;
    TfiView view;
    tfi_view_from_gte(&view, cpu->gte_ctrl);
    const uint32_t ot = phys(psx_mod_read_word(SP_CURRENT_OT));
    const int32_t ot_base = (int32_t)(phys(cpu->gpr[5]) - ot) / 4;
    const double zsf3 = (double)(int16_t)cpu->gte_ctrl[29];
    const double zsf4 = (double)(int16_t)cpu->gte_ctrl[30];
    tfi_frame_model(frame, next_prim(), phys(cpu->gpr[4]), &view, ot_base, zsf3, zsf4);
}

static void on_free_object(CPUState *cpu, uint32_t address) {
    (void)address;
    uint32_t *gen = gen_slot(cpu->gpr[4]);
    if (gen) ++*gen;
}

/* ---- Capture at the game's flip ---- */

static void read_drawenv(TfiEnv *env, uint32_t a) {
    const int x = (int16_t)psx_mod_read_half(a), y = (int16_t)psx_mod_read_half(a + 2);
    const int w = (int16_t)psx_mod_read_half(a + 4), h = (int16_t)psx_mod_read_half(a + 6);
    env->clip_x0 = x; env->clip_y0 = y;
    env->clip_x1 = x + (w > 0 ? w : 1) - 1;
    env->clip_y1 = y + (h > 0 ? h : 1) - 1;
    if (env->clip_x1 > 1023) env->clip_x1 = 1023;
    if (env->clip_y1 > 511) env->clip_y1 = 511;
    env->ofs_x = (int16_t)psx_mod_read_half(a + 8);
    env->ofs_y = (int16_t)psx_mod_read_half(a + 10);
    const int tx = (int16_t)psx_mod_read_half(a + 12), ty = (int16_t)psx_mod_read_half(a + 14);
    const int tw = (int16_t)psx_mod_read_half(a + 16), th = (int16_t)psx_mod_read_half(a + 18);
    uint32_t e2 = 0;
    if (tw > 0 && th > 0)
        e2 = (((uint32_t)~(tw - 1) & 0xFFu) >> 3) | ((((uint32_t)~(th - 1) & 0xFFu) >> 3) << 5) |
             ((((uint32_t)tx & 0xFFu) >> 3) << 10) | ((((uint32_t)ty & 0xFFu) >> 3) << 15);
    env->e2 = e2;
    const uint32_t tpage = psx_mod_read_half(a + 20);
    const uint32_t dtd = psx_mod_read_byte(a + 22), dfe = psx_mod_read_byte(a + 23);
    env->e1 = (tpage & 0x1FFu) | (dtd ? 0x200u : 0) | (dfe ? 0x400u : 0);
    env->isbg = psx_mod_read_byte(a + 24) != 0;
    env->bg = psx_mod_read_byte(a + 25) | ((uint32_t)psx_mod_read_byte(a + 26) << 8) |
              ((uint32_t)psx_mod_read_byte(a + 27) << 16);
}

static void on_snapshot(void *user, uint64_t version);

static int acquire_slot(void) {
    for (int i = 0; i < SLOTS; ++i) {
        int expected = SLOT_FREE;
        if (atomic_compare_exchange_strong(&s_slots[i].state, &expected, SLOT_BUILDING))
            return i;
    }
    return -1;
}

static void begin_next_frame(void) {
    s_camera_valid = 0;
    s_building = acquire_slot();
    if (s_building < 0) atomic_fetch_add(&st_dropped, 1);
    if (s_building >= 0) tfi_frame_begin(s_slots[s_building].frame, s_seq);
    ++s_seq;
}

static void on_flip(CPUState *cpu, uint32_t address) {
    (void)address;
    if (!s_enabled) return;
    TfiFrame *frame = building();
    const int slot = s_building;
    if (frame) {
        const uint32_t fbi = psx_mod_read_half(SP_FRAME_BUFFER_INDEX) & 1u;
        const uint32_t ot = psx_mod_read_word(SP_CURRENT_OT);
        if (frame->refuse) atomic_fetch_add(&st_ref_marker, 1);
        if (phys(ot) != phys(OT_FRAMEBUFFER + fbi * OT_STRIDE)) {
            atomic_fetch_add(&st_ref_ot, 1);
            frame->refuse = 1;
        }
        if (!s_camera_valid) capture_camera(frame, cpu);
        frame->scene = psx_mod_read_word(GAME_AREA_SECTION);
        frame->topdown = is_topdown_area(frame->scene);
        if (frame->topdown) {
            frame->cam2d[0] = (int16_t)psx_mod_read_half(SP_CAMERA_2D_X);
            frame->cam2d[1] = (int16_t)psx_mod_read_half(SP_CAMERA_2D_Y);
        }
        s_diag_check_map = frame->topdown;
        /* DrawOTag(this OT) runs under the other buffer's DRAWENV. */
        read_drawenv(&frame->env, OT_FRAMEBUFFER + (fbi ^ 1u) * OT_STRIDE + OT_DRAWENV);
        gpu_ws_presentation_layout(frame->env.clip_x0,
            frame->env.clip_x1 - frame->env.clip_x0 + 1, &frame->wide);
        const uint32_t ot_phys = phys(ot);
        uint32_t addr = phys(ot + (TFI_OT_ENTRIES - 1) * 4u);
        uint16_t bucket = TFI_OT_ENTRIES - 1;
        uint32_t words[256];
        for (unsigned guard = 0; !frame->refuse && guard < TFI_MAX_PACKETS + TFI_OT_ENTRIES + 8; ++guard) {
            const uint32_t tag = psx_mod_read_word(0x80000000u | addr);
            const unsigned len = tag >> 24;
            if (addr >= ot_phys && addr < ot_phys + TFI_OT_ENTRIES * 4u)
                bucket = (uint16_t)((addr - ot_phys) / 4u);
            if (len) {
                for (unsigned i = 0; i < len && i < 256; ++i)
                    words[i] = psx_mod_read_word(0x80000000u | (addr + 4u + i * 4u));
                const uint32_t first_word = frame->nwords;
                if (!tfi_frame_packet(frame, addr, bucket, words, (uint16_t)len)) break;
                if (frame->wide.active) {
                    for (unsigned i = 0; i < len; ++i)
                        gpu_ws_presentation_primitive(addr + 4u + i * 4u,
                            words + i, len - i, &frame->wide_words[first_word + i]);
                }
            }
            const uint32_t next = tag & 0xFFFFFFu;
            if (next == 0xFFFFFFu) break;
            addr = next;
        }
        const uint32_t lo = phys(PRIM_BUFFER + fbi * PRIM_BUFFER_STRIDE);
        /* A refused record could never pair; do not spend a snapshot. */
        atomic_fetch_add(&st_flips, 1);
        if (s_diag_check_map) {
            /* Diagnostic: the 256-wide map layer 0 sprite should sit at the
             * decomp's fine offset for the camera read above. */
            const int cx = (int)frame->cam2d[0], cy = (int)frame->cam2d[1];
            int fx = 0x1F - ((cx + 0xA0) & 0x1F); if (fx > 0) fx -= 0x20;
            int fy = 0x1F - ((cy - 0xF0) & 0x1F); if (fy > 0) fy -= 0x20;
            for (uint32_t i = 0; i < frame->npackets; ++i) {
                const uint32_t *w = frame->words + frame->packets[i].word;
                for (unsigned k = 0; k + 3 < frame->packets[i].nwords; ++k) {
                    if ((w[k] >> 24) == 0x65 && (w[k + 3] & 0xFFFFu) == 256 && (w[k + 3] >> 16) == 256) {
                        const int x = ((int32_t)(w[k + 1] << 21)) >> 21;
                        const int y = ((int32_t)(w[k + 1] << 5)) >> 21;
                        if (x == fx && y == fy) atomic_fetch_add(&st_map_match, 1);
                        else {
                            atomic_fetch_add(&st_map_mismatch, 1);
                            atomic_store(&st_map_last, (uint64_t)(uint16_t)(int16_t)(x - fx) |
                                         ((uint64_t)(uint16_t)(int16_t)(y - fy) << 16));
                        }
                        k = frame->packets[i].nwords;
                    }
                }
            }
        }
        const int refused_before_seal = frame->refuse;
        if (!tfi_frame_seal(frame, lo, lo + PRIM_BUFFER_STRIDE)) {
            if (!refused_before_seal) atomic_fetch_add(&st_ref_seal, 1);
            if (frame->refuse_packet >= 0) {
                const TfiPacket *bad = &frame->packets[frame->refuse_packet];
                char *o = s_bad_text;
                size_t left = sizeof s_bad_text;
                int k = snprintf(o, left, "addr=%08X bucket=%u n=%u:", bad->addr,
                                 (unsigned)bad->bucket, (unsigned)bad->nwords);
                for (unsigned i = 0; k > 0 && (size_t)k < left && i < bad->nwords && i < 16; ++i) {
                    o += k; left -= (size_t)k;
                    k = snprintf(o, left, " %08X", frame->words[bad->word + i]);
                }
            }
            atomic_fetch_add(&st_refused_records, 1);
        }
        /* A refused record still goes through the render thread in order: it
         * becomes the newest ready record and tfi_pair_ok rejects it, so the
         * native image shows alone. Dropping it here instead left the
         * previous pair as "newest", and that older pair kept being drawn
         * between newer native frames (visible flicker when the text box
         * refuses records). */
        atomic_store(&s_slots[slot].state, SLOT_SUBMITTED);
        if (!psx_presentation_gpu_snapshot_async(on_snapshot, &s_slots[slot]))
            atomic_store(&s_slots[slot].state, SLOT_FREE);
    }
    begin_next_frame();
}

/* ---- Render thread ---- */

static void prune(void) {
    /* Keep the three newest ready records plus the latched pair. */
    for (;;) {
        int ready = 0, oldest = -1;
        for (int i = 0; i < SLOTS; ++i) {
            if (atomic_load(&s_slots[i].state) != SLOT_READY) continue;
            ++ready;
            if (s_slots[i].pinned) continue;
            if (oldest < 0 || s_slots[i].frame->seq < s_slots[oldest].frame->seq) oldest = i;
        }
        if (ready <= 3 || oldest < 0) return;
        psx_presentation_gpu_release(s_slots[oldest].version);
        s_slots[oldest].version = 0;
        atomic_store(&s_slots[oldest].state, SLOT_FREE);
    }
}

static void on_snapshot(void *user, uint64_t version) {
    Slot *slot = (Slot *)user;
    atomic_store(&st_last_snap_seq, slot->frame->seq);
    if (!version) { atomic_fetch_add(&st_snap_fail, 1); atomic_store(&slot->state, SLOT_FREE); return; }
    atomic_fetch_add(&st_snap_ok, 1);
    slot->version = version;
    slot->pinned = 0;
    atomic_store(&slot->state, SLOT_READY);
    prune();
}

static void unlatch(void) {
    if (s_latch_old >= 0) s_slots[s_latch_old].pinned = 0;
    if (s_latch_new >= 0) s_slots[s_latch_new].pinned = 0;
    s_latch_old = s_latch_new = -1;
}

/* Native present boundary: remember which completed pair surrounds the image
 * now on display. Always keeps the native image (returns 0). */
static int on_present(void *user, int x, int y, int w, int h, int repeated, int crop[4]) {
    (void)user; (void)repeated; (void)crop;
    unlatch();
    /* The image on display is the frame before the newest completed one
     * (FlipFrame captures frame j+1 before frame j reaches the screen). If
     * the newest record is the one on display, its successor is not ready:
     * keep the native image alone. */
    int best_old = -1, best_new = -1;
    for (int i = 0; i < SLOTS; ++i) {
        if (atomic_load(&s_slots[i].state) != SLOT_READY) continue;
        if (best_new < 0 || s_slots[i].frame->seq > s_slots[best_new].frame->seq) best_new = i;
    }
    for (int i = 0; best_new >= 0 && i < SLOTS; ++i) {
        if (i == best_new || atomic_load(&s_slots[i].state) != SLOT_READY) continue;
        const TfiFrame *frame = s_slots[i].frame;
        const int output_width = frame->wide.active ? frame->wide.width :
            frame->env.clip_x1 - frame->env.clip_x0 + 1;
        /* Scanout may crop the bottom of a taller draw band (224 from 240).
         * The private target keeps the band; presentation samples its crop. */
        if (output_width == w && h > 0 && frame->env.clip_y1 - frame->env.clip_y0 + 1 >= h &&
            tfi_pair_ok(frame, s_slots[best_new].frame, x, y)) best_old = i;
    }
    atomic_fetch_add(&st_present, 1);
    /* Full-rate only. The in-between after native j shows content from j+1;
     * that is right only when j+1 is the next native image. When the game
     * holds an image for several VBlanks (FMVs at 15 fps, 30 fps areas) the
     * next present repeats j, and the in-between would flash j+1 between
     * repeats of j. Require a new record on this present and the previous
     * one; otherwise show the native image alone. */
    {
        static uint64_t gate_prev_newest;
        static int gate_prev_advanced;
        const uint64_t newest_any = best_new >= 0 ? s_slots[best_new].frame->seq : 0;
        const int advanced = newest_any && newest_any == gate_prev_newest + 1;
        const int full_rate = advanced && gate_prev_advanced;
        gate_prev_advanced = advanced;
        gate_prev_newest = newest_any;
        if (!full_rate) {
            if (best_old >= 0) atomic_fetch_add(&st_rate_gated, 1);
            best_old = -1;
        }
    }
    if (best_old >= 0 && best_new >= 0) {
        atomic_fetch_add(&st_latched, 1);
        const uint64_t last = atomic_load(&st_last_snap_seq);
        const uint64_t newest = s_slots[best_new].frame->seq;
        if (last > newest) {
            atomic_fetch_add(&st_stale, 1);
            if (last - newest > atomic_load(&st_stale_max)) atomic_store(&st_stale_max, last - newest);
        }
        static uint64_t prev_newest;
        if (newest == prev_newest) atomic_fetch_add(&st_reused, 1);
        prev_newest = newest;
    } else {
        atomic_fetch_add(&st_unlatched, 1);
    }
    if (best_old >= 0 && best_new >= 0) {
        s_latch_old = best_old; s_latch_new = best_new;
        s_slots[best_old].pinned = s_slots[best_new].pinned = 1;
        s_latch_x = x; s_latch_y = y;
    }
    return 0;
}

static uint64_t on_prepare(void *user, double alpha) {
    (void)user;
    if (s_latch_old < 0 || s_latch_new < 0 || !s_out.triangles) return 0;
    const Slot *older = &s_slots[s_latch_old], *newer = &s_slots[s_latch_new];
    if (atomic_load(&older->state) != SLOT_READY || atomic_load(&newer->state) != SLOT_READY)
        return 0;
    TfiBuildParams params;
    memset(&params, 0, sizeof params);
    params.texture_version = newer->version;
    params.display_x = s_latch_x;
    params.display_y = s_latch_y;
    const int filter = gr_texture_filter();
    /* Integer packets are "untracked" for the native path: stable filtering
     * (2) falls back to point sampling there, so it does here. */
    params.filter = (uint8_t)(filter == 2 ? 0 : (filter < 0 ? 0 : filter > 3 ? 0 : filter));
    params.max_step = 48.0;
    params.basis31 = gl_renderer_accurate_blending() ? 0 : 1;
    const double f = tfi_blend_from_alpha(alpha);
    const uint64_t t0 = diag_now_ns();
    if (!tfi_build(older->frame, newer->frame, f, &params, &s_out)) {
        ++s_refused; atomic_fetch_add(&st_build_refused, 1); return 0;
    }
    const uint64_t t1 = diag_now_ns();
    atomic_fetch_add(&st_built, 1);
    const int rendered = psx_presentation_gpu_render(s_out.triangles, s_out.triangle_count,
                                                     s_out.materials, s_out.material_count);
    const uint64_t t2 = diag_now_ns();
    atomic_fetch_add(&st_build_ns, t1 - t0);
    atomic_fetch_add(&st_render_ns, t2 - t1);
    if (t2 - t0 > atomic_load(&st_prepare_max_ns)) atomic_store(&st_prepare_max_ns, t2 - t0);
    if (t1 - t0 > atomic_load(&st_build_max_ns)) atomic_store(&st_build_max_ns, t1 - t0);
    if (t2 - t1 > atomic_load(&st_render_max_ns)) atomic_store(&st_render_max_ns, t2 - t1);
    if (t2 - t0 > 2000000) atomic_fetch_add(&st_slow2, 1);
    if (t2 - t0 > 4000000) atomic_fetch_add(&st_slow4, 1);
    atomic_store(&st_last_tris, s_out.triangle_count);
    atomic_store(&st_last_motion, (uint64_t)s_out.lerp | ((uint64_t)s_out.anchored << 16) |
                 ((uint64_t)s_out.reprojected << 32) | ((uint64_t)s_out.still << 48));
    atomic_store(&st_last_camera, s_out.camera);
    {
        /* Shared-vertex splits: owner key kind + motion of both sides. */
        const TfiFrame *nf = newer->frame;
        int n = snprintf(s_split_text, sizeof s_split_text, "splits=%u", s_out.splits);
        for (uint32_t i = 0; i < s_out.splits && i < 8 && n > 0 && n < (int)sizeof s_split_text - 80; ++i) {
            const int32_t *sa = s_out.split_at[i];
            const uint32_t oa = (uint32_t)sa[2];
            n += snprintf(s_split_text + n, sizeof s_split_text - (size_t)n,
                " (%d,%d) owner %u kind %d dist %.2f", sa[0], sa[1], oa,
                oa < nf->nowners ? nf->owners[oa].kind : -1, sa[3] / 100.0);
        }
    }
    {
        /* Diagnostic listing of textured primitives in this in-between. */
        const TfiFrame *nf = newer->frame;
        char *o = s_pkt_text;
        size_t left = sizeof s_pkt_text;
        for (uint32_t i = 0; i < nf->npackets && left > 40; ++i) {
            const TfiPacket *p = &nf->packets[i];
            const uint32_t *w = nf->words + p->word;
            unsigned k = 0;
            while (k < p->nwords && (w[k] >> 24) >= 0xE0) ++k;   /* skip DR_MODE words */
            if (k + 2 >= p->nwords) continue;
            const uint32_t op = w[k] >> 24;
            if (!((op >= 0x24 && op < 0x30) || (op >= 0x64 && op < 0x68))) continue;
            const int x = ((int32_t)(w[k + 1] << 21)) >> 21, y = ((int32_t)(w[k + 1] << 5)) >> 21;
            const int n = snprintf(o, left, "%02X,%04X,%d,%d,k%u,m%u;", op, (unsigned)(w[k + 2] >> 16),
                                   x, y, (unsigned)nf->owners[p->owner].kind, (unsigned)s_packet_motion[i]);
            if (n <= 0 || (size_t)n >= left) break;
            o += n; left -= (size_t)n;
        }
    }
    if (older->frame->topdown && newer->frame->topdown) {
        const double ddx = newer->frame->cam2d[0] - older->frame->cam2d[0];
        const double ddy = newer->frame->cam2d[1] - older->frame->cam2d[1];
        atomic_fetch_add(&st_cam_samples, 1);
        if (ddx != 0 || ddy != 0) atomic_fetch_add(&st_cam_moving, 1);
        atomic_store(&st_cam_last, ((uint64_t)(uint16_t)(int16_t)ddx) |
                     ((uint64_t)(uint16_t)(int16_t)ddy << 16) |
                     ((uint64_t)(uint16_t)(int)(f * 1000.0) << 32));
    }
    {
        uint32_t slow = 0;
        for (uint32_t i = 0; i < s_out.triangle_count; ++i) {
            const PsxPresentationMaterial *m = &s_out.materials[s_out.triangles[i].resource];
            if (m->semi >= 0 || (m->flags & PSX_PRESENTATION_MASK_CHECK)) ++slow;
        }
        atomic_store(&st_last_slow, slow);
    }
    if (!rendered) {
        ++s_refused;
        return 0;
    }
    ++s_built;
    return psx_presentation_gpu_output_version();
}

/* ---- Lifecycle ---- */

static int allocate(void) {
    if (s_out.triangles) return 1;
    for (int i = 0; i < SLOTS; ++i) {
        if (!s_slots[i].frame) s_slots[i].frame = (TfiFrame *)calloc(1, sizeof(TfiFrame));
        if (!s_slots[i].frame) return 0;
    }
    s_out.triangle_cap = TFI_MAX_TRIANGLES;
    s_out.material_cap = TFI_MAX_TRIANGLES;
    s_out.packet_motion = s_packet_motion;
    s_out.triangles = (PsxPresentationTriangle *)calloc(s_out.triangle_cap, sizeof *s_out.triangles);
    s_out.materials = (PsxPresentationMaterial *)calloc(s_out.material_cap, sizeof *s_out.materials);
    if (!s_out.triangles || !s_out.materials) {
        free(s_out.triangles); free(s_out.materials);
        s_out.triangles = NULL; s_out.materials = NULL;
        return 0;
    }
    return 1;
}

static void tomba_frame_interp_deactivate(void) {
    if (!s_enabled) return;
    s_enabled = 0;
    psx_presentation_gpu_set_wide_display_rate(0);
    psx_presentation_gpu_set_native_display_rate(0);
    psx_presentation_gpu_set_display_rate(NULL);
    psx_presentation_gpu_set_provider(NULL, NULL);
    unlatch();
    for (int i = 0; i < SLOTS; ++i) {
        if (atomic_load(&s_slots[i].state) == SLOT_READY && s_slots[i].version)
            psx_presentation_gpu_release(s_slots[i].version);
        s_slots[i].version = 0;
        s_slots[i].pinned = 0;
        atomic_store(&s_slots[i].state, SLOT_FREE);
    }
    s_building = -1;
}

static void tomba_frame_interp_activate(void) {
    if (!allocate()) {
        fprintf(stderr, "tomba: frame interpolation could not allocate its records\n");
        return;
    }
    memset(s_gen, 0, sizeof s_gen);
    s_enabled = 1;
    s_building = -1;
    psx_presentation_gpu_set_provider(on_present, NULL);
    psx_presentation_gpu_set_display_rate(on_prepare);
    psx_presentation_gpu_set_native_display_rate(1);
    psx_presentation_gpu_set_wide_display_rate(1);
    char value[32];
    int fps = 0;
    if (psx_mod_option_value(PKG, FEATURE, "frame-rate", value, sizeof value)) {
        const int selected = frame_rate_value(value);
        if (selected >= 0) fps = selected;
    }
    (void)psx_presentation_gpu_set_target_fps(fps);
    begin_next_frame();
    fprintf(stdout, "tomba: display-rate frame interpolation active "
                    "(OpenGL, render + present threads, target %s)\n",
                    fps ? value : "display refresh rate");
}

static void tomba_frame_interp_restore(void) {
    /* A restored state is a different timeline: break the sequence so no
     * pair spans the load, and restart the record being built. */
    if (!s_enabled) return;
    s_seq += 2;
    memset(s_gen, 0, sizeof s_gen);
    if (s_building >= 0) {
        atomic_store(&s_slots[s_building].state, SLOT_FREE);
        s_building = -1;
    }
    begin_next_frame();
}

/* Producer entry points (SCUS-94236). Every address is listed in game.toml
 * [recompiler] mod_function_entry_funcs. */
typedef struct Hook { uint32_t address; PSXModFunctionEntryCallback callback; } Hook;
static const Hook k_hooks[] = {
    { FLIP_FRAME, on_flip },
    { 0x80046264u, on_scene_start },   /* drawGameplayScene */
    /* Stage barriers: an unobserved drawer at a stage start stays still. */
    { 0x8004637Cu, on_static_stage },  /* drawPlayer */
    { 0x80046CDCu, on_static_stage },  /* drawCategory1Objects */
    { 0x8004AD8Cu, on_static_stage },  /* drawCategory2Objects */
    { 0x8004AFACu, on_static_stage },  /* drawCategory3Objects */
    { 0x8004D0C0u, on_static_stage },  /* drawCategory4Objects */
    { 0x8004CFE0u, on_static_stage },  /* drawCategory5Objects */
    { 0x8004DC34u, on_static_stage },  /* drawCategory8Objects */
    { 0x8004DD14u, on_static_stage },  /* drawCategory7Objects */
    { 0x8004FB54u, on_static_stage },  /* drawScreenFade */
    { 0x8004E3ECu, on_static_stage },  /* drawHudIfShown */
    { 0x8004F5A4u, on_static_stage },  /* drawPauseMenu (after category 7) */
    { 0x8004E244u, on_static_stage },  /* drawLetterboxOverlay (category 7) */
    { 0x8004DB3Cu, on_area_models },   /* drawAreaModelList */
    /* Object producers (a0 = TObj). */
    { 0x80045D0Cu, on_plain_object },  /* getObjectRenderKind (cat3/drawObject) */
    { 0x80045EFCu, on_plain_object },  /* drawObject */
    { 0x80046428u, on_world_object },  /* drawPlayerSpriteDefault */
    { 0x80046EC0u, on_world_object },  /* drawWeaponObject */
    { 0x800487A4u, on_world_object },  /* drawObjectSprite */
    { 0x80048BF0u, on_world_object },  /* drawObjectSpriteScaled */
    { 0x80049134u, on_world_object },  /* drawObjectSpriteRotated */
    { 0x80049994u, on_world_object },  /* drawObjectSpriteRotScaled */
    { 0x8004AA70u, on_world_object },  /* drawObjectSpriteQuad */
    { 0x8004A6A0u, on_world_object },  /* drawObjectSprtTinted */
    { 0x8004A300u, on_world_object },  /* drawObjectSprtWithMode */
    { 0x80047FC8u, on_world_object },  /* drawObjectSpritePartsRotated3D */
    { 0x8004B450u, on_world_object },  /* drawObjectMultiPartSprite3D */
    { 0x8004CC84u, on_world_object },  /* drawObjectSpriteScaled3D */
    { 0x8004DFA0u, on_screen_object }, /* drawScreenSpriteObject */
    { 0x800EB490u, on_topdown_object }, /* topdownDrawObjectSprite (INFO2 overlay) */
    { 0x800EAA5Cu, on_topdown_object }, /* topdownDrawRotatedSprite: the player (INFO2) */
    { 0x8004BAF0u, on_plain_object },  /* drawObjectSpriteParts */
    { 0x8004BDE4u, on_plain_object },  /* drawMessageBox */
    { 0x8004C1E4u, on_plain_object },  /* drawMessageBoxFrame */
    { 0x8004D1A0u, on_plain_object },  /* drawObjectModelNoRot */
    { 0x8004D2A8u, on_plain_object },  /* drawObjectModelRotated */
    { 0x8004D448u, on_plain_object },  /* drawObjectModelRotatedVtx */
    { 0x8004D5F0u, on_plain_object },  /* drawObjectModelRotScaled */
    { 0x8004D7E0u, on_plain_object },  /* drawObjectModelCameraFixed */
    { 0x8004D91Cu, on_plain_object },  /* drawObjectModelOwnMatrix */
    { 0x8004DA28u, on_plain_object },  /* drawObjectModelOwnMatrixVtx */
    /* Model drawers (a0 = face list, a1 = OT slot). */
    { 0x80026694u, on_model },         /* drawModel */
    { 0x80026E48u, on_model },         /* drawModelVtx */
    { 0x80027600u, on_model },         /* drawModelUnlit */
    /* Object lifetimes. */
    { 0x800186E0u, on_free_object },   /* freeObjectLayer1 */
    { 0x8001872Cu, on_free_object },   /* freeObjectLayer2 */
    { 0x8001887Cu, on_free_object },   /* freeObjectLayer5 */
    { 0x800188D0u, on_free_object },   /* freeObjectLayer7 */
    { 0x80018828u, on_free_object },   /* freeObjectLayer8 */
    { 0x80018954u, on_free_object },   /* freeObjectByLayer */
};

PSX_MOD_CONSTRUCTOR(tomba_register_frame_interp_plugin) {
    (void)psx_mod_register_activation_plugin(PLUGIN, tomba_frame_interp_activate);
    (void)psx_mod_register_session_reset_plugin(PLUGIN, tomba_frame_interp_deactivate);
    (void)psx_mod_register_savestate_plugin(PLUGIN, tomba_frame_interp_restore);
    (void)psx_mod_register_option_changed_plugin(PLUGIN, frame_rate_changed);
    (void)psx_mod_register_command("tomba_fi_stats", stats_command);
    for (size_t i = 0; i < sizeof k_hooks / sizeof k_hooks[0]; ++i)
        (void)psx_mod_register_function_entry_plugin(PLUGIN, k_hooks[i].address,
                                                     k_hooks[i].callback);
}
