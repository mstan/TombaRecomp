/* In-game timer: the game's own play time, shown as H:MM:SS in the AP font.
 *
 * SCUS-94236 keeps the play time the save screen shows in GAME.totalTimePlayed
 * (GAME 0x8009BCC8 + 0x08), a u32 the gameplay tick adds 1 to per vblank
 * (60 per second on the USA disc; Tombi-Decomp docs/SAVE_FORMAT.md,
 * src/gameplayMainHandler.c, src/areaMode6Handler.c). A new game starts it at
 * 0 and saves carry it, so it is the in-game time, with seconds derived from
 * the same counter. It does not run in menus, loads or FMVs, as in the game.
 * It stops for good on the frame the CLEAR! and its "50000" appear after the
 * final evil pig (The Real Evil Pig, AREA14 section 7) and shows that final
 * time through the ending.
 *
 * Shown only while the game's state dispatcher (gameStateDispatcher
 * 0x8001A954, every frame from gameMainTask) runs gameplay: at its entry the
 * running task (scratchpad 0x1F8001D4) is the main task and +0x4A is its
 * state (0 intro / title, 1 gameplay, 2 ending, 3 game over; the USA code
 * reads the same offset, Tombi-Decomp src/gameStateDispatcher.c). The
 * scratchpad pointer follows the scheduler, so it is read there, not at
 * vblank, when it names whichever task ran last.
 *
 * Font: the AP counter's own digits. drawHudAP (0x8004E714, a0 = the HUD
 * object) draws digit d with drawSpriteFrame(o, x, y, *o->a24[d]): one raw
 * textured SPRT from the sprite bank at o+0x18 (frame table {u16 count, u16
 * offset}, part = SprFrag: u, v, clut, w, h, dx, dy), on the HUD's texture
 * page 0x15 (VRAM 320, 256, 4 bpp; AddDrawMode(0x15) at the end of drawHudAP).
 * Those texels are decoded from VRAM through each digit's CLUT into a glyph
 * atlas, refreshed while the HUD is drawn; the font has no colon, so one is
 * made of two dots in the digits' fill and outline colours. Until the HUD has
 * been drawn once, a built-in 5x7 font stands in.
 *
 * Drawn by the host HUD layer (OpenGL only) in the black bar beside the 4:3
 * picture, or at the top centre of the picture, at the picture's pixel scale.
 * Every GL state touched is restored. */
#include "mod_plugins.h"
#include "host_overlay.h"
#include "gpu.h"
#include "cpu_state.h"
#include "psx_sdl.h"
#if defined(PSX_SDL3)
#include <SDL3/SDL_opengl.h>
#else
#include <SDL_opengl.h>
#endif

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define PKG     "tomba.enhancement.igt-timer"
#define FEATURE "igt-timer"
#define PLUGIN  "tomba.igt-timer"

#define PLAY_TIME        0x8009BCD0u   /* GAME.totalTimePlayed */
/* Event flags (GAME +0x444, one byte per event, 0xFF = completed). Event
 * 0xA0 is "The Real Evil Pig", the final evil pig, completed on clearing
 * AREA14 section 7 (Tombi-Decomp docs/EVENTS_MAP.md, notes/names.md x014). */
#define REAL_EVIL_PIG_FLAG (0x8009BCC8u + 0x444u + 0xA0u)
#define AREA_SECTION     0x8009BCC8u   /* GAME.selectedArea (u16), +2 selectedSection */
/* The final room's CLEAR!: setEventComplete(0xA0) awards the AP and, through
 * printEventMessage (0x8001ECD8), spawns one digit object per digit of the
 * reward ("50000": layer 3 type 0x22, subtype 1 = completed, timers wb4 = 150
 * and wb6 = 90 from 0x80077720). updateEventCube (0x80031B18, Tombi-Decomp
 * src/updateEventCube.c) counts wb4 down unseen, then draws the digit for
 * wb6 frames (b04 1, step 1, visible = 1): the digits appear with the
 * CLEAR! banner, 151 frames after the event completes. The timer stops on
 * the first frame one of them is drawn: the any% end. */
#define UPDATE_EVENT_CUBE 0x80031B18u
#define MAIN_TASK        0x1F8001D4u
#define STATE_DISPATCHER 0x8001A954u
#define DRAW_HUD_AP      0x8004E714u
#define SEEN_FRAMES      30u           /* hide when the dispatcher has not run for this long */
#define TICKS_PER_S      60u
#define HUD_PAGE_X       320
#define HUD_PAGE_Y       256

