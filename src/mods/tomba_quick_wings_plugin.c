/* Quick Charity Wings: "Wing" in the SELECT pause menu opens the Charity
 * Wings' (or the Baron's) destination list over the paused game.
 *
 * SELECT pause menu (MAIN0, Tombi-Decomp src/updatePauseMenu.c,
 * US 0x8001D6C0): balloon list Item / Event / Status / Map while scratchpad
 * 0x1C6 == 1 and 0x3CD == 0, cursor GAME_INVENTORY_SCREEN (0x8009C10B).
 * The game's Item opens the sub-screen overlay DSPSUB.BIN, which replaces the
 * area's code at 0x800E7388 (so the world is not drawn behind it). This mod
 * does not open it: the list is the plugin's own, drawn over the balloon with
 * data read from SYSTEM/DSPSUB.BIN on the disc (SHA-1 bac75e42...,
 * subScreenItemListStep 0x800EC284, src/d0spsub/subScreenItemListStep.c):
 *  - items 7 (Charity Wings) and 14 (Baron) are usable when their condition
 *    script passes (item -> script 0x800FDD94, scripts 0x800FEBA4, entries
 *    {next, fn, a, b, c}, functions 0x800FEC5C: the event-flag, global-flag,
 *    area, section, 0x800A5462 and constant tests, reimplemented here);
 *  - regions: those with a visited-destination mask (GAME 0x8009C62C, 9 u16),
 *    names 0x801078A8; destinations: the mask's bits, names 0x80108338
 *    [region][bit], targets 0x800FECE8[region] + 2 * bit (two bytes);
 *  - choosing one does what the popup's confirm does (0x800ECCC0): the
 *    target into 0x8009C0FC/0x8009C0FE, player substate 0x30, mode 3, state
 *    1, step 0, PLAYER 3, item-use pending with the item, the Baron's object
 *    (allocObjectLayer2, bytes 1, 0x54, 1), printInfoMessage(item, 1) and
 *    SfxPlay2(10, 10); then the balloon closes, as its own Circle does.
 * Names are drawn with the 8x8 font in the HUD texture page (320, 256) and
 * its palette (white, dark shadow) at (368, 496); the font holds the menu
 * strings' code order (hex digits, then ASCII 0x20..): code k >= 90 is cell
 * k - 90. The plugin writes no VRAM.
 *
 * The balloon's own font (drawPauseMenu 0x8004F5A4: 8x16 SPRTs on page
 * (256, 256), glyph code k at the (u, v) bytes 0x8007EC94 + 2k, strings of
 * codes ending 0xFF, "Item" at 0x8007ECF4) has only the letters the menu
 * needs. The string becomes "_in_" (code 0 is skipped but still advances)
 * and the plugin draws the W and g as textured quads of its M and d turned
 * upside down (the d with a hook under it).
 *
 * Without the Charity Wings or the Baron, or where they can't be used,
 * Wing does nothing. */
#include "mod_plugins.h"
#include "cpu_state.h"
#include "gpu.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define PLUGIN "tomba.quick-wings"

#define UPDATE_PAUSE_MENU 0x8001D6C0u
#define DRAW_PAUSE_MENU   0x8004F5A4u

/* Guest calls, each with the return site after one of the game's own calls. */
#define PLAY_SFX          0x8001FFE8u
#define PLAY_SFX_RET      0x8001DE10u
#define SFX_PLAY2         0x80020058u
#define SFX_PLAY2_RET     0x8001D8F0u
#define ALLOC_OBJECT_L2   0x80018354u
#define ALLOC_OBJECT_RET  0x800239E4u
#define PRINT_INFO        0x80031124u
#define PRINT_INFO_RET    0x80029824u

