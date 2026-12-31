#pragma once
#include "gx9_hud.h"

static inline int gx9_valid_pair(int av, int tv)
{
    return av >= -64 && av <= 3072 && tv >= -1600 && tv <= 4096 && (av || tv);
}

static inline int gx9_manual_ev(int ma, int mt, int ua, int ut,
                                const gx9_live_exif_t *ex, int fallback)
{
    if (!gx9_valid_pair(ma, mt)) return fallback;
    if (!gx9_valid_pair(ua, ut)) {
        if (!ex->av_ok || !ex->tv_ok) return fallback;
        ua = ex->av_apex256;
        ut = ex->tv_apex256;
        if (!gx9_valid_pair(ua, ut)) return fallback;
    }
    int d = (ma + mt) - (ua + ut);
    int v = (d * 3 + (d < 0 ? -128 : 128)) / 256;
    return v < -15 ? -15 : v > 15 ? 15 : v;
}

/* GX9 1.5 AE: 0x04000ff8->0x0400238e/0x04002108->0x041998c6 (AE+0xc0 = i8 1/3 EV meter).
 * Scene Bv (AE+0x00) + Sv (AE+0x3c, rel ISO100, valid from -512..4096) - Av - Tv, APEX256. */
static inline int gx9_scene_ev(int bv,int sv,const gx9_live_exif_t *ex,int fallback)
{
    if (bv < -4096 || bv > 6144 || sv < -512 || sv > 4096 ||
        !ex->av_ok || !ex->tv_ok) return fallback;
    if (!gx9_valid_pair(ex->av_apex256,ex->tv_apex256)) return fallback;
    int d = bv + sv - ex->av_apex256 - ex->tv_apex256;
    int v = (d * 3 + (d < 0 ? -128 : 128)) / 256;
    return v < -15 ? -15 : v > 15 ? 15 : v;
}

static inline int gx9_oem_manual_ev(i8 oem_ev3, int bv, int sv,
                                    const gx9_live_exif_t *ex, int fallback)
{
    if (oem_ev3 >= -9 && oem_ev3 <= 9)
        return (int)oem_ev3;
    return gx9_scene_ev(bv, sv, ex, fallback);
}

static inline u8 gx9_flash_icon(u8 hw, u8 remap, u8 mode)
{
    if (!(hw & 4u) || mode >= 6u) return HUD_FLASH_OFF;
    /* 0x04018b60: nonzero selects the parity table, not a forced-off bit. */
    if (remap) mode &= 1u;
    return mode < 2 ? HUD_FLASH_AUTO : mode < 4 ? HUD_FLASH_ON : HUD_FLASH_SLOW;
}

/* Full firmware flash state mapper matching 0x04018b32 (is_flash_disabled) + 0x04018b54 (legacy helper). */
static inline u8 gx9_flash_icon_ex(u8 hw, u8 remap, u8 u_mode, u32 u_flags88)
{
    if ((u_flags88 & (1u << 20)) != 0u) return HUD_FLASH_OFF;
    return gx9_flash_icon(hw, remap, u_mode);
}

/* Exact GX9 v1.5 OEM Live View flash icon selector:
 *   - program.bin @ 0x0426b672 / 0x0426b6ea / 0x0401d518..0x0401d548:
 *     reads physical pop-up switch (0x0414a62e: ST_KS_EVT+0x30 bits 18..19) & hotshoe (0x04142f00: bit 20),
 *     checks recording (0x041a7d1c) & inhibit (0x0613b661==2), writes live icon code to ST_S2+0x480 (0x06138110).
 *   - postboot1.bin @ 0x048a87fe (called from 0x048ad5d4) + table 0x04a8d66a + red-eye helper 0x048a87c2:
 *     reads *(u8 *)(0x07fd3ca0+0x490) == *(u8 *)0x06138110 & recording (+0x531 == ST_S2+0x521):
 *       recording != 0 or code in {4, 5} -> 0x1808 (HUD_FLASH_OFF)
 *       code in {0, 1, 9, 16}            -> 0x1790 / 0x1791 (HUD_FLASH_AUTO)
 *       code in {2, 6, 7, 15}            -> 0x1792 / 0x1793 (HUD_FLASH_ON)
 *       code in {3, 8, 10, 14}           -> 0x1794 / 0x1795 (HUD_FLASH_SLOW)
 *       unknown                          -> HUD_FLASH_OFF (fail-safe) */