enum { POS_LEFT = 0, POS_RIGHT = 1, POS_TOP = 2 };

static _Atomic uint32_t s_ticks;
static _Atomic int s_visible;
static _Atomic int s_position;
/* Diagnostics (tomba_igt command). */
static _Atomic uint32_t s_diag_task, s_diag_states, s_draw_calls, s_draw_shown, s_captures;

/* ---- glyphs ------------------------------------------------------------- */

enum { CELL = 16, NGLYPH = 11, COLON = 10, ATLAS_W = CELL * NGLYPH };
typedef struct GlyphSet {
    uint8_t rgba[CELL * ATLAS_W * 4];      /* 11 cells side by side, 16 x 16 */
    int8_t w[NGLYPH], h[NGLYPH], dx[NGLYPH], dy[NGLYPH], adv[NGLYPH];
} GlyphSet;
/* [0], [1]: captured AP digits (double buffer); [2]: built-in fallback. */
static GlyphSet s_sets[3];
static _Atomic uint32_t s_set_gen;          /* 0 = none captured; set = gen & 1 */

static void put(GlyphSet *g, int glyph, int x, int y, uint32_t rgba) {
    if (x < 0 || y < 0 || x >= CELL || y >= CELL) return;
    uint8_t *p = &g->rgba[(y * ATLAS_W + glyph * CELL + x) * 4];
    p[0] = (uint8_t)rgba; p[1] = (uint8_t)(rgba >> 8); p[2] = (uint8_t)(rgba >> 16); p[3] = (uint8_t)(rgba >> 24);
}

/* A colon of two dots in the digits' style: a 2x2 fill with the outline
 * colour as a drop shadow right and below (the AP digits' shadow), centred on
 * the digits' height, one pixel of space either side. */
static void make_colon(GlyphSet *g, int height, int top, uint32_t fill, uint32_t outline) {
    const int y0 = top + (height - 7) / 2;
    for (int k = 0; k < 2; ++k) {
        const int yy = y0 + k * 4;
        for (int y = 0; y < 3; ++y)
            for (int x = 0; x < 3; ++x)
                put(g, COLON, 1 + x, yy + y, (x < 2 && y < 2) ? fill : outline);
    }
    g->w[COLON] = 4; g->h[COLON] = (int8_t)CELL;
    g->dx[COLON] = 0; g->dy[COLON] = 0; g->adv[COLON] = 5;
}

static const uint8_t k_font5x7[10][7] = {
    { 0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E }, { 0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E },
    { 0x0E, 0x11, 0x01, 0x02, 0x04, 0x08, 0x1F }, { 0x1F, 0x02, 0x04, 0x02, 0x01, 0x11, 0x0E },
    { 0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02 }, { 0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E },
    { 0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E }, { 0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08 },
    { 0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E }, { 0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C },
};

/* Built-in 5x7 digits: yellow with a dark outline, 7 px wide cells. */
static void build_fallback(void) {
    GlyphSet *g = &s_sets[2];
    memset(g, 0, sizeof *g);
    const uint32_t fill = 0xFF40DCFFu, outline = 0xFF201810u;   /* ABGR bytes: r,g,b,a */
    for (int d = 0; d < 10; ++d) {
        for (int y = -1; y <= 7; ++y)
            for (int x = -1; x <= 5; ++x) {
                int on = 0, edge = 0;
                for (int oy = -1; oy <= 1; ++oy)
                    for (int ox = -1; ox <= 1; ++ox) {
                        const int yy = y + oy, xx = x + ox;
                        if (yy >= 0 && yy < 7 && xx >= 0 && xx < 5 && (k_font5x7[d][yy] & (0x10 >> xx)))
                            edge = 1;
                    }
                if (y >= 0 && y < 7 && x >= 0 && x < 5) on = (k_font5x7[d][y] & (0x10 >> x)) != 0;
                if (on) put(g, d, x + 1, y + 1, fill);
                else if (edge) put(g, d, x + 1, y + 1, outline);
            }
        g->w[d] = 7; g->h[d] = 9; g->dx[d] = 0; g->dy[d] = 0; g->adv[d] = 7;
    }
    make_colon(g, 9, 0, fill, outline);
}

static uint32_t rgba_of(uint16_t c) {
    const uint32_t r = (c & 31u) * 255u / 31u, g = ((c >> 5) & 31u) * 255u / 31u,
                   b = ((c >> 10) & 31u) * 255u / 31u;
    return r | (g << 8) | (b << 16) | 0xFF000000u;
}