#define PAD_EDGE          0x1F8001FCu
#define PAD_HELD          0x8009C9D8u   /* the edge word is held & ~previous */
#define REPEAT_DELAY      15u           /* frames before a held Up/Down repeats */
#define REPEAT_EVERY      4u
#define PAD_SELECT        0x0001u
#define PAD_START         0x0008u
#define PAD_UP            0x0010u
#define PAD_DOWN          0x0040u
#define PAD_CIRCLE        0x2000u
#define PAD_CROSS         0x4000u
#define PAUSE_STATE       0x1F8001C6u
#define PAUSE_PAGE        0x1F8003CDu
#define PAUSE_BUSY_A      0x1F8003CEu
#define PAUSE_BUSY_B      0x1F8001CCu
#define PAUSE_CURSOR      0x8009C10Bu
#define NEXT_PRIM         0x1F800164u
#define CURRENT_OT        0x1F8001E0u

#define GAME_AREA         0x8009BCC8u
#define GAME_SECTION      0x8009BCCAu
#define AREA00_CONTROL    0x8009BCECu
#define SCRIPT_FLAGS      0x8009C10Cu
#define SCRIPT_GLOBALS    0x8009C20Cu
#define VISITED           0x8009C62Cu
#define INV_SLOTS         0x8009C50Cu
#define INV_COUNT         0x8009C60Cu
#define CHARITY_WINGS     7u
#define BARON             14u

/* drawPauseMenu's font: page (256, 256), palette (352, 483); "Item" is the
 * first entry of the main list (0x8007ED70: x 144, y 72). */
#define ITEM_STRING       0x8007ECF4u
#define BALLOON_TPAGE     0x14u
#define BALLOON_CLUT      ((483u << 6) | (352u >> 4))
#define ITEM_X            144
#define ITEM_Y            72
#define GLYPH_M_U         32u
#define GLYPH_D_U         88u
#define GLYPH_V           144u

/* The 8x8 font: HUD page (320, 256), rows v 8..63, palette (368, 496). */
#define FONT_TPAGE        0x15u
#define FONT_CLUT_X       368u
#define FONT_CLUT_Y       496u
#define FONT_HASH         0xACD3C2E7u

/* DSPSUB.BIN */
#define DSPSUB_PATH       "SYSTEM/DSPSUB.BIN"
#define DSPSUB_BASE       0x800E7388u
#define DSPSUB_SIZE       0x28F9Cu
#define REGION_NAMES      0x801078A8u
#define DEST_NAMES        0x80108338u
#define DEST_TARGETS      0x800FECE8u
#define ITEM_COND         0x800FDD94u
#define COND_SCRIPTS      0x800FEBA4u
#define COND_FUNCS        0x800FEC5Cu

static const uint32_t k_signature[4] = { 0x27BDFF50u, 0xAFB1009Cu, 0x00808821u, 0xAFBF00A8u };

static const uint8_t k_item_string[5] = { 3, 20, 13, 15, 0xFF };
static const uint8_t k_wing_string[5] = { 0, 14, 16, 0, 0xFF };

/* --- data from DSPSUB.BIN ---------------------------------------------- */

enum { NAME_MAX = 40, COND_MAX = 64 };
typedef struct { uint16_t code[NAME_MAX]; unsigned len; } Name;
typedef struct { int16_t next; uint8_t fn, a; int16_t b, c; } Cond;
enum { C_FALSE, C_TRUE, C_AREA, C_SECTION, C_FLAG100, C_EVENT, C_GLOBAL, C_A5462, C_UNKNOWN };

static int s_loaded;                 /* 0 not yet, 1 ok, -1 failed */
static Name s_region[9];
static Name s_dest[9][9];
static uint8_t s_target[9][9][2];
static Cond s_cond[2][COND_MAX];     /* [0] Charity Wings, [1] Baron */
static unsigned s_cond_n[2];

static uint32_t rd32(const uint8_t *f, uint32_t addr) {
    const uint32_t o = addr - DSPSUB_BASE;
    return (uint32_t)f[o] | (uint32_t)f[o + 1] << 8 | (uint32_t)f[o + 2] << 16 | (uint32_t)f[o + 3] << 24;
}
static int in_file(uint32_t addr, uint32_t bytes) {
    return addr >= DSPSUB_BASE && addr - DSPSUB_BASE + bytes <= DSPSUB_SIZE;
}