static inline u8 gx9_flash_icon_oem(u8 s2_flash_code, u8 recording)
{
    if (recording) return HUD_FLASH_OFF;
    switch (s2_flash_code) {
    case 0u:
    case 1u:
    case 9u:
    case 16u:
        return HUD_FLASH_AUTO;
    case 2u:
    case 6u:
    case 7u:
    case 15u:
        return HUD_FLASH_ON;
    case 3u:
    case 8u:
    case 10u:
    case 14u:
        return HUD_FLASH_SLOW;
    case 4u:
    case 5u:
    default:
        return HUD_FLASH_OFF;
    }
}

/* Clamp live WB shift from GX9_ST_S2+0x490/+0x492 (valid OEM range -9..+9; sentinel/garbage -> 0). */
static inline i8 gx9_wb_shift_clamp(int raw)
{
    return (raw >= -9 && raw <= 9) ? (i8)raw : 0;
}

/* Format OEM WB shift axes (A>0 / B<0, G>0 / M<0) into 0..2 compact strings. Zero -> empty (zero residual). */
static inline int gx9_wb_shift_fmt(i8 ab, i8 gm, char line1[6], char line2[6])
{
    line1[0] = '\0';
    line2[0] = '\0';
    ab = gx9_wb_shift_clamp((int)ab);
    gm = gx9_wb_shift_clamp((int)gm);
    int n = 0;
    if (ab != 0) {
        char *dst = (n == 0) ? line1 : line2;
        int mag = (ab > 0) ? (int)ab : -(int)ab;
        dst[0] = (ab > 0) ? 'A' : 'B';
        dst[1] = (char)('0' + mag);
        dst[2] = '\0';
        n++;
    }
    if (gm != 0) {
        char *dst = (n == 0) ? line1 : line2;
        int mag = (gm > 0) ? (int)gm : -(int)gm;
        dst[0] = (gm > 0) ? 'G' : 'M';
        dst[1] = (char)('0' + mag);
        dst[2] = '\0';
        n++;
    }
    return n;
}

/* Compact 32-bit digest of all non-level HUD fields so flash/WB/exposure changes repaint immediately. */
static inline u32 gx9_hud_state_sig(const gx9_hud_state_t *st)
{
    if (!st) return 0u;
    u32 h = 2166136261u;
    #define GX9_HUD_HASH_U32(v) do { h ^= (u32)(v); h *= 16777619u; } while (0)
    GX9_HUD_HASH_U32((u32)st->lut_enabled | ((u32)st->wm_enabled << 8) |
                     ((u32)st->bat_pct << 16) | ((u32)(u8)st->ev_thirds << 24));
    GX9_HUD_HASH_U32((u32)st->show_lut_badge | ((u32)st->mode_kind << 8) |
                     ((u32)st->is_mf << 16) | ((u32)st->qual_mode << 24));
    GX9_HUD_HASH_U32((u32)st->flash_mode | ((u32)st->meter_mode << 8) |
                     ((u32)st->is_stabilized << 16) | ((u32)st->hud_grid << 24));
    GX9_HUD_HASH_U32((u32)(u8)st->wb_ab | ((u32)(u8)st->wb_gm << 8) |
                     ((u32)st->fn_drawer_open << 16) | ((u32)st->preserve_fn << 24));
    GX9_HUD_HASH_U32((u32)st->level_style | ((u32)(st->level_valid ? 1u : 0u) << 8));
    GX9_HUD_HASH_U32(st->shots_left);
    GX9_HUD_HASH_U32((u32)(u16)st->exif.av_apex256 | ((u32)(u16)st->exif.tv_apex256 << 16));
    GX9_HUD_HASH_U32(st->exif.iso ^ ((u32)st->exif.av_ok << 28) ^ ((u32)st->exif.tv_ok << 29) ^ ((u32)st->exif.iso_ok << 30));
    for (u32 i = 0u; i < 4u && st->mode_str[i]; i++) GX9_HUD_HASH_U32((u8)st->mode_str[i]);
    for (u32 i = 0u; i < 6u && st->af_str[i]; i++)   GX9_HUD_HASH_U32((u8)st->af_str[i]);
    for (u32 i = 0u; i < 8u && st->wb_str[i]; i++)   GX9_HUD_HASH_U32((u8)st->wb_str[i]);
    for (u32 i = 0u; i < 8u && st->clock_str[i]; i++) GX9_HUD_HASH_U32((u8)st->clock_str[i]);
    for (u32 i = 0u; i < 28u && st->film_name[i]; i++) GX9_HUD_HASH_U32((u8)st->film_name[i]);
    #undef GX9_HUD_HASH_U32
    return h;
}