static int ram_ptr(uint32_t a) { return (a >> 24) == 0x80u && (a & 0x00FFFFFFu) < 0x200000u; }

/* Decode the ten AP digits of HUD object o from VRAM. 0 if anything is off. */
static int capture_digits(uint32_t o, GlyphSet *g) {
    const uint16_t *vram = gpu_get_vram();
    const uint32_t bank = psx_mod_read_word(o + 0x18u), table = psx_mod_read_word(o + 0x24u);
    if (!vram || !ram_ptr(o) || !ram_ptr(bank) || !ram_ptr(table)) return 0;
    memset(g, 0, sizeof *g);
    uint32_t counts[64] = { 0 }, colours[64] = { 0 };
    int ncol = 0, top = 99, bottom = -99, opaque = 0;
    for (int d = 0; d < 10; ++d) {
        const uint32_t frame_ptr = psx_mod_read_word(table + 4u * (uint32_t)d);
        if (!ram_ptr(frame_ptr)) return 0;
        const uint32_t frame = psx_mod_read_half(frame_ptr);
        const int16_t off = (int16_t)psx_mod_read_half(bank + frame * 4u + 2u);
        const uint32_t part = bank + (uint32_t)(int32_t)off;
        if (!ram_ptr(part)) return 0;
        const int u = psx_mod_read_byte(part), v = psx_mod_read_byte(part + 1u);
        const uint16_t clut = psx_mod_read_half(part + 2u);
        const int w = psx_mod_read_byte(part + 0xAu), h = psx_mod_read_byte(part + 0xBu);
        const int dx = (int8_t)psx_mod_read_byte(part + 0xEu), dy = (int8_t)psx_mod_read_byte(part + 0xFu);
        if (w < 1 || h < 1 || w > CELL || h > CELL) return 0;
        const int cx = (clut & 0x3F) * 16, cy = (clut >> 6) & 0x1FF;
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                const int tu = u + x, tv = v + y;
                if (tu > 255 || tv > 255) continue;
                const uint16_t word = vram[(HUD_PAGE_Y + tv) * 1024 + HUD_PAGE_X + tu / 4];
                const int index = (word >> ((tu & 3) * 4)) & 15;
                const uint16_t c = vram[cy * 1024 + cx + index];
                if (!c) continue;                        /* texel 0: transparent */
                const uint32_t rgba = rgba_of(c);
                put(g, d, x, y, rgba);
                ++opaque;
                int k = 0;
                while (k < ncol && colours[k] != rgba) ++k;
                if (k == ncol && ncol < 64) colours[ncol++] = rgba;
                if (k < 64) ++counts[k];
            }
        g->w[d] = (int8_t)w; g->h[d] = (int8_t)h; g->dx[d] = (int8_t)dx; g->dy[d] = (int8_t)dy;
        g->adv[d] = 8;                                   /* drawHudAP: digits 8 px apart */
        if (dy < top) top = dy;
        if (dy + h > bottom) bottom = dy + h;
    }
    if (opaque < 20 || ncol == 0) return 0;              /* VRAM not holding the HUD yet */
    /* Colon colours: the commonest opaque colour fills, the darkest outlines. */
    int fill = 0, dark = 0;
    for (int k = 1; k < ncol; ++k) {
        if (counts[k] > counts[fill]) fill = k;
        const uint32_t a = colours[k], b = colours[dark];
        if ((a & 255) + ((a >> 8) & 255) + ((a >> 16) & 255) <
            (b & 255) + ((b >> 8) & 255) + ((b >> 16) & 255)) dark = k;
    }
    for (int d = 0; d < 10; ++d) g->dy[d] = (int8_t)(g->dy[d] - top);
    make_colon(g, bottom - top, 0, colours[fill], colours[dark]);
    return 1;
}

/* ---- guest state (emulation thread) ------------------------------------ */

static _Atomic uint32_t s_state1 = 0xFFFFu, s_unseen = 0xFFFFu;
static uint32_t s_hud_object, s_capture_wait;

static void on_state_dispatcher(struct CPUState *cpu, uint32_t address) {
    (void)cpu; (void)address;
    const uint32_t task = psx_mod_read_word(MAIN_TASK);
    atomic_store(&s_diag_task, task);
    if ((task >> 24) != 0x80u) return;
    const uint32_t state1 = psx_mod_read_half(task + 0x4Au);
    atomic_store(&s_diag_states, psx_mod_read_half(task + 0x48u) | (state1 << 16));
    atomic_store(&s_state1, state1);
    atomic_store(&s_unseen, 0);
}

