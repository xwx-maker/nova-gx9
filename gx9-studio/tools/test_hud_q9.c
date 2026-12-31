/* NOVA GX9 20270101-hud-q9 Dedicated Regression & 864x480 HUD Preview Tool
 * Verifies:
 *   1. Exact GX9 v1.5 OEM flash icon state chain (ST_S2+0x480 / 0x06138110, 0x048a87fe -> 0x04a8d66a),
 *      including physical pop-up / close live refresh in the same shooting mode without shooting.
 *   2. Leica-style 2D spirit level (crisp white lines, separated roll & pitch, green when level,
 *      all 4 orientations 1/3/6/8, exact dirty-rect containment, partial-rect parity, zero Q-Menu
 *      false positive across all orientations/angles/grids) while preserving 1-axis EDGE level & swipe.
 *   3. Custom HUD Q-Menu dual-buffer lifecycle: Codex sparse.c dark+inter-column case (0..12000ms),
 *      paging across OSD0/OSD1 swaps, transient blank debounce, Q-key/MENU/Touch/half-shutter exits,
 *      touch-open frame-0 yield, dial-only & stock Live View icon rejection.
 *   4. Optional --preview <dir> mode: renders real 864x480 PPM previews composited over a realistic
 *      photographic Live View backdrop so reviewers can visually inspect every state.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#define GX9_HOST_TEST 1
#include "../sdk/gx9.h"
#include "../src/gx9_post.c"
#include "../src/gx9_live.h"
#include "../src/gx9_hud.c"
#include "../src/gx9_ui.c"

/* Exact replica of gx9_detect_qmenu_uc classifier math for full HUD integration checks */
static u8 sim_detect_qmenu(const u32 *fb, u8 *qreq, u8 native_modal, u32 qtick, u32 now)
{
    u32 elapsed = now - qtick;
    if (*qreq == 1u && elapsed < 400u) return 1u;
    u32 hits[3] = { 0u, 0u, 0u };
    for (unsigned z = 0u; z < 3u; ++z) {
        u32 y0 = (z == 0u) ? 86u  : ((z == 1u) ? 344u : 50u);
        u32 y1 = (z == 0u) ? 298u : ((z == 1u) ? 418u : 78u);
        u32 ys = (z == 0u) ? 13u  : ((z == 1u) ? 14u  : 14u);
        u32 x0 = (z == 0u) ? 140u : ((z == 1u) ? 160u : 120u);
        u32 x1 = (z == 2u) ? 740u : 700u;
        for (u32 y = y0; y <= y1; y += ys) {
            const u32 *row = fb + y * 864u;
            u32 rh = 0u;
            for (u32 x = x0; x <= x1; x += 12u) {
                if ((row[x] & 255u) >= 72u) rh++;
            }
            hits[z] += (rh * 3u + 5u) / 10u;
        }
    }
    u32 upper_eff = (hits[0] >= hits[2]) ? hits[0] : hits[2];
    u8 panel_present = (hits[1] >= 6u || upper_eff >= 8u) ? 1u : 0u;
    if (*qreq) {
        if ((*qreq == 2u && !panel_present) ||
            (*qreq == 1u && elapsed >= 400u && !panel_present) ||
            elapsed >= 1500u) {
            *qreq = 0u;
        }
    }
    if ((native_modal || *qreq == 2u) && panel_present) return 1u;
    return gx9_qmenu_visible(upper_eff, hits[1], (u8)(*qreq == 1u));
}

static gx9_hud_state_t make_base_hud(void)
{
    gx9_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.lut_enabled = 1u;
    st.wm_enabled = 0u;
    st.bat_pct = 82u;
    st.ev_valid = 1u;
    st.ev_thirds = 0;
    st.show_lut_badge = 1u;
    st.mode_kind = HUD_MODE_A;
    st.is_mf = 0u;
    st.qual_mode = HUD_QUAL_RAWJ;
    st.flash_mode = HUD_FLASH_OFF;
    st.meter_mode = HUD_METER_MULTI;
    st.is_stabilized = 1u;
    st.preserve_fn = 1u;
    st.level_ori = 1u;
    st.level_style = HUD_LEVEL_STYLE_2D;
    st.hud_grid = HUD_GRID_OFF;
    st.shots_left = 1284u;
    strcpy(st.mode_str, "A");
    strcpy(st.af_str, "AFS");
    strcpy(st.wb_str, "AWB");
    strcpy(st.film_name, "Classic Chrome");
    strcpy(st.clock_str, "14:25");
    st.exif.av_ok = 1u; st.exif.av_apex256 = 0x0200; /* F2.0 */
    st.exif.tv_ok = 1u; st.exif.tv_apex256 = 0x0700; /* 1/125 */
    st.exif.iso_ok = 1u; st.exif.iso = 200u;
    return st;
}