/* A menu string (u16 codes, -3 a line break, -1 the end) as one line. */
static int parse_name(const uint8_t *f, uint32_t addr, Name *n) {
    n->len = 0;
    for (unsigned i = 0; i < 64; ++i, addr += 2) {
        if (!in_file(addr, 2)) return 0;
        const int16_t c = (int16_t)(f[addr - DSPSUB_BASE] | f[addr - DSPSUB_BASE + 1] << 8);
        if (c == -1) break;
        uint16_t code;
        if (c == -3 || c == 106) code = 106;            /* space */
        else if (c >= 90 && c < 90 + 112) code = (uint16_t)c;
        else continue;
        if (code == 106 && (n->len == 0 || n->code[n->len - 1] == 106)) continue;
        if (n->len < NAME_MAX) n->code[n->len++] = code;
    }
    while (n->len && n->code[n->len - 1] == 106) --n->len;
    return 1;
}

static uint8_t cond_kind(uint32_t fn_addr) {
    switch (fn_addr) {
    case 0x800F00E0u: return C_FALSE;
    case 0x800F00E8u: return C_TRUE;
    case 0x800F0404u: return C_AREA;
    case 0x800F0508u: return C_SECTION;
    case 0x800F0624u: return C_FLAG100;
    case 0x800F063Cu: return C_EVENT;
    case 0x800F0704u: return C_GLOBAL;
    case 0x800F09A4u: return C_A5462;      /* func_800F09A4: byte 0x800A5462 != 0 */
    default: return C_UNKNOWN;
    }
}

static int load_dspsub(void) {
    uint32_t size = 0;
    if (!psx_mod_read_disc_file(DSPSUB_PATH, NULL, 0, &size) || size != DSPSUB_SIZE) return 0;
    uint8_t *f = (uint8_t *)malloc(size);
    if (!f) return 0;
    int ok = psx_mod_read_disc_file(DSPSUB_PATH, f, size, &size) && size == DSPSUB_SIZE;
    for (unsigned i = 0; ok && i < 4; ++i)
        ok = rd32(f, 0x800EC284u + 4u * i) == k_signature[i];
    for (unsigned r = 0; ok && r < 9; ++r) {
        ok = parse_name(f, rd32(f, REGION_NAMES + 4u * r), &s_region[r]);
        const uint32_t names = rd32(f, DEST_NAMES + 4u * r), targets = rd32(f, DEST_TARGETS + 4u * r);
        for (unsigned d = 0; ok && d < 9; ++d) {
            s_dest[r][d].len = 0;
            if (in_file(names + 4u * d, 4)) {
                const uint32_t p = rd32(f, names + 4u * d);
                if (in_file(p, 2)) (void)parse_name(f, p, &s_dest[r][d]);
            }
            s_target[r][d][0] = s_target[r][d][1] = 0;
            if (in_file(targets + 2u * d, 2)) {
                s_target[r][d][0] = f[targets + 2u * d - DSPSUB_BASE];
                s_target[r][d][1] = f[targets + 2u * d + 1u - DSPSUB_BASE];
            }
        }
    }
    for (unsigned k = 0; ok && k < 2; ++k) {
        const uint8_t item = k ? BARON : CHARITY_WINGS;
        const uint32_t script = rd32(f, COND_SCRIPTS + 4u * f[ITEM_COND + item - DSPSUB_BASE]);
        s_cond_n[k] = 0;
        for (unsigned j = 0; j < COND_MAX && in_file(script + 8u * j, 8); ++j) {
            const uint8_t *e = f + (script + 8u * j - DSPSUB_BASE);
            Cond *c = &s_cond[k][j];
            c->next = (int16_t)(e[0] | e[1] << 8);
            c->fn = cond_kind(rd32(f, COND_FUNCS + 4u * e[2]));
            c->a = e[3];
            c->b = (int16_t)(e[4] | e[5] << 8);
            c->c = (int16_t)(e[6] | e[7] << 8);
            s_cond_n[k] = j + 1;
        }
        ok = s_cond_n[k] > 0;
    }
    free(f);
    return ok;
}