static void on_draw_hud_ap(struct CPUState *cpu, uint32_t address) {
    (void)address;
    s_hud_object = cpu->gpr[4];
}

static void refresh_glyphs(void) {
    if (!s_hud_object || s_capture_wait) { if (s_capture_wait) --s_capture_wait; return; }
    s_capture_wait = 60;
    const uint32_t gen = atomic_load(&s_set_gen);
    GlyphSet *next = &s_sets[(gen + 1) & 1];
    if (!capture_digits(s_hud_object, next)) return;
    if (gen && !memcmp(next, &s_sets[gen & 1], sizeof *next)) return;   /* unchanged */
    atomic_store(&s_set_gen, gen + 1);
    atomic_fetch_add(&s_captures, 1);
}

/* Final time: the play time on the frame the final room's CLEAR! and its
 * "50000" appear.
 * The timer then holds it, and stays up through the ending (state 2) so the
 * time can be read there. The Real Evil Pig's event flag is completed 151
 * frames before that, so while it changes during play the timer waits
 * for the CLEAR; a save loaded with the event already completed (made after
 * the ending) holds the time it was loaded with, as the finishing moment is
 * not in the save. A load or new game (the play time jumping or going back)
 * starts over. */
static uint32_t s_final_ticks, s_last_ticks;
static int s_final, s_live_run;   /* live_run: the event was seen not completed */

static void on_event_cube(struct CPUState *cpu, uint32_t address) {
    (void)address;
    if (s_final) return;
    const uint32_t o = cpu->gpr[4];
    if ((o >> 24) != 0x80u) return;
    if (psx_mod_read_byte(o + 2u) != 0x22 || psx_mod_read_byte(o + 3u) != 1) return;   /* completed */
    if (psx_mod_read_byte(o + 4u) != 1 || psx_mod_read_byte(o + 5u) != 1) return;      /* drawn */
    if (psx_mod_read_half(AREA_SECTION) != 14 || psx_mod_read_half(AREA_SECTION + 2u) != 7) return;
    s_final = 1;
    s_final_ticks = psx_mod_read_word(PLAY_TIME);
}

static void igt_update(void) {
    uint32_t unseen = atomic_load(&s_unseen);
    if (unseen < 0xFFFFu) atomic_store(&s_unseen, ++unseen);
    const uint32_t state1 = atomic_load(&s_state1);
    const int in_game = psx_mod_game_started() && unseen <= SEEN_FRAMES;
    if (in_game && (state1 == 1 || state1 == 2)) {
        const uint32_t ticks = psx_mod_read_word(PLAY_TIME);
        if (ticks < s_last_ticks || ticks > s_last_ticks + 120u) {   /* load / new game */
            s_final = 0;
            s_live_run = 0;
        }
        s_last_ticks = ticks;
        if (psx_mod_read_byte(REAL_EVIL_PIG_FLAG) != 0xFFu) {
            s_final = 0;
            s_live_run = 1;
        } else if (!s_final && !s_live_run) {
            s_final = 1;                 /* loaded after the ending */
            s_final_ticks = ticks;
        }
        atomic_store(&s_ticks, s_final ? s_final_ticks : ticks);
    }
    const int visible = in_game && (state1 == 1 || (state1 == 2 && s_final));
    if (visible && state1 == 1) refresh_glyphs();
    atomic_store(&s_visible, visible);
}

static void format_time(uint32_t ticks, char *out, size_t cap) {
    const uint32_t s = ticks / TICKS_PER_S;
    (void)snprintf(out, cap, "%u:%02u:%02u", s / 3600u, (s / 60u) % 60u, s % 60u);
}

/* ---- GL (render thread) ------------------------------------------------- */

