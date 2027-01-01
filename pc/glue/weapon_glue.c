/* Weapon shortcuts (docs/USER_GUIDE.md "Weapon shortcuts", docs/ARCHITECTURE.md "Input"): previous / next weapon (keys
 * 1 / 2, the d-pad's left / right) equip the bag's weapon before / after the one in the hand, in the inventory's
 * order (the lighter's slot first, then the grid left to right, top to bottom), round from the last to the first;
 * with none in the hand next gives the first, previous the last. Claire's lighter is never counted (equipable, but no
 * weapon); with the quick knife on the knife is not counted either, it has its own key.
 *
 * Quick lighter: bound to the Flashlight control key (pad_flashlight). Pressing it equips the lighter (item 55)
 * if present in the bag, and pressing it again puts it away or restores the previously equipped weapon.
 *
 * Aim-with-lighter: holding the aim button while the lighter is equipped temporarily draws the previous
 * (or first available) weapon, and restores the lighter once aim is released and the weapon is lowered. */
#include "../../decomp/include/ps2/veronica/prog/types.h"
#include "../../decomp/include/ps2/veronica/prog/main.h"
#include "../../decomp/include/ps2/veronica/prog/sub1.h"
#include "../../decomp/include/ps2/veronica/prog/item.h"
#include "../../decomp/include/ps2/veronica/prog/flag.h"
#include "../src/host/bindings.h"
#include "../src/host/cheat.h"

void host_log(const char* fmt, ...);
int pc_in_play(const BH_PWORK* p, int scope);   /* reload_glue.c */
int pc_weapon_at_rest(void);                    /* knife_glue.c */
int knife_busy(void);
int pc_quick_knife_on(void);                    /* host.c: the settings */
int pc_weapon_shortcuts_on(void);
void pc_weapon_load_started(void);              /* knife_glue.c: the inventory and map wait for the weapon load */
int pad_flashlight(void);                       /* pad.c: reused as quick lighter button */
extern PARTS parts_06b[24];

#define KNIFE 8                                 /* item 8 "Combat Knife" (knife_glue.c) */
#define LIGHTER 55                              /* item 55, the lighter (itemview.c LighterOpen) */
#define AIM_BIT 0x10u                           /* virtual pad bit for Aim (R1) */
#define ID(v) ((int)((v) >> 16 & 0xFF))         /* item id without the ammo kind (WeaponSet's switch) */

static int pending, pending_t;                  /* -1 previous, 1 next, 0 none */
static unsigned int was_keys;
static int was_lighter_key;
static int lighter_pending;
static int prev_wpn_slot, prev_wpn_id;
static int lighter_aim_active;                  /* 1 while weapon is temporarily drawn for aiming */

static unsigned int* inv(void) { return &sys->itm[(sys->ply_id & 3) * 16]; }
static int bag_n(void) { return (sys->gm_flg & 0x8000000) ? 11 : 9; }   /* [1] the lighter's slot, [2..] the grid */
static int weapon(int id) { return id > 0 && id < 156 && (itemdata[id].type & 0x1) && id != LIGHTER && !(id == KNIFE && pc_quick_knife_on()); }   /* equipable (ItemCommand's EQUIP) */

/* the bag slot (1..bag_n) of the weapon dir (-1, 1) from the one in the hand, round; 0 none other */
static int cycle(int dir)
{
    unsigned int* iv = inv();
    int n = bag_n(), at = iv[0] >= 1 && iv[0] <= (unsigned int)n ? (int)iv[0] : dir > 0 ? 0 : n + 1;
    for (int k = 1; k <= n; k++) {
        int i = ((at - 1 + dir * k) % n + n) % n + 1;
        if (i == (int)iv[0]) break;   /* round to the one in the hand */
        if (weapon(ID(iv[i]))) return i;
    }
    return 0;
}

static int find_lighter(void)
{
    unsigned int* iv = inv();
    int n = bag_n();
    for (int i = 1; i <= n; i++) {
        if (ID(iv[i]) == LIGHTER) return i;
    }
    return 0;
}

static int find_best_weapon(void)
{
    unsigned int* iv = inv();
    int n = bag_n();
    if (prev_wpn_id && prev_wpn_id != LIGHTER) {
        if (prev_wpn_slot >= 1 && prev_wpn_slot <= n && ID(iv[prev_wpn_slot]) == prev_wpn_id) return prev_wpn_slot;
        for (int i = 1; i <= n; i++) {
            if (ID(iv[i]) == prev_wpn_id) return i;
        }
    }
    for (int i = 1; i <= n; i++) {
        if (weapon(ID(iv[i]))) return i;
    }
    for (int i = 1; i <= n; i++) {
        int id = ID(iv[i]);
        if (id > 0 && id < 156 && (itemdata[id].type & 0x1) && id != LIGHTER) return i;
    }
    return 0;
}

static void toggle_lighter(void)
{
    unsigned int* iv = inv();
    int lslot = find_lighter();
    if (!lslot) return;
    if (iv[0] == (unsigned int)lslot) {
        /* lighter is currently equipped: restore previous weapon or unequip */
        int to = 0, n = bag_n();
        if (prev_wpn_id && prev_wpn_id != LIGHTER) {
            if (prev_wpn_slot >= 1 && prev_wpn_slot <= n && ID(iv[prev_wpn_slot]) == prev_wpn_id) to = prev_wpn_slot;
            else {
                for (int i = 1; i <= n; i++) {
                    if (ID(iv[i]) == prev_wpn_id) { to = i; break; }
                }
            }
        }
        if (!to) to = lslot;   /* calling WeaponSet on the same slot unequips it */
        if (to != lslot && ID(iv[to]) == 10) parts_06b[17].anim = bhCkFlg(sys->ev_flg, 74) ? 12 : 11;
        swork.pip = S32(iv);
        WeaponSet(to, to);
        pc_weapon_load_started();
        prev_wpn_slot = 0;
        prev_wpn_id = 0;
        lighter_aim_active = 0;
    } else {
        /* equip the lighter and remember what was in hand */
        prev_wpn_slot = (int)iv[0];
        prev_wpn_id = prev_wpn_slot ? ID(iv[prev_wpn_slot]) : 0;
        swork.pip = S32(iv);
        WeaponSet(lslot, lslot);
        pc_weapon_load_started();
        lighter_aim_active = 0;
    }
}