static int compare(int op, int v, int val) {
    switch (op) {
    case 0: return v == val;
    case 1: return v != val;
    case 2: return v < val;
    case 3: return v <= val;
    case 4: return v > val;
    case 5: return v >= val;
    }
    return 0;
}

/* The item's condition script, as the item list's confirm runs it. */
static int item_usable(unsigned k) {
    const Cond *base = s_cond[k];
    unsigned at = 0;
    for (unsigned steps = 0; steps < 256; ++steps) {
        if (at >= s_cond_n[k]) return 0;
        const Cond *c = &base[at];
        int r = 0;
        switch (c->fn) {
        case C_FALSE: r = 0; break;
        case C_TRUE: r = 1; break;
        case C_AREA: r = compare(c->a, (int16_t)psx_mod_read_half(GAME_AREA), c->b); break;
        case C_SECTION: r = compare(c->a, (int16_t)psx_mod_read_half(GAME_SECTION), c->b); break;
        case C_FLAG100: r = (psx_mod_read_word(AREA00_CONTROL) & 0x100u) != 0; break;
        case C_EVENT: r = compare(c->a, psx_mod_read_byte(SCRIPT_FLAGS + (uint16_t)c->b), c->c); break;
        case C_GLOBAL: r = compare(c->a, psx_mod_read_byte(SCRIPT_GLOBALS + (uint16_t)c->b), c->c); break;
        case C_A5462: r = psx_mod_read_byte(0x800A5462u) != 0; break;
        default:
            psx_mod_counter_add("tomba.quick_wings.unknown_cond", 1);
            return 0;
        }
        if (c->next == -1) return r;
        at = r ? (unsigned)c->next : at + 1u;
    }
    return 0;
}

/* --- the list ----------------------------------------------------------- */

enum { CLOSED = 0, REGIONS, DESTS };
static int s_list;
static unsigned s_use;                /* 0 Charity Wings, 1 Baron */
static uint8_t s_rows[9];
static unsigned s_count, s_cursor, s_region_at, s_region_cursor;
static uint16_t s_held;
static unsigned s_held_frames;

static int has_item(uint8_t item) {
    const unsigned count = psx_mod_read_half(INV_COUNT);
    for (unsigned i = 0; i < count && i < 0x100u; ++i)
        if (psx_mod_read_byte(INV_SLOTS + i) == item) return 1;
    return 0;
}

static void list_regions(void) {
    s_count = 0;
    for (unsigned r = 0; r < 9; ++r)
        if (psx_mod_read_half(VISITED + 2u * r)) s_rows[s_count++] = (uint8_t)r;
}

static void list_dests(unsigned region) {
    s_count = 0;
    uint16_t bits = psx_mod_read_half(VISITED + 2u * region);
    for (unsigned d = 0; d < 9; ++d, bits >>= 1)
        if (bits & 1u) s_rows[s_count++] = (uint8_t)d;
}

static void sfx(struct CPUState *cpu, int move, uint32_t a, uint32_t b) {
    if (move) (void)psx_mod_call_guest(cpu, PLAY_SFX, PLAY_SFX_RET, a, 0, 0, 0);
    else (void)psx_mod_call_guest(cpu, SFX_PLAY2, SFX_PLAY2_RET, a, b, 0, 0);
}

static void close_pause(void) {
    psx_mod_write_half(PAD_EDGE, 0);
    psx_mod_write_half(PAUSE_STATE, 0);
    psx_mod_write_byte(PAUSE_CURSOR, 0);
}