typedef GLuint (APIENTRY *PFN_CreateShader)(GLenum);
typedef void (APIENTRY *PFN_ShaderSource)(GLuint, GLsizei, const char *const *, const GLint *);
typedef void (APIENTRY *PFN_CompileShader)(GLuint);
typedef GLuint (APIENTRY *PFN_CreateProgram)(void);
typedef void (APIENTRY *PFN_AttachShader)(GLuint, GLuint);
typedef void (APIENTRY *PFN_LinkProgram)(GLuint);
typedef void (APIENTRY *PFN_GetProgramiv)(GLuint, GLenum, GLint *);
typedef void (APIENTRY *PFN_UseProgram)(GLuint);
typedef GLboolean (APIENTRY *PFN_IsProgram)(GLuint);
typedef GLint (APIENTRY *PFN_GetUniformLocation)(GLuint, const char *);
typedef void (APIENTRY *PFN_Uniform2f)(GLint, GLfloat, GLfloat);
typedef void (APIENTRY *PFN_Uniform1i)(GLint, GLint);
typedef void (APIENTRY *PFN_GenBuffers)(GLsizei, GLuint *);
typedef void (APIENTRY *PFN_BindBuffer)(GLenum, GLuint);
typedef void (APIENTRY *PFN_BufferData)(GLenum, ptrdiff_t, const void *, GLenum);
typedef void (APIENTRY *PFN_GenVertexArrays)(GLsizei, GLuint *);
typedef void (APIENTRY *PFN_BindVertexArray)(GLuint);
typedef void (APIENTRY *PFN_VertexAttribPointer)(GLuint, GLint, GLenum, GLboolean, GLsizei, const void *);
typedef void (APIENTRY *PFN_EnableVertexAttribArray)(GLuint);
typedef void (APIENTRY *PFN_DeleteShader)(GLuint);
typedef void (APIENTRY *PFN_BlendFuncSeparate)(GLenum, GLenum, GLenum, GLenum);
typedef void (APIENTRY *PFN_BlendEquationSeparate)(GLenum, GLenum);
typedef void (APIENTRY *PFN_ActiveTexture)(GLenum);
typedef void (APIENTRY *PFN_BindSampler)(GLuint, GLuint);

static struct {
    PFN_CreateShader CreateShader; PFN_ShaderSource ShaderSource; PFN_CompileShader CompileShader;
    PFN_CreateProgram CreateProgram; PFN_AttachShader AttachShader; PFN_LinkProgram LinkProgram;
    PFN_GetProgramiv GetProgramiv; PFN_UseProgram UseProgram; PFN_IsProgram IsProgram;
    PFN_GetUniformLocation GetUniformLocation; PFN_Uniform2f Uniform2f; PFN_Uniform1i Uniform1i;
    PFN_GenBuffers GenBuffers; PFN_BindBuffer BindBuffer; PFN_BufferData BufferData;
    PFN_GenVertexArrays GenVertexArrays; PFN_BindVertexArray BindVertexArray;
    PFN_VertexAttribPointer VertexAttribPointer; PFN_EnableVertexAttribArray EnableVertexAttribArray;
    PFN_DeleteShader DeleteShader; PFN_BlendFuncSeparate BlendFuncSeparate;
    PFN_BlendEquationSeparate BlendEquationSeparate; PFN_ActiveTexture ActiveTexture;
    PFN_BindSampler BindSampler;
    GLuint program, vao, vbo, tex;
    GLint u_size, u_tex;
    uint32_t tex_gen;   /* glyph set in the texture: captured gen, or ~0 = fallback */
    int failed;
} G;

#define IGT_GL_LOAD(name) (*(void **)&G.name = (void *)SDL_GL_GetProcAddress("gl" #name))