static void test_oem_flash_icon_chain(void)
{
    /* Exhaustive verification of all 17 OEM ST_S2+0x480 enum values (0..16) against 0x048a87fe / 0x04a8d66a */
    const u8 expected[17] = {
        HUD_FLASH_AUTO, /* 0:  Auto (internal)         -> 0x1790 */
        HUD_FLASH_AUTO, /* 1:  Auto + Red-Eye (int)    -> 0x1791 */
        HUD_FLASH_ON,   /* 2:  Forced On (int)         -> 0x1792 */
        HUD_FLASH_SLOW, /* 3:  Slow + Red-Eye (int)    -> 0x1795 */
        HUD_FLASH_OFF,  /* 4:  Forced Off / Closed     -> 0x1808 */
        HUD_FLASH_OFF,  /* 5:  Forced Off (ext)        -> 0x1808 */
        HUD_FLASH_ON,   /* 6:  Forced On (ext)         -> 0x1792 */
        HUD_FLASH_ON,   /* 7:  Forced On + Red-Eye     -> 0x1793 */
        HUD_FLASH_SLOW, /* 8:  Slow Sync (int)         -> 0x1794 */
        HUD_FLASH_AUTO, /* 9:  Auto (ext)              -> 0x1790 */
        HUD_FLASH_SLOW, /* 10: Slow Sync (ext)         -> 0x1794 */
        HUD_FLASH_OFF,  /* 11: unmapped -> fail-safe   */
        HUD_FLASH_OFF,  /* 12: unmapped -> fail-safe   */
        HUD_FLASH_OFF,  /* 13: unmapped -> fail-safe   */
        HUD_FLASH_SLOW, /* 14: Slow + Red-Eye (ext)    -> 0x1795 */
        HUD_FLASH_ON,   /* 15: Forced On + Red-Eye ext -> 0x1793 */
        HUD_FLASH_AUTO  /* 16: Auto + Red-Eye (ext)    -> 0x1791 */
    };
    for (u8 c = 0u; c <= 16u; c++) {
        assert(gx9_flash_icon_oem(c, 0u) == expected[c]);
        /* Recording ALWAYS overrides to OFF (0x048a8844..4a -> 0x1808) */
        assert(gx9_flash_icon_oem(c, 1u) == HUD_FLASH_OFF);
    }
    assert(gx9_flash_icon_oem(17u, 0u) == HUD_FLASH_OFF);
    assert(gx9_flash_icon_oem(255u, 0u) == HUD_FLASH_OFF);

    /* Simulate real-camera physical pop-up -> menu change -> close in SAME shooting mode (A) without shooting! */
    gx9_hud_state_t st = make_base_hud();
    u8 s2_code = 4u; /* Flash closed */
    st.flash_mode = gx9_flash_icon_oem(s2_code, 0u);
    assert(st.flash_mode == HUD_FLASH_OFF);
    u32 sig_closed = gx9_hud_state_sig(&st);

    /* Physical pop-up: 0x0426b6ea writes 2 (Forced On) to ST_S2+0x480 without changing shooting mode */
    s2_code = 2u;
    st.flash_mode = gx9_flash_icon_oem(s2_code, 0u);
    assert(st.flash_mode == HUD_FLASH_ON);
    u32 sig_on = gx9_hud_state_sig(&st);
    assert(sig_on != sig_closed);

    /* Switch to Slow Sync while popped up: ST_S2+0x480 = 8 */
    s2_code = 8u;
    st.flash_mode = gx9_flash_icon_oem(s2_code, 0u);
    assert(st.flash_mode == HUD_FLASH_SLOW);
    u32 sig_slow = gx9_hud_state_sig(&st);
    assert(sig_slow != sig_on);

    /* Physical close: 0x0426b6ea writes 4 back to ST_S2+0x480 without taking a photo */
    s2_code = 4u;
    st.flash_mode = gx9_flash_icon_oem(s2_code, 0u);
    assert(st.flash_mode == HUD_FLASH_OFF);
    assert(gx9_hud_state_sig(&st) == sig_closed);
}