/* Dual-buffer Q-Menu modal hysteresis step:
 *   - is_swap_hook=1 (gx9_hud_before on freshly rendered incoming): primary is newest frame.
 *   - is_swap_hook=0 (gx9_ldr_step on front): peek other so touch-open on back buffer yields on frame 0.
 *   - When exiting modal, requires clean confirmation frames before dropping modal (prevents mid-close tearing),
 *     yet never deadlocks even if Panasonic only redraws front once after closing Q-Menu. */
static inline u8 gx9_qmenu_modal_step(u8 prev_modal, u8 d_primary, u8 d_other,
                                      int is_swap_hook, u8 *clear_streak)
{
    if (d_primary) {
        if (clear_streak) *clear_streak = 0u;
        return 1u;
    }
    if (!prev_modal) {
        if (!is_swap_hook && d_other) {
            if (clear_streak) *clear_streak = 0u;
            return 1u;
        }
        if (clear_streak) *clear_streak = 0u;
        return 0u;
    }
    /* prev_modal == 1 && d_primary == 0: primary buffer is clean. */
    if (!d_other) {
        /* Both OSD0 and OSD1 are clean -> exit immediately without tearing! */
        if (clear_streak) *clear_streak = 0u;
        return 0u;
    }
    /* Primary is clean while other still holds old Q-Menu frame: debounce cleanly. */
    u8 thresh = is_swap_hook ? 2u : 3u;
    u8 st = clear_streak ? (u8)(*clear_streak + 1u) : thresh;
    if (st >= thresh) {
        if (clear_streak) *clear_streak = 0u;
        return 0u;
    }
    if (clear_streak) *clear_streak = st;
    return 1u;
}

static inline u8 gx9_meter_icon(u8 mode)
{
    return mode == 0 ? HUD_METER_SPOT : mode == 2 ? HUD_METER_CENTER : HUD_METER_MULTI;
}

static inline void gx9_read_dials(volatile u8 *evt, int *front, int *rear)
{
    /* 0x041b51a2..51b6: independent signed deltas. Keep the two
       channels that RC1 collapsed separate. Prefer a dedicated delta
       over a duplicated legacy pulse, never add the two together. */
    int primary=(i8)evt[0x3d], secondary=(i8)evt[0x3f], aux=(i8)evt[0x40];
    *front = aux ? aux : primary;
    *rear = secondary;
    /* 0x041b5000 also reports 3d via button bank 26/27. */
    if(primary)for(unsigned i=3;i<16;i+=4)evt[i]&=(u8)~0x0cu;
    evt[0x3d] = evt[0x3f] = evt[0x40] = 0;
    for (unsigned i = 0x10; i <= 0x1c; i += 4)
        evt[i] &= (u8)~GX9_K_DIAL_BANK_MASK;
}

static inline u8 gx9_qmenu_visible(u32 upper, u32 lower, u8 recent)
{
    return (upper >= 12 && lower >= 10) || (recent && lower >= 8);
}

/* P2: Bottom-edge swipe-up spirit level mode cycle (EDGE -> 2D -> OFF -> EDGE) */
enum {
    GX9_LEVEL_MODE_OFF  = 0u,
    GX9_LEVEL_MODE_EDGE = 1u,
    GX9_LEVEL_MODE_2D   = 2u
};