/* The destination popup's confirm (DSPSUB 0x800ECCC0). */
static void fly(struct CPUState *cpu, unsigned region, unsigned dest) {
    const uint8_t item = s_use ? BARON : CHARITY_WINGS;
    const uint8_t a = s_target[region][dest][0], b = s_target[region][dest][1];
    psx_mod_write_half(0x8009C0FCu, a);
    psx_mod_write_byte(0x800A539Du, 0x30);     /* PLAYER_SUBSTATE */
    psx_mod_write_half(0x8009C108u, 0);
    psx_mod_write_byte(0x8009C618u, 3);        /* GAME_PLAYER_MODE */
    psx_mod_write_byte(0x800A539Cu, 1);        /* PLAYER_STATE */
    psx_mod_write_byte(0x800A539Eu, 0);        /* PLAYER_STEP */
    psx_mod_write_byte(0x800A5398u, 3);        /* PLAYER */
    psx_mod_write_byte(0x8009BCA8u, 1);        /* item use pending */
    psx_mod_write_byte(0x8009BCA9u, item);
    psx_mod_write_half(0x8009C0FEu, b);
    if (item == BARON) {
        const uint32_t o = psx_mod_call_guest(cpu, ALLOC_OBJECT_L2, ALLOC_OBJECT_RET, 0, 0, 0, 0);
        if (o) {
            psx_mod_write_byte(o, 1);
            psx_mod_write_byte(o + 2u, 0x54);
            psx_mod_write_byte(o + 3u, 1);
        }
    }
    (void)psx_mod_call_guest(cpu, PRINT_INFO, PRINT_INFO_RET, item, 1, 0, 0);
    sfx(cpu, 0, 10, 10);
    close_pause();
    s_list = CLOSED;
    psx_mod_counter_add("tomba.quick_wings.flights", 1);
}

static void on_update_pause_menu(struct CPUState *cpu, uint32_t address) {
    (void)address;
    if (psx_mod_read_half(PAUSE_STATE) != 1 || psx_mod_read_byte(PAUSE_PAGE) != 0) {
        s_list = CLOSED;
        return;
    }
    uint16_t pad = psx_mod_read_half(PAD_EDGE);
    if (s_list != CLOSED) {
        /* Held Up/Down repeat, as the item lists scroll. */
        const uint16_t held = psx_mod_read_half(PAD_HELD) & (PAD_UP | PAD_DOWN);
        if (pad & (PAD_UP | PAD_DOWN) || held != s_held) s_held_frames = 0;
        else if (held && ++s_held_frames >= REPEAT_DELAY &&
                 (s_held_frames - REPEAT_DELAY) % REPEAT_EVERY == 0)
            pad |= held;
        s_held = held;
        psx_mod_write_half(PAD_EDGE, 0);         /* the balloon sees nothing */
        if (pad & PAD_SELECT) {                  /* SELECT still closes the menu */
            s_list = CLOSED;
            psx_mod_write_half(PAD_EDGE, PAD_SELECT);
        } else if (pad & PAD_UP) {
            if (s_cursor > 0) { --s_cursor; sfx(cpu, 1, 8, 0); }
        } else if (pad & PAD_DOWN) {
            if (s_cursor + 1u < s_count) { ++s_cursor; sfx(cpu, 1, 8, 0); }
        } else if (pad & PAD_CIRCLE) {
            sfx(cpu, 0, 0x1B, 0x1C);
            if (s_list == DESTS) {
                list_regions();
                s_list = REGIONS;
                s_cursor = s_region_cursor;
            } else {
                s_list = CLOSED;
            }
        } else if (pad & PAD_CROSS) {
            if (s_list == REGIONS) {
                s_region_at = s_rows[s_cursor];
                s_region_cursor = s_cursor;
                list_dests(s_region_at);
                s_cursor = 0;
                s_list = DESTS;
                sfx(cpu, 0, 10, 10);
            } else {
                fly(cpu, s_region_at, s_rows[s_cursor]);
            }
        }
        return;
    }
    if (psx_mod_read_byte(PAUSE_BUSY_A) | psx_mod_read_byte(PAUSE_BUSY_B)) return;
    if (!(pad & PAD_CROSS) || (pad & (PAD_SELECT | PAD_START | PAD_CIRCLE))) return;
    if (psx_mod_read_byte(PAUSE_CURSOR) != 0) return;
    psx_mod_write_half(PAD_EDGE, (uint16_t)(pad & ~PAD_CROSS));   /* never the item screen */
    if (has_item(CHARITY_WINGS)) s_use = 0;
    else if (has_item(BARON)) s_use = 1;
    else { psx_mod_counter_add("tomba.quick_wings.none", 1); return; }
    if (!s_loaded) s_loaded = load_dspsub() ? 1 : -1;
    list_regions();
    if (s_loaded < 0 || !s_count || !item_usable(s_use)) {
        psx_mod_counter_add(s_loaded < 0 ? "tomba.quick_wings.no_data" : "tomba.quick_wings.refused", 1);
        sfx(cpu, 0, 0x1B, 0x1C);
        return;
    }
    s_list = REGIONS;
    s_cursor = 0;
    sfx(cpu, 0, 10, 10);
    psx_mod_counter_add("tomba.quick_wings.opened", 1);
}