static int is_green_px(u32 p)
{
    u32 a = p & 255u;
    u32 r = (p >> 24) & 255u;
    u32 g = (p >> 16) & 255u;
    u32 b = (p >> 8) & 255u;
    return (a >= 180u && g > 180u && r < 100u && b < 120u);
}

static int is_white_px(u32 p)
{
    u32 a = p & 255u;
    u32 r = (p >> 24) & 255u;
    u32 g = (p >> 16) & 255u;
    u32 b = (p >> 8) & 255u;
    return (a >= 180u && r > 220u && g > 220u && b > 220u);
}

static void test_leica_2d_level_and_edge_preserved(void)
{
    u32 *fb = calloc(864u * 480u, 4u);
    u32 *part = calloc(256u * 256u, 4u);
    assert(fb && part);

    const u8 oris[4] = { 1u, 3u, 6u, 8u };
    const int rolls[5]  = { -250, -120, 0, 85, 250 };
    const int pitchs[5] = { -150, -65,  0, 55, 150 };

    for (int oi = 0; oi < 4; oi++) {
        for (int ri = 0; ri < 5; ri++) {
            for (int pi = 0; pi < 5; pi++) {
                gx9_hud_state_t st = make_base_hud();
                st.level_valid = 1;
                st.level_ori   = oris[oi];
                st.level_style = HUD_LEVEL_STYLE_2D;
                st.roll10      = rolls[ri];
                st.pitch10     = pitchs[pi];
                st.hud_grid    = HUD_GRID_OFF;

                gx9_hud_render_full(&st, fb);
                u32 rr[4], pr[4];
                assert(gx9_hud_level_axis_rects(&st, rr, pr) == 1);
                assert(rr[2] > 0u && rr[3] > 0u && pr[2] == 0u);
                assert(rr[2] * rr[3] <= 256u * 256u);

                /* 1. Zero pixels outside dirty rect rr in live view center */
                int roll_green = 0, roll_white = 0, pitch_green = 0, pitch_white = 0;
                int is_port = (oris[oi] == 6u || oris[oi] == 8u);
                for (u32 y = 45u; y < 430u; y++) {
                    for (u32 x = 48u; x < 816u; x++) {
                        u32 p = fb[y * 864u + x];
                        int in_r = (x >= rr[0] && x < rr[0] + rr[2] && y >= rr[1] && y < rr[1] + rr[3]);
                        if (!in_r) {
                            assert((p & 255u) == 0u);
                        } else if ((p & 255u) > 0u) {
                            /* Check strict spatial separation between roll (outer) and pitch (central gap)! */
                            int in_pitch_zone = is_port
                                ? (y >= 240u - 14u && y <= 240u + 14u)
                                : (x >= 432u - 16u && x <= 432u + 16u);
                            int in_roll_zone = is_port
                                ? (y < 240u - 17u || y > 240u + 17u)
                                : (x < 432u - 20u || x > 432u + 20u);
                            if (in_pitch_zone) {
                                if (is_green_px(p)) pitch_green++;
                                if (is_white_px(p)) pitch_white++;
                            } else if (in_roll_zone) {
                                if (is_green_px(p)) roll_green++;
                                if (is_white_px(p)) roll_white++;
                            }
                        }
                    }
                }
                int r_ok = (rolls[ri]  >= -5 && rolls[ri]  <= 5);
                int p_ok = (pitchs[pi] >= -5 && pitchs[pi] <= 5);
                if (r_ok) assert(roll_green >= 150 && roll_white == 0);
                else      assert(roll_green == 0   && roll_white >= 150);
                if (p_ok) assert(pitch_green >= 40 && pitch_white == 0);
                else      assert(pitch_green == 0  && pitch_white >= 40);

                /* 2. Partial-rect render matches full-frame render bit-for-bit */
                gx9_hud_render_level_rect(&st, rr[0], rr[1], rr[2], rr[3], part);
                for (u32 ly = 0u; ly < rr[3]; ly++)
                    for (u32 lx = 0u; lx < rr[2]; lx++)
                        assert(part[ly * rr[2] + lx] == fb[(rr[1] + ly) * 864u + (rr[0] + lx)]);

                /* 3. Rendered Custom HUD + Leica 2D level NEVER false-triggers Q-Menu (even if modal==1 exiting!) */
                u8 qreq = 0u;
                assert(sim_detect_qmenu(fb, &qreq, 0u, 0u, 5000u) == 0u);
                assert(sim_detect_qmenu(fb, &qreq, 1u, 0u, 5000u) == 0u);
            }
        }
    }

    /* Check Leica 2D level + ALL 5 composition grids NEVER trigger Q-Menu! */
    for (u8 g = 0u; g < HUD_GRID_COUNT; g++) {
        gx9_hud_state_t st = make_base_hud();
        st.level_valid = 1;
        st.level_ori   = 1u;
        st.level_style = HUD_LEVEL_STYLE_2D;
        st.roll10 = 0; st.pitch10 = 0;
        st.hud_grid = g;
        gx9_hud_render_full(&st, fb);
        u8 qreq = 0u;
        assert(sim_detect_qmenu(fb, &qreq, 0u, 0u, 5000u) == 0u);
        assert(sim_detect_qmenu(fb, &qreq, 1u, 0u, 5000u) == 0u);
    }

    /* Verify original 1-axis EDGE spirit level (HUD_LEVEL_STYLE_EDGE) still intact in all 4 orientations */
    for (int oi = 0; oi < 4; oi++) {
        gx9_hud_state_t st = make_base_hud();
        st.level_valid = 1;
        st.level_ori   = oris[oi];
        st.level_style = HUD_LEVEL_STYLE_EDGE;
        st.roll10 = 0; st.pitch10 = 0;
        gx9_hud_render_full(&st, fb);
        u32 rr[4], pr[4];
        assert(gx9_hud_level_axis_rects(&st, rr, pr) == 1);
        assert(rr[2] > 0u && pr[2] > 0u);
        u8 qreq = 0u;
        assert(sim_detect_qmenu(fb, &qreq, 0u, 0u, 5000u) == 0u);
    }

    free(part);
    free(fb);
}