static int gl_ready(void) {
    if (G.failed) return 0;
    if (G.program && G.IsProgram(G.program)) return 1;
    if (!G.CreateShader) {
        IGT_GL_LOAD(CreateShader); IGT_GL_LOAD(ShaderSource); IGT_GL_LOAD(CompileShader);
        IGT_GL_LOAD(CreateProgram); IGT_GL_LOAD(AttachShader); IGT_GL_LOAD(LinkProgram);
        IGT_GL_LOAD(GetProgramiv); IGT_GL_LOAD(UseProgram); IGT_GL_LOAD(IsProgram);
        IGT_GL_LOAD(GetUniformLocation); IGT_GL_LOAD(Uniform2f); IGT_GL_LOAD(Uniform1i);
        IGT_GL_LOAD(GenBuffers); IGT_GL_LOAD(BindBuffer); IGT_GL_LOAD(BufferData);
        IGT_GL_LOAD(GenVertexArrays); IGT_GL_LOAD(BindVertexArray);
        IGT_GL_LOAD(VertexAttribPointer); IGT_GL_LOAD(EnableVertexAttribArray);
        IGT_GL_LOAD(DeleteShader); IGT_GL_LOAD(BlendFuncSeparate);
        IGT_GL_LOAD(BlendEquationSeparate); IGT_GL_LOAD(ActiveTexture); IGT_GL_LOAD(BindSampler);
        if (!G.CreateShader || !G.ShaderSource || !G.CompileShader || !G.CreateProgram ||
            !G.AttachShader || !G.LinkProgram || !G.GetProgramiv || !G.UseProgram ||
            !G.IsProgram || !G.GetUniformLocation || !G.Uniform2f || !G.Uniform1i ||
            !G.GenBuffers || !G.BindBuffer || !G.BufferData || !G.GenVertexArrays ||
            !G.BindVertexArray || !G.VertexAttribPointer || !G.EnableVertexAttribArray ||
            !G.DeleteShader || !G.BlendFuncSeparate || !G.BlendEquationSeparate ||
            !G.ActiveTexture || !G.BindSampler) {
            G.failed = 1;
            return 0;
        }
    }
    static const char *vs =
        "#version 330\n"
        "layout(location=0) in vec2 a_pos;\n"
        "layout(location=1) in vec2 a_uv;\n"
        "uniform vec2 u_size; out vec2 v_uv;\n"
        "void main(){ v_uv = a_uv;\n"
        "  gl_Position = vec4(a_pos.x / u_size.x * 2.0 - 1.0, 1.0 - a_pos.y / u_size.y * 2.0, 0.0, 1.0); }\n";
    static const char *fs =
        "#version 330\n"
        "uniform sampler2D u_tex; in vec2 v_uv; out vec4 frag;\n"
        "void main(){ vec4 c = texture(u_tex, v_uv); if (c.a < 0.5) discard; frag = c; }\n";
    const GLuint v = G.CreateShader(0x8B31 /* VERTEX_SHADER */);
    const GLuint f = G.CreateShader(0x8B30 /* FRAGMENT_SHADER */);
    G.ShaderSource(v, 1, &vs, NULL); G.CompileShader(v);
    G.ShaderSource(f, 1, &fs, NULL); G.CompileShader(f);
    G.program = G.CreateProgram();
    G.AttachShader(G.program, v); G.AttachShader(G.program, f);
    G.LinkProgram(G.program);
    G.DeleteShader(v); G.DeleteShader(f);
    GLint ok = 0;
    G.GetProgramiv(G.program, 0x8B82 /* LINK_STATUS */, &ok);
    if (!ok) { G.failed = 1; G.program = 0; return 0; }
    G.u_size = G.GetUniformLocation(G.program, "u_size");
    G.u_tex = G.GetUniformLocation(G.program, "u_tex");
    G.GenVertexArrays(1, &G.vao);
    G.GenBuffers(1, &G.vbo);
    glGenTextures(1, &G.tex);
    G.tex_gen = 0xFFFFFFFEu;   /* nothing uploaded */
    return 1;
}

static int glyph_of(char c) { return c == ':' ? COLON : (c >= '0' && c <= '9') ? c - '0' : -1; }

static int text_width(const GlyphSet *g, const char *t) {
    int w = 0;
    for (int i = 0; t[i]; ++i) { const int k = glyph_of(t[i]); if (k >= 0) w += g->adv[k]; }
    return w;
}

static int text_height(const GlyphSet *g) {
    int h = 0;
    for (int k = 0; k < 10; ++k) if (g->dy[k] + g->h[k] > h) h = g->dy[k] + g->h[k];
    return h;
}