static inline u8 gx9_level_mode_cycle(u8 cur)
{
    if (cur == GX9_LEVEL_MODE_EDGE) return GX9_LEVEL_MODE_2D;
    if (cur == GX9_LEVEL_MODE_2D)   return GX9_LEVEL_MODE_OFF;
    return GX9_LEVEL_MODE_EDGE;
}

typedef struct {
    u8  active; /* 1 = tracking touch started inside bottom bezel */
    u8  armed;  /* 1 = upward swipe threshold reached; waits for finger lift to trigger once */
    u8  fired;  /* 1 = already triggered for this touch sequence */
    u8  pad;
    i16 x0;
    i16 y0;
} gx9_bot_swipe_t;

/* Bottom-edge swipe-up gesture detector for P2:
 *   - Guard zone: y >= 434 (bottom 46px strip), x in [80 .. (fn_open ? 690 : 780)]
 *     (strictly clear of top/left/right gestures, native Fn tabs, and center Touch-AF/Touch-Shutter).
 *   - Cancels on downward/horizontal drag.
 *   - Fires EXACTLY ONCE on finger lift (st == 2 or st == 0) when upward travel >= 48px and vertically dominant. */
static inline int gx9_bot_swipe_feed(volatile gx9_bot_swipe_t *g, u32 st, int x, int y,
                                     int fn_open, int *swallow_out)
{
    if (swallow_out) *swallow_out = 0;
    if (!g) return 0;
    if (st == 1u) {
        g->active = 0u;
        g->armed  = 0u;
        g->fired  = 0u;
        int xmax = fn_open ? 690 : 780;
        if (y >= 434 && x >= 80 && x <= xmax) {
            g->active = 1u;
            g->x0 = (i16)x;
            g->y0 = (i16)y;
            if (swallow_out) *swallow_out = 1;
        }
        return 0;
    }
    if (!g->active) return 0;
    int dx  = x - (int)g->x0;
    int adx = (dx < 0) ? -dx : dx;
    int up  = (int)g->y0 - y;
    if (st == 3u) {
        if (up < -24 || (adx > 72 && adx > up)) {
            g->active = 0u;
            g->armed  = 0u;
            return 0;
        }
        g->armed = (up >= 48 && adx <= 96 && up >= adx * 2) ? 1u : 0u;
        if (swallow_out) *swallow_out = 1;
        return 0;
    }
    if (st == 2u || st == 0u) {
        int ok = (st == 2u) ? (up >= 48 && adx <= 96 && up >= adx * 2) : (g->armed != 0u);
        int trig = 0;
        if (!g->fired && ok) {
            g->fired = 1u;
            trig = 1;
        }
        g->active = 0u;
        g->armed  = 0u;
        if (swallow_out) *swallow_out = 1;
        return trig;
    }
    return 0;
}

/* Only arm on a real Fn1 up/down press. No catch-up bursts after a delayed UI tick. */
typedef struct {
    u32 since, last;
    int direction;
} gx9_strength_hold_t;

static inline int gx9_strength_repeat(gx9_strength_hold_t *hold, u32 now,
                                      u32 keys, int edge, int active)
{
    u32 arrows = keys & (GX9_K_UP | GX9_K_DOWN);
    int dir = arrows == GX9_K_UP ? -1 : arrows == GX9_K_DOWN ? 1 : 0;
    if (!active || !dir || (keys & (GX9_K_SHUTTER_HALF | GX9_K_SHUTTER_FULL |
                                    GX9_K_LEFT | GX9_K_RIGHT))) {
        hold->direction = 0;
        return 0;
    }
    if (edge) {
        hold->direction = (dir == edge) ? dir : 0;
        hold->since = hold->last = now;
        return 0;
    }
    if (hold->direction != dir) {
        hold->direction = 0;
        return 0;
    }
    u32 elapsed = now - hold->since;
    if (elapsed < 350u || now - hold->last < (elapsed < 950u ? 90u : 50u)) return 0;
    hold->last = now;
    return dir;
}