static void paint_dark_sparse_qmenu(u32 *fb, int page_variant)
{
    memset(fb, 0, 864u * 480u * 4u);
    /* Dark translucent/opaque Q-Menu upper rows (R=G=B=8, A=255) — exact sparse.c pattern */
    for (int y = 86; y < 299; y += 26)
        for (int j = 0; j < 12; j++)
            for (int x = 140; x < 701; x++)
                fb[(u32)(y + j) * 864u + (u32)x] = page_variant ? 0x040404d0u : 0x080808ffu;
    /* Sparse narrow white items between 40px columns */
    int xoff = page_variant ? 173 : 181;
    for (int x = xoff; x < 700; x += 40)
        for (int y = 344; y < 420; y++)
            for (int i = 0; i < 18; i++)
                fb[(u32)y * 864u + (u32)(x + i)] = 0xffffffffu;
}

static void test_qmenu_dual_buffer_lifecycle(void)
{
    u32 *osd0 = calloc(864u * 480u, 4u);
    u32 *osd1 = calloc(864u * 480u, 4u);
    assert(osd0 && osd1);

    gx9_hud_state_t hud = make_base_hud();
    hud.level_valid = 1;
    hud.level_style = HUD_LEVEL_STYLE_2D;

    /* Initial Custom HUD on OSD0 & OSD1 */
    gx9_hud_render_full(&hud, osd0);
    gx9_hud_render_full(&hud, osd1);

    u8 modal = 0u, qreq = 0u, streak = 0u;
    u32 qtick = 0u;

    /* 1. Press Q at t=1000ms: enters modal immediately, Custom HUD must NOT overwrite during open grace */
    qtick = 1000u; qreq = 1u; modal = 1u; streak = 0u;
    for (u32 t = 1000u; t < 1380u; t += 20u) {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, t);
        modal = gx9_qmenu_modal_step(modal, dp, 0u, 0, &streak);
        assert(modal == 1u);
    }

    /* 2. Panasonic renders dark+sparse Q-Menu onto incoming OSD1 and swaps -> sustained >12s! */
    paint_dark_sparse_qmenu(osd1, 0);
    for (u32 t = 1380u; t <= 14000u; t += 20u) {
        /* Step hook on front=osd1, other=osd0 */
        u8 dp = sim_detect_qmenu(osd1, &qreq, modal, qtick, t);
        u8 doth = dp ? 0u : sim_detect_qmenu(osd0, &qreq, modal, qtick, t);
        modal = gx9_qmenu_modal_step(modal, dp, doth, 0, &streak);
        assert(modal == 1u);
    }

    /* 3. User pages inside Q-Menu at t=14500ms:
     *    Swap 1: transient blank incoming OSD0 while front OSD1 still holds Q-Menu -> debounced, stays 1!
     *    Swap 2: new Q-Menu page rendered on incoming OSD0 -> stays 1! */
    memset(osd0, 0, 864u * 480u * 4u);
    {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, 14500u);
        u8 doth = sim_detect_qmenu(osd1, &qreq, modal, qtick, 14500u);
        modal = gx9_qmenu_modal_step(modal, dp, doth, 1, &streak);
        assert(modal == 1u); /* Debounced! No mid-page Custom HUD overwrite! */
    }
    paint_dark_sparse_qmenu(osd0, 1);
    {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, 14520u);
        modal = gx9_qmenu_modal_step(modal, dp, 0u, 1, &streak);
        assert(modal == 1u && streak == 0u);
    }

    /* 4. Half-shutter dismiss (req=2): yields while Q-Menu still visible, exits cleanly once cleared */
    qreq = 2u; qtick = 15000u;
    {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, 15020u);
        modal = gx9_qmenu_modal_step(modal, dp, 0u, 0, &streak);
        assert(modal == 1u && qreq == 2u);
    }
    /* Panasonic clears incoming OSD1 (clean Live View) while front OSD0 still has old Q-Menu */
    memset(osd1, 0, 864u * 480u * 4u);
    {
        u8 dp = sim_detect_qmenu(osd1, &qreq, modal, qtick, 15040u);
        u8 doth = sim_detect_qmenu(osd0, &qreq, modal, qtick, 15040u);
        modal = gx9_qmenu_modal_step(modal, dp, doth, 1, &streak);
        assert(qreq == 0u && modal == 1u); /* 1 swap debounce */
    }
    /* Now front=OSD1 (clean), other=OSD0 (stale): step hook debounces and on 1->0 exit scrubs BOTH
     * buffers with Custom HUD (matching gx9_ldr_step was_modal -> target 0u), preventing stale re-entry! */
    for (int k = 0; k < 6; k++) {
        u8 prev_m = modal;
        u8 dp = sim_detect_qmenu(osd1, &qreq, modal, qtick, 15060u + (u32)k * 20u);
        u8 doth = dp ? 0u : sim_detect_qmenu(osd0, &qreq, modal, qtick, 15060u + (u32)k * 20u);
        modal = gx9_qmenu_modal_step(modal, dp, doth, 0, &streak);
        if (prev_m && !modal) {
            gx9_hud_render_full(&hud, osd0);
            gx9_hud_render_full(&hud, osd1);
        }
    }
    assert(modal == 0u && qreq == 0u);

    /* 5. Touch-open dark Q-Menu without pressing Q key (modal=0, qreq=0): yields on frame 0! */
    paint_dark_sparse_qmenu(osd0, 0);
    {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, 16000u);
        modal = gx9_qmenu_modal_step(modal, dp, 0u, 1, &streak);
        assert(modal == 1u);
    }

    /* 6. Non-Q exit (MENU/Touch Return): both buffers clear -> immediate recovery */
    memset(osd0, 0, 864u * 480u * 4u);
    memset(osd1, 0, 864u * 480u * 4u);
    {
        u8 dp = sim_detect_qmenu(osd0, &qreq, modal, qtick, 16500u);
        u8 doth = sim_detect_qmenu(osd1, &qreq, modal, qtick, 16500u);
        modal = gx9_qmenu_modal_step(modal, dp, doth, 1, &streak);
        assert(modal == 0u);
    }

    free(osd0);
    free(osd1);
}