static void igt_draw(int width, int height, void *ctx) {
    (void)ctx;
    atomic_fetch_add(&s_draw_calls, 1);
    if (!atomic_load(&s_visible) || width <= 0 || height <= 0) return;
    char text[32];
    format_time(atomic_load(&s_ticks), text, sizeof text);
    const uint32_t gen = atomic_load(&s_set_gen);
    const GlyphSet *g = gen ? &s_sets[gen & 1] : &s_sets[2];
    const uint32_t want = gen ? gen : 0xFFFFFFFFu;

    /* Pixel size: the picture's native pixel (240 lines to the height). */
    int px = height / 240;
    if (px < 1) px = 1;
    const float pic_w = (float)height * 4.0f / 3.0f;
    const float bar = pic_w < (float)width ? ((float)width - pic_w) * 0.5f : 0.0f;
    const float tw = (float)(text_width(g, text) * px), th = (float)(text_height(g) * px);
    int pos = atomic_load(&s_position);
    if (pos != POS_TOP && bar < tw + 4.0f * (float)px) pos = POS_TOP;   /* no room: in the picture */
    float x, y = (float)height * 0.05f;
    if (pos == POS_LEFT) x = (bar - tw) * 0.5f;
    else if (pos == POS_RIGHT) x = (float)width - bar + (bar - tw) * 0.5f;
    else { x = ((float)width - tw) * 0.5f; y = (float)(4 * px); }
    x = (float)(int)x; y = (float)(int)y;
    (void)th;

    static float verts[32 * 6 * 4];
    int n = 0;
    for (int i = 0; text[i] && n + 24 <= (int)(sizeof verts / sizeof *verts); ++i) {
        const int k = glyph_of(text[i]);
        if (k < 0) continue;
        /* All digits share one x offset from the pen (8 px cells in drawHudAP). */
        const float x0 = x, y0 = y + (float)(g->dy[k] * px);
        const float x1 = x0 + (float)(g->w[k] * px), y1 = y0 + (float)(g->h[k] * px);
        const float u0 = (float)(k * CELL) / ATLAS_W, u1 = (float)(k * CELL + g->w[k]) / ATLAS_W;
        const float v0 = 0.0f, v1 = (float)g->h[k] / CELL;
        const float q[24] = { x0, y0, u0, v0,  x1, y0, u1, v0,  x0, y1, u0, v1,
                              x1, y0, u1, v0,  x1, y1, u1, v1,  x0, y1, u0, v1 };
        memcpy(verts + n, q, sizeof q);
        n += 24;
        x += (float)(g->adv[k] * px);
    }
    if (!n || !gl_ready()) return;
    atomic_fetch_add(&s_draw_shown, 1);

    /* Save what is changed. */
    GLint prog = 0, vao = 0, buf = 0, viewport[4], src_rgb, dst_rgb, src_a, dst_a, eq_rgb, eq_a;
    GLint active = 0, tex0 = 0, sampler0 = 0, unpack_buf = 0, unpack_align = 4, unpack_row = 0;
    GLboolean blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST),
              depth = glIsEnabled(GL_DEPTH_TEST), stencil = glIsEnabled(GL_STENCIL_TEST),
              cull = glIsEnabled(GL_CULL_FACE), mask[4];
    glGetIntegerv(0x8B8D /* CURRENT_PROGRAM */, &prog);
    glGetIntegerv(0x85B5 /* VERTEX_ARRAY_BINDING */, &vao);
    glGetIntegerv(0x8894 /* ARRAY_BUFFER_BINDING */, &buf);
    glGetIntegerv(GL_VIEWPORT, viewport);
    glGetIntegerv(0x80C9, &src_rgb); glGetIntegerv(0x80C8, &dst_rgb);
    glGetIntegerv(0x80CB, &src_a); glGetIntegerv(0x80CA, &dst_a);
    glGetIntegerv(0x8009, &eq_rgb); glGetIntegerv(0x883D, &eq_a);
    glGetBooleanv(GL_COLOR_WRITEMASK, mask);
    glGetIntegerv(0x84E0 /* ACTIVE_TEXTURE */, &active);
    G.ActiveTexture(0x84C0 /* TEXTURE0 */);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex0);
    glGetIntegerv(0x8919 /* SAMPLER_BINDING */, &sampler0);
    glGetIntegerv(0x88EF /* PIXEL_UNPACK_BUFFER_BINDING */, &unpack_buf);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpack_align);
    glGetIntegerv(0x0CF2 /* UNPACK_ROW_LENGTH */, &unpack_row);

    glBindTexture(GL_TEXTURE_2D, G.tex);
    G.BindSampler(0, 0);
    if (G.tex_gen != want) {
        G.BindBuffer(0x88EC /* PIXEL_UNPACK_BUFFER */, 0);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
        glPixelStorei(0x0CF2, 0);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, ATLAS_W, CELL, 0, GL_RGBA, GL_UNSIGNED_BYTE, g->rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, 0x812F /* CLAMP_TO_EDGE */);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, 0x812F);
        G.tex_gen = want;
    }
    glViewport(0, 0, width, height);
    glDisable(GL_SCISSOR_TEST); glDisable(GL_DEPTH_TEST); glDisable(GL_STENCIL_TEST);
    glDisable(GL_CULL_FACE); glDisable(GL_BLEND);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    G.UseProgram(G.program);
    G.Uniform2f(G.u_size, (float)width, (float)height);
    G.Uniform1i(G.u_tex, 0);
    G.BindVertexArray(G.vao);
    G.BindBuffer(0x8892 /* ARRAY_BUFFER */, G.vbo);
    G.BufferData(0x8892, (ptrdiff_t)(n * sizeof(float)), verts, 0x88E0 /* STREAM_DRAW */);
    G.VertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), NULL);
    G.VertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, 4 * sizeof(float), (const void *)(2 * sizeof(float)));
    G.EnableVertexAttribArray(0);
    G.EnableVertexAttribArray(1);
    glDrawArrays(GL_TRIANGLES, 0, n / 4);

    /* Restore. */
    G.BindBuffer(0x8892, (GLuint)buf);
    G.BindVertexArray((GLuint)vao);
    G.UseProgram((GLuint)prog);
    G.BindBuffer(0x88EC, (GLuint)unpack_buf);
    glPixelStorei(GL_UNPACK_ALIGNMENT, unpack_align);
    glPixelStorei(0x0CF2, unpack_row);
    G.BindSampler(0, (GLuint)sampler0);
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex0);
    G.ActiveTexture((GLenum)active);
    G.BlendFuncSeparate((GLenum)src_rgb, (GLenum)dst_rgb, (GLenum)src_a, (GLenum)dst_a);
    G.BlendEquationSeparate((GLenum)eq_rgb, (GLenum)eq_a);
    glColorMask(mask[0], mask[1], mask[2], mask[3]);
    glViewport(viewport[0], viewport[1], viewport[2], viewport[3]);
    if (blend) glEnable(GL_BLEND);
    if (scissor) glEnable(GL_SCISSOR_TEST);
    if (depth) glEnable(GL_DEPTH_TEST);
    if (stencil) glEnable(GL_STENCIL_TEST);
    if (cull) glEnable(GL_CULL_FACE);
}