/* --- drawing ------------------------------------------------------------ */

static int font_resident(void) {
    const uint16_t *vram = gpu_get_vram();
    if (!vram) return 0;
    uint32_t h = 0x811C9DC5u;
    for (unsigned y = 264; y < 320; ++y)
        for (unsigned x = 320; x < 352; ++x)
            h = (h ^ vram[y * 1024u + x]) * 0x01000193u;
    /* Its palette: white at 6, the shadow at 9. */
    const uint16_t *clut = vram + FONT_CLUT_Y * 1024u + FONT_CLUT_X;
    return h == FONT_HASH && clut[0] == 0 && clut[6] == 0x7FFFu && clut[9] == 0x1084u;
}

static int bytes_are(uint32_t at, const uint8_t *b, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        if (psx_mod_read_byte(at + i) != b[i]) return 0;
    return 1;
}

/* Primitive building: a chain the plugin links into one OT slot. */
static uint32_t s_prim, s_prim_high, s_first, s_last;

/* NEXT_PRIM holds a 24-bit address (gameplayTick masks it); write it back
 * in the same form. */
static int prim_begin(void) {
    const uint32_t next = psx_mod_read_word(NEXT_PRIM);
    s_prim_high = next & 0xFF000000u;
    s_prim = 0x80000000u | (next & 0x00FFFFFFu);
    s_first = s_last = 0;
    return (next & 0x00FFFFFFu) < 0x200000u && (psx_mod_read_word(CURRENT_OT) >> 24) == 0x80u;
}

static uint32_t prim_new(unsigned words) {
    const uint32_t p = s_prim;
    psx_mod_write_word(p, (uint32_t)words << 24 | 0x00FFFFFFu);
    if (s_last) psx_mod_write_word(s_last, (psx_mod_read_word(s_last) & 0xFF000000u) | (p & 0x00FFFFFFu));
    else s_first = p;
    s_last = p;
    s_prim += 4u * (words + 1u);
    return p;
}

/* Into OT slot 1 ahead of the balloon's text, so drawn after it. */
static void prim_end(void) {
    if (!s_first) return;
    const uint32_t slot = psx_mod_read_word(CURRENT_OT) + 4u;
    const uint32_t head = psx_mod_read_word(slot);
    psx_mod_write_word(s_last, (psx_mod_read_word(s_last) & 0xFF000000u) | (head & 0x00FFFFFFu));
    psx_mod_write_word(slot, (head & 0xFF000000u) | (s_first & 0x00FFFFFFu));
    psx_mod_write_word(NEXT_PRIM, s_prim_high | (s_prim & 0x00FFFFFFu));
}

static uint32_t xy(int x, int y) { return (uint32_t)(uint16_t)y << 16 | (uint16_t)x; }