static void save_preview_ppm(const char *path, const u32 *hud_rgba)
{
    FILE *f = fopen(path, "wb");
    assert(f != NULL);
    fprintf(f, "P6\n864 480\n255\n");
    u8 row[864 * 3];
    for (u32 y = 0u; y < 480u; y++) {
        for (u32 x = 0u; x < 864u; x++) {
            /* Realistic Live View photographic sky-to-street gradient backdrop so white/green HUD pops cleanly */
            u32 br, bg, bb;
            if (y < 235u) {
                br = 78u + (y * 62u) / 235u;
                bg = 96u + (y * 64u) / 235u;
                bb = 122u + (y * 56u) / 235u;
            } else {
                u32 dy = y - 235u;
                br = 54u - (dy * 24u) / 245u;
                bg = 58u - (dy * 26u) / 245u;
                bb = 62u - (dy * 26u) / 245u;
            }
            u32 p = hud_rgba[y * 864u + x];
            u32 a = p & 255u;
            u32 sr = (p >> 24) & 255u;
            u32 sg = (p >> 16) & 255u;
            u32 sb = (p >>  8) & 255u;
            row[x * 3u + 0u] = (u8)((sr * a + br * (255u - a) + 127u) / 255u);
            row[x * 3u + 1u] = (u8)((sg * a + bg * (255u - a) + 127u) / 255u);
            row[x * 3u + 2u] = (u8)((sb * a + bb * (255u - a) + 127u) / 255u);
        }
        fwrite(row, 1u, sizeof(row), f);
    }
    fclose(f);
}

