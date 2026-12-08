/* Quick sort: SELECT in the item sub-screen runs the menu's own Sort entry.
 *
 * SCUS-94236 DSPSUB3.BIN (SYSTEM overlay, base 0x800E7388), item list step
 * subScreenItemListStep 0x800EBAD4 (Tombi-Decomp src/d0spsub/
 * subScreenItemListStep.c, state 1 cursor 2). Its Sort entry:
 *   - mode bit 15 set (an item was added since the last sort, set by
 *     addItemToInventory): clear it and sort again in the current order;
 *   - otherwise advance to the next of the four orders, then sort.
 *   Sorting walks the order's five categories (table 0x800F5A8C, 5 bytes per
 *   order) and, in each, the item -> category pairs (0x800F596C, 0x11E bytes)
 *   keeping items whose quantity (GAME item[], 0x8009C40C) is non-zero, into
 *   the inventory slots (0x8009C50C); then copies `count` slots into the
 *   list the menu draws (0x800FFC80) and plays SfxPlay2(10, 10).
 * The step function never reads SELECT (0x0001) of its edge-triggered pad
 * word (scratchpad 0x1F8001FC), so the button is free there.
 *
 * Other overlays load code at 0x800EBAD4 too: the hook acts only when the
 * DSPSUB3 instructions are there. */
#include "mod_plugins.h"
#include "cpu_state.h"

#include <stdint.h>

#define PLUGIN "tomba.quick-sort"

#define ITEM_LIST_STEP   0x800EBAD4u
#define PAD_EDGE         0x1F8001FCu
#define PAD_SELECT       0x0001u
#define ITEM_QUANTITY    0x8009C40Cu
#define INV_SLOTS        0x8009C50Cu
#define INV_COUNT        0x8009C60Cu
#define INV_MODE         0x8009C60Eu
#define SORT_ORDERS      0x800F5A8Cu
#define SORT_PAIRS       0x800F596Cu
#define SORT_PAIR_BYTES  0x11Eu
#define MENU_LIST        0x800FFC80u
#define SFX_PLAY2        0x80020058u
#define SFX_RETURN_SITE  0x800EBEB4u   /* after the step's own jal SfxPlay2 (0x800EBEAC) */

/* First instructions of subScreenItemListStep in DSPSUB3.BIN (SHA-1
 * 8e5bc61c47b1e09a88c420ae0109535b13f0b05f). */
static const uint32_t k_signature[4] = { 0x27BDFF50u, 0xAFB1009Cu, 0x00808821u, 0xAFBF00A8u };

static int item_menu_loaded(void) {
    for (unsigned i = 0; i < 4; ++i)
        if (psx_mod_read_word(ITEM_LIST_STEP + 4u * i) != k_signature[i]) return 0;
    return 1;
}

/* The menu's Sort entry, as the game runs it. Returns the items placed. */
static unsigned sort_inventory(void) {
    uint16_t mode = psx_mod_read_half(INV_MODE);
    if (mode & 0x8000u) {
        mode &= 0x7FFFu;
    } else if (++mode >= 4u) {
        mode = 0;
    }
    psx_mod_write_half(INV_MODE, mode);
    unsigned k = 0;
    for (unsigned j = 0; j < 5; ++j) {
        const uint8_t category = psx_mod_read_byte(SORT_ORDERS + mode * 5u + j);
        for (unsigned i = 0; i < SORT_PAIR_BYTES; i += 2) {
            const uint8_t item = psx_mod_read_byte(SORT_PAIRS + i + 1);
            if (psx_mod_read_byte(SORT_PAIRS + i) == category &&
                psx_mod_read_byte(ITEM_QUANTITY + item) && k < 0x100u)
                psx_mod_write_byte(INV_SLOTS + k++, item);
        }
    }
    const uint16_t count = psx_mod_read_half(INV_COUNT);
    for (unsigned n = 0; n < count && n < 0x100u; ++n)
        psx_mod_write_byte(MENU_LIST + n, psx_mod_read_byte(INV_SLOTS + n));
    return k;
}

static void on_item_list_step(struct CPUState *cpu, uint32_t address) {
    (void)address;
    if (!(psx_mod_read_half(PAD_EDGE) & PAD_SELECT)) return;
    if (!item_menu_loaded()) return;
    /* Menu record (a0): +1 state. 1 = the tab list, 2 = choosing an item to
     * use, 4 = choosing one to read about; popups and messages (3, 5, 6) and
     * the first frame (0) are left alone. */
    const uint8_t state = psx_mod_read_byte(cpu->gpr[4] + 1u);
    if (state != 1 && state != 2 && state != 4) return;
    if (!psx_mod_read_half(INV_COUNT)) return;
    sort_inventory();
    psx_mod_counter_add("tomba.quick_sort", 1);
    (void)psx_mod_call_guest(cpu, SFX_PLAY2, SFX_RETURN_SITE, 10, 10, 0, 0);
}

PSX_MOD_CONSTRUCTOR(tomba_register_quick_sort_plugin) {
    (void)psx_mod_register_function_entry_plugin(PLUGIN, ITEM_LIST_STEP, on_item_list_step);
}