/* pad.c, each pad report: the shortcuts take their inputs (our player in play with the weapon down; not while the
   quick knife has the hand or noclip flies) */
int wpn_take_ok(void)
{
    return pc_weapon_shortcuts_on() && sys && plp && pc_in_play(plp, 0) && plp->mode1 == 0 && !knife_busy() && g_cheat.noclip != 2;
}

static void equip(int dir)
{
    unsigned int* iv = inv();
    int at = cycle(dir), id = ID(iv[at]);
    if (!at) return;   /* none other meanwhile */
    host_log("weapons: %s: item %d (bag slot %d, count %u) for item %d\n", dir > 0 ? "next" : "previous", id, at, iv[at] & 0xFFFF,
             iv[0] ? ID(iv[iv[0]]) : 0);
    /* the sniper rifle's scope state (ev_flg 74) goes through the command list's sprite (WeaponSet reads
       parts_06b[17].anim, ItemCommand sets it from the flag): kept as it is */
    if (id == 10) parts_06b[17].anim = bhCkFlg(sys->ev_flg, 74) ? 12 : 11;
    swork.pip = S32(iv);
    WeaponSet(at, at);   /* as the inventory: weapon number, equipped slot, weapon file load, motion reset */
    pc_weapon_load_started();
    lighter_aim_active = 0;
}

static void request(int dir)
{
    if (!cycle(dir)) {
        host_log("weapons: %s: no other weapon in the bag\n", dir > 0 ? "next" : "previous");
        return;
    }
    pending = dir;
    pending_t = 15;   /* game frames: a press just before the weapon is down counts */
}

void wpn_game_exit(void) { pending = 0; lighter_pending = 0; prev_wpn_slot = 0; prev_wpn_id = 0; lighter_aim_active = 0; }

/* knife_pad (pad.c bhSetPad), after the quick knife */
void wpn_pad(void)
{
    unsigned int keys = 0, press;
    unsigned int* iv;
    int n, lkey, aim_held, cur_id;
    if (!sys || !plp) return;

    iv = inv();
    cur_id = iv[0] ? ID(iv[iv[0]]) : 0;
    aim_held = (sys->pad_ps & AIM_BIT) != 0;

    /* Auto-draw weapon when aiming while holding the lighter */
    if (!lighter_aim_active) {
        if (aim_held && cur_id == LIGHTER && pc_in_play(plp, 0) && !knife_busy() && g_cheat.noclip != 2) {
            int to = find_best_weapon();
            if (to) {
                prev_wpn_slot = to;
                prev_wpn_id = ID(iv[to]);
                if (prev_wpn_id == 10) parts_06b[17].anim = bhCkFlg(sys->ev_flg, 74) ? 12 : 11;
                swork.pip = S32(iv);
                WeaponSet(to, to);
                pc_weapon_load_started();
                lighter_aim_active = 1;
            }
        }
    } else {
        if (!pc_in_play(plp, 0) || plp->hp <= 0 || cur_id == LIGHTER) {
            lighter_aim_active = 0;
        } else if (!aim_held && pc_weapon_at_rest() && !knife_busy()) {
            int lslot = find_lighter();
            if (lslot) {
                swork.pip = S32(iv);
                WeaponSet(lslot, lslot);
                pc_weapon_load_started();
            }
            lighter_aim_active = 0;
        }
    }

    /* quick lighter on the Flashlight key */
    lkey = pad_flashlight();
    if (lkey && !was_lighter_key && pc_in_play(plp, 0) && g_cheat.noclip != 2) {
        if (find_lighter()) lighter_pending = 15;
    }
    was_lighter_key = lkey;
    if (lighter_pending) {
        if (!pc_in_play(plp, 0) || --lighter_pending < 0) {
            lighter_pending = 0;
        } else if (pc_weapon_at_rest() && !knife_busy()) {
            toggle_lighter();
            lighter_pending = 0;
        }
    }

    for (n = 0; n < WPN_KEYS; n++) if (pad_wpn_key(n)) keys |= 1u << n;
    press = keys & ~was_keys;
    was_keys = keys;
    /* only presses the shortcuts took (elsewhere the d-pad was the game's: a turn, aiming) */
    if (g_wpn_take && press) request(press & 1 ? -1 : 1);   /* (both at once: previous) */
    if (!pending) return;
    if (!pc_weapon_shortcuts_on() || !pc_in_play(plp, 0) || --pending_t < 0) {
        host_log("weapons: %s dropped (%s)\n", pending > 0 ? "next" : "previous", pending_t < 0 ? "not at rest in time" : "no longer in play");
        pending = 0;
    } else if (pc_weapon_at_rest() && !knife_busy()) {
        equip(pending);
        pending = 0;
    }
}

int pc_debug_coords(int* stg, int* room, float* x, float* y, float* z)
{
    if (!sys || !plp) return 0;
    *stg = sys->stg_no;
    *room = sys->rom_no;
    *x = plp->px;
    *y = plp->py;
    *z = plp->pz;
    return 1;
}