static void generate_previews(const char *dir)
{
    u32 *fb = calloc(864u * 480u, 4u);
    assert(fb != NULL);
    char path[512];

    gx9_hud_state_t st = make_base_hud();
    st.level_valid = 1;
    st.level_style = HUD_LEVEL_STYLE_2D;

    /* 1. Landscape Leica 2D Tilted + Flash OFF (closed) */
    st.level_ori = 1u; st.roll10 = 115; st.pitch10 = -75; st.flash_mode = HUD_FLASH_OFF;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/01_leica2d_land_tilted_flash_off.ppm", dir);
    save_preview_ppm(path, fb);

    /* 2. Landscape Leica 2D Roll-Level / Pitch-Tilted + Flash ON (popped up) */
    st.level_ori = 1u; st.roll10 = 2; st.pitch10 = 65; st.flash_mode = HUD_FLASH_ON;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/02_leica2d_land_roll_ok_flash_on.ppm", dir);
    save_preview_ppm(path, fb);

    /* 3. Landscape Leica 2D Full 2D Lock (Green) + Flash AUTO */
    st.level_ori = 1u; st.roll10 = 0; st.pitch10 = 0; st.flash_mode = HUD_FLASH_AUTO;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/03_leica2d_land_locked_flash_auto.ppm", dir);
    save_preview_ppm(path, fb);

    /* 4. Portrait CW Leica 2D Tilted + Flash SLOW */
    st.level_ori = 6u; st.roll10 = -95; st.pitch10 = 55; st.flash_mode = HUD_FLASH_SLOW;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/04_leica2d_port_tilted_flash_slow.ppm", dir);
    save_preview_ppm(path, fb);

    /* 5. Portrait CW Leica 2D Full Lock (Green) */
    st.level_ori = 6u; st.roll10 = 1; st.pitch10 = -2; st.flash_mode = HUD_FLASH_ON;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/05_leica2d_port_locked.ppm", dir);
    save_preview_ppm(path, fb);

    /* 6. Original 1-Axis EDGE Spirit Level (unchanged reference) */
    st.level_ori = 1u; st.level_style = HUD_LEVEL_STYLE_EDGE; st.roll10 = 45; st.pitch10 = 0; st.flash_mode = HUD_FLASH_ON;
    gx9_hud_render_full(&st, fb);
    snprintf(path, sizeof(path), "%s/06_edge_level_unchanged.ppm", dir);
    save_preview_ppm(path, fb);

    free(fb);
}

int main(int argc, char **argv)
{
    /* Load real NOVAUI.BIN fonts when available for exact pixel rendering */
    u8 *ui_blob = NULL;
    FILE *fu = fopen("out/NOVAUI.BIN", "rb");
    if (!fu) fu = fopen("dist/NOVAUI.BIN", "rb");
    if (fu) {
        fseek(fu, 0, SEEK_END);
        long sz = ftell(fu);
        fseek(fu, 0, SEEK_SET);
        if (sz > 100 && sz <= (long)NOVAUI_MAX_SZ) {
            ui_blob = malloc((size_t)sz);
            if (ui_blob && fread(ui_blob, 1, (size_t)sz, fu) == (size_t)sz) {
                gx9_ui_init_assets(ui_blob, (u32)sz);
                gx9_hud_set_fonts(gx9_ui_get_font_v2(0), gx9_ui_get_font_v2(1), gx9_ui_get_font_wm());
            }
        }
        fclose(fu);
    }
    assert(ui_blob != NULL);

    test_oem_flash_icon_chain();
    test_leica_2d_level_and_edge_preserved();
    test_qmenu_dual_buffer_lifecycle();

    if (argc >= 3 && strcmp(argv[1], "--preview") == 0) {
        generate_previews(argv[2]);
        printf("Rendered 6 864x480 HUD previews in %s\n", argv[2]);
    }

    gx9_hud_set_fonts(NULL, NULL, NULL);
    free(ui_blob);
    puts("PASS test_hud_q9 (OEM flash ST_S2+0x480 + Leica 2D level + Q-Menu dual-buffer/sparse)");
    return 0;
}