static void prim_mode(unsigned tpage) {
    const uint32_t p = prim_new(2);
    psx_mod_write_word(p + 4u, 0xE1000600u | tpage);
    psx_mod_write_word(p + 8u, 0xE2000000u);
}

static void prim_tile(int x, int y, int w, int h, uint32_t bgr) {
    const uint32_t p = prim_new(3);
    psx_mod_write_word(p + 4u, 0x60000000u | bgr);
    psx_mod_write_word(p + 8u, xy(x, y));
    psx_mod_write_word(p + 12u, xy(w, h));
}

/* An 8x16 balloon glyph at u, upside down (a textured quad, raw texels). */
static void prim_flipped_glyph(int x, int y, unsigned u) {
    const uint32_t p = prim_new(9);
    const unsigned top = GLYPH_V + 15u, bottom = GLYPH_V - 1u;
    psx_mod_write_word(p + 4u, 0x2D808080u);
    psx_mod_write_word(p + 8u, xy(x, y));
    psx_mod_write_word(p + 12u, BALLOON_CLUT << 16 | top << 8 | u);
    psx_mod_write_word(p + 16u, xy(x + 8, y));
    psx_mod_write_word(p + 20u, (uint32_t)BALLOON_TPAGE << 16 | top << 8 | (u + 8u));
    psx_mod_write_word(p + 24u, xy(x, y + 16));
    psx_mod_write_word(p + 28u, bottom << 8 | u);
    psx_mod_write_word(p + 32u, xy(x + 8, y + 16));
    psx_mod_write_word(p + 36u, bottom << 8 | (u + 8u));
}

static void prim_text(int x, int y, const uint16_t *code, unsigned len) {
    const uint32_t clut = FONT_CLUT_Y << 6 | FONT_CLUT_X >> 4;
    for (unsigned i = 0; i < len; ++i, x += 8) {
        if (code[i] < 90 || code[i] == 106) continue;
        const unsigned n = code[i] - 90u;
        const uint32_t p = prim_new(4);
        psx_mod_write_word(p + 4u, 0x65808080u);
        psx_mod_write_word(p + 8u, xy(x, y));
        psx_mod_write_word(p + 12u, clut << 16 | (8u + 8u * (n >> 4)) << 8 | 8u * (n & 15u));
        psx_mod_write_word(p + 16u, xy(8, 8));
    }
}

static unsigned ascii_codes(const char *s, uint16_t *out) {
    unsigned n = 0;
    for (; *s && n < NAME_MAX; ++s) out[n++] = (uint16_t)(106 + (unsigned char)*s - 0x20);
    return n;
}

/* "Wing": the balloon draws "_in_"; the W is its M upside down, the g its d
 * upside down, lowered to the baseline, with a hook under it. */
static void draw_label(void) {
    prim_flipped_glyph(ITEM_X, ITEM_Y + 1, GLYPH_M_U);
    prim_flipped_glyph(ITEM_X + 24, ITEM_Y + 4, GLYPH_D_U);
    prim_tile(ITEM_X + 24 + 2, ITEM_Y + 4 + 14, 4, 1, 0x080000u);
    prim_tile(ITEM_X + 24 + 1, ITEM_Y + 4 + 13, 1, 1, 0x080000u);
}