/* ---- lifecycle ---------------------------------------------------------- */

static void igt_activate(void) {
    s_final = 0;
    s_live_run = 0;
    s_last_ticks = 0;
    atomic_store(&s_state1, 0xFFFFu);
    atomic_store(&s_unseen, 0xFFFFu);
    s_hud_object = 0;
    s_capture_wait = 0;
    char value[32];
    int pos = POS_LEFT;
    if (psx_mod_option_value(PKG, FEATURE, "position", value, sizeof value)) {
        if (!strcmp(value, "Right")) pos = POS_RIGHT;
        else if (!strcmp(value, "Top")) pos = POS_TOP;
    }
    atomic_store(&s_position, pos);
    atomic_store(&s_visible, 0);
    psx_host_set_hud_draw_cb(igt_draw, NULL);
}

static void igt_deactivate(void) {
    atomic_store(&s_visible, 0);
    psx_host_set_hud_draw_cb(NULL, NULL);
}

/* Diagnostics: {"cmd":"mod_cmd","name":"tomba_igt","args":""}. */
static int igt_command(const char *args, char *reply, int cap) {
    char text[32];
    format_time(atomic_load(&s_ticks), text, sizeof text);
    const uint32_t st = atomic_load(&s_diag_states);
    const uint32_t gen = atomic_load(&s_set_gen);
    const GlyphSet *g = gen ? &s_sets[gen & 1] : &s_sets[2];
    return snprintf(reply, (size_t)cap,
                    "visible=%d final=%d ticks=%u time=%s position=%d task=%08X state0=%u state1=%u "
                    "draw_calls=%u drawn=%u gl_failed=%d hud=%08X font=%s captures=%u "
                    "digit0=%dx%d dy=%d",
                    atomic_load(&s_visible), s_final, atomic_load(&s_ticks), text,
                    atomic_load(&s_position), atomic_load(&s_diag_task), st & 0xFFFFu, st >> 16,
                    atomic_load(&s_draw_calls), atomic_load(&s_draw_shown), G.failed,
                    s_hud_object, gen ? "ap" : "builtin", atomic_load(&s_captures),
                    g->w[0], g->h[0], g->dy[0]) > 0 ? 0 : -1;
}

PSX_MOD_CONSTRUCTOR(tomba_register_igt_plugin) {
    build_fallback();
    (void)psx_mod_register_activation_plugin(PLUGIN, igt_activate);
    (void)psx_mod_register_session_reset_plugin(PLUGIN, igt_deactivate);
    (void)psx_mod_register_vblank_plugin(PLUGIN, igt_update);
    (void)psx_mod_register_function_entry_plugin(PLUGIN, STATE_DISPATCHER, on_state_dispatcher);
    (void)psx_mod_register_function_entry_plugin(PLUGIN, DRAW_HUD_AP, on_draw_hud_ap);
    (void)psx_mod_register_function_entry_plugin(PLUGIN, UPDATE_EVENT_CUBE, on_event_cube);
    (void)psx_mod_register_savestate_plugin(PLUGIN, igt_update);
    (void)psx_mod_register_command("tomba_igt", igt_command);
}