static void draw_list(void) {
    Name title;
    if (s_list == REGIONS) title.len = ascii_codes(s_use ? "Baron" : "Charity Wings", title.code);
    else title = s_region[s_region_at];
    unsigned width = title.len;
    for (unsigned i = 0; i < s_count; ++i) {
        const Name *n = s_list == REGIONS ? &s_region[s_rows[i]] : &s_dest[s_region_at][s_rows[i]];
        if (n->len > width) width = n->len;
    }
    const int line = 12;
    const int w = (int)width * 8 + 20, h = line * (int)(s_count + 1) + 14;
    const int x0 = 160 - w / 2, y0 = 116 - h / 2;
    prim_mode(FONT_TPAGE);
    prim_tile(x0, y0, w, h, 0xE0E0E0u);                      /* frame (BGR) */
    prim_tile(x0 + 2, y0 + 2, w - 4, h - 4, 0x602818u);      /* panel */
    prim_tile(x0 + 4, y0 + 6 + line, w - 8, 1, 0xE0E0E0u);   /* under the title */
    const int ty = y0 + 10 + line;
    prim_tile(x0 + 4, ty + line * (int)s_cursor - 2, w - 8, line, 0x30A030u);   /* cursor */
    prim_text(x0 + 10, y0 + 5, title.code, title.len);
    for (unsigned i = 0; i < s_count; ++i) {
        const Name *n = s_list == REGIONS ? &s_region[s_rows[i]] : &s_dest[s_region_at][s_rows[i]];
        prim_text(x0 + 10, ty + line * (int)i, n->code, n->len);
    }
    prim_mode(BALLOON_TPAGE);
}

static void on_draw_pause_menu(struct CPUState *cpu, uint32_t address) {
    (void)cpu; (void)address;
    if (bytes_are(ITEM_STRING, k_item_string, 5))
        for (unsigned i = 0; i < 5; ++i) psx_mod_write_byte(ITEM_STRING + i, k_wing_string[i]);
    if (!bytes_are(ITEM_STRING, k_wing_string, 5)) return;
    if (psx_mod_read_half(PAUSE_STATE) != 1 || psx_mod_read_byte(PAUSE_PAGE) != 0) return;
    if (!prim_begin()) return;
    draw_label();                       /* first: the list covers it */
    if (s_list != CLOSED) {
        if (font_resident()) draw_list();
        else psx_mod_counter_add("tomba.quick_wings.no_font", 1);
    }
    prim_end();
}

/* --- diagnostics -------------------------------------------------------- */

static int quick_wings_command(const char *args, char *reply, int cap) {
    (void)args;
    if (!s_loaded) s_loaded = load_dspsub() ? 1 : -1;
    int n = snprintf(reply, (size_t)cap, "{\"loaded\":%d,\"list\":%d,\"use\":%u,\"font\":%d,"
                     "\"usable\":[%d,%d],\"regions\":[", s_loaded, s_list, s_use, font_resident(), s_loaded > 0 && item_usable(0), s_loaded > 0 && item_usable(1));
    for (unsigned r = 0; r < 9 && n < cap - 64; ++r) {
        n += snprintf(reply + n, (size_t)(cap - n), "%s{\"mask\":%u,\"name\":\"", r ? "," : "",
                      psx_mod_read_half(VISITED + 2u * r));
        for (unsigned i = 0; i < s_region[r].len && n < cap - 16; ++i) {
            const unsigned c = s_region[r].code[i];
            reply[n++] = c >= 106 ? (char)(c - 106 + 0x20) : "0123456789ABCDEF"[c - 90];
        }
        n += snprintf(reply + n, (size_t)(cap - n), "\"}");
    }
    if (n < cap - 3) n += snprintf(reply + n, (size_t)(cap - n), "]}");
    return 1;
}

static void quick_wings_reset(void) { s_list = CLOSED; }

PSX_MOD_CONSTRUCTOR(tomba_register_quick_wings_plugin) {
    (void)psx_mod_register_session_reset_plugin(PLUGIN, quick_wings_reset);
    (void)psx_mod_register_activation_plugin(PLUGIN, quick_wings_reset);
    (void)psx_mod_register_savestate_plugin(PLUGIN, quick_wings_reset);
    (void)psx_mod_register_function_entry_plugin(PLUGIN, UPDATE_PAUSE_MENU, on_update_pause_menu);
    (void)psx_mod_register_function_entry_plugin(PLUGIN, DRAW_PAUSE_MENU, on_draw_pause_menu);
    (void)psx_mod_register_command("tomba_wings", quick_wings_command);
}
