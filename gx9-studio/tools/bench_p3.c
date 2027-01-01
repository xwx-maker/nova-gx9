/* NOVA GX9 20270101-p3-g10 Photo Rendering & OSD Benchmark (Host Reproducible)
 * Measures exact CPU wall time (ms) and pixel checksums (FNV-1a) for:
 *   1. Small Film Grain (S-MD) on full 20MP band (5184 x 1944 = 10.08M px, x2 = 20.16M px)
 *   2. Large Film Grain (L-MD) on full 20MP band (5184 x 1944)
 *   3. Gallery Frame Rescaler (Fuji White, 5184 x 1944 NV16)
 *   4. Radial Vignette + Cool Edge (vig=-5, cool=3, 5184 x 1944 NV16)
 *   5. Cinema Halation (level=5, 5184 x 1944 NV16)
 *   6. Full Combined Photo Pipeline (Gallery + Grain + Vignette + Watermark, 2 bands)
 *   7. OSD Minimalist HUD Full-Frame Band Render (30 x 16-row bands, Leica 2D level + grid)
 *   8. OSD Partial 2D Spirit Level Rect Render (Leica 2D tilted & locked)
 *   9. OSD Q-Menu Classifier (gx9_detect_qmenu_uc dense 3-zone scan)
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <assert.h>

#define GX9_HOST_TEST 1
#include "../sdk/gx9.h"
#include "../src/gx9_post.c"
#include "../src/gx9_grain.c"
#include "../src/gx9_live.h"
#include "../src/gx9_hud.c"
#include "../src/gx9_ui.c"

static double now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec * 1000.0 + (double)ts.tv_nsec * 1e-6;
}

static u32 hash_bytes(const u8 *p, size_t n)
{
    u32 h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static u32 hash_u32(const u32 *p, size_t n)
{
    u32 h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static void fill_scene(u8 *y, u8 *c, u32 w, u32 h)
{
    for (u32 r = 0u; r < h; r++) {
        u8 *ry = y + (size_t)r * w;
        u8 *rc = c + (size_t)r * w;
        for (u32 x = 0u; x < w; x++) {
            u32 v = ((r * 3u + x * 5u) ^ (r * 11u)) & 0xffu;
            ry[x] = (u8)(20u + (v * 225u) / 255u);
        }
        for (u32 x = 0u; x < w; x += 2u) {
            rc[x]      = (u8)(signed char)(((int)((r + x) % 90u)) - 45);
            rc[x + 1u] = (u8)(signed char)(((int)((r * 2u + x) % 90u)) - 45);
        }
    }
}

int main(int argc, char **argv)
{
    int iters_photo = 3;
    int iters_hud   = 200;
    if (argc >= 2 && strcmp(argv[1], "--quick") == 0) {
        iters_photo = 1;
        iters_hud   = 60;
    }

    /* Load real NOVAUI.BIN fonts */
    u8 *ui_blob = NULL;
    FILE *fu = fopen("dist/NOVAUI.BIN", "rb");
    if (!fu) fu = fopen("out/NOVAUI.BIN", "rb");
    assert(fu != NULL);
    fseek(fu, 0, SEEK_END);
    long sz = ftell(fu);
    fseek(fu, 0, SEEK_SET);
    ui_blob = malloc((size_t)sz);
    assert(ui_blob && fread(ui_blob, 1, (size_t)sz, fu) == (size_t)sz);
    fclose(fu);
    gx9_ui_init_assets(ui_blob, (u32)sz);
    gx9_hud_set_fonts(gx9_ui_get_font_v2(0), gx9_ui_get_font_v2(1), gx9_ui_get_font_wm());
    gx9_post_set_aa_font(gx9_ui_get_font_wm());
    gx9_post_set_m43_mask(gx9_ui_get_m43_mask());

    const u32 W = 5184u, FULL_H = 3888u, BH = 1944u;
    const size_t band_sz = (size_t)W * BH;
    u8 *src_y = malloc(band_sz);
    u8 *src_c = malloc(band_sz);
    u8 *dst_y = malloc(band_sz);
    u8 *dst_c = malloc(band_sz);
    assert(src_y && src_c && dst_y && dst_c);
    fill_scene(src_y, src_c, W, BH);

    printf("NOVA GX9 bench_p3 (20MP band=%ux%u, photo_iters=%d, hud_iters=%d)\n",
           W, BH, iters_photo, iters_hud);

    /* 1. Grain Small (S-MD, cls=4) */
    gx9_grain_exposure(0, 400u, 1);
    double t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        assert(gx9_grain_apply_band(src_y, dst_y, W, BH, W, GX9_GRAIN_S_MED, 4u, 0x12345678u) == 0);
    }
    double ms_grain_s = (now_ms() - t0) / (double)iters_photo;
    u32 h_grain_s = hash_bytes(dst_y, band_sz);
    printf("  grain_small_band : %8.2f ms/band  (hash=0x%08x)\n", ms_grain_s, h_grain_s);

    /* 2. Grain Large (L-MD, cls=4) */
    t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        assert(gx9_grain_apply_band(src_y, dst_y, W, BH, W, GX9_GRAIN_L_MED, 4u, 0x12345678u) == 0);
    }
    double ms_grain_l = (now_ms() - t0) / (double)iters_photo;
    u32 h_grain_l = hash_bytes(dst_y, band_sz);
    printf("  grain_large_band : %8.2f ms/band  (hash=0x%08x)\n", ms_grain_l, h_grain_l);

    /* 3. Gallery Frame Rescaler (Fuji White, 2-band sym) */
    gx9_wm_cfg_t wm;
    memset(&wm, 0, sizeof(wm));
    wm.enabled = 1u; wm.style = WM_STYLE_FUJI_WHITE; wm.pos = WM_POS_BR;
    wm.content = WM_CONTENT_GX9_FILM; wm.size = WM_SIZE_MEDIUM;
    wm.ap_idx = WM_EXIF_AUTO; wm.tv_idx = WM_EXIF_AUTO; wm.iso_idx = WM_EXIF_AUTO;
    gx9_gallery_geom_t geom;
    gx9_post_calc_gallery_orient(W, FULL_H, &wm, 0, 1, WM_ORIENT_LANDSCAPE, &geom);
    assert(geom.active);
    t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        assert(gx9_post_render_gallery_band(src_y, src_c, W, 0u, BH,
                                            dst_y, dst_c, 0u, W, BH, W,
                                            0u, FULL_H, &wm, &geom) == 1);
    }
    double ms_gal = (now_ms() - t0) / (double)iters_photo;
    u32 h_gal = hash_bytes(dst_y, band_sz) ^ hash_bytes(dst_c, band_sz);
    printf("  gallery_band     : %8.2f ms/band  (hash=0x%08x)\n", ms_gal, h_gal);

    /* 4. Radial Vignette + Cool Edge (vig=-5, cool=3) */
    t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        memcpy(dst_y, src_y, band_sz);
        memcpy(dst_c, src_c, band_sz);
        gx9_post_apply_vignette_ex_yuv(dst_y, dst_c, 0u, W, BH, W, 0u, FULL_H, -5, 3);
    }
    double ms_vig = (now_ms() - t0) / (double)iters_photo;
    u32 h_vig = hash_bytes(dst_y, band_sz) ^ hash_bytes(dst_c, band_sz);
    printf("  vignette_cool    : %8.2f ms/band  (hash=0x%08x)\n", ms_vig, h_vig);

    /* 5. Halation (level=5) */
    t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        memcpy(dst_y, src_y, band_sz);
        memcpy(dst_c, src_c, band_sz);
        gx9_post_apply_halation_yuv(dst_y, dst_c, 0u, W, BH, W, 5);
    }
    double ms_hal = (now_ms() - t0) / (double)iters_photo;
    u32 h_hal = hash_bytes(dst_y, band_sz) ^ hash_bytes(dst_c, band_sz);
    printf("  halation_band    : %8.2f ms/band  (hash=0x%08x)\n", ms_hal, h_hal);

    /* 6. Combined Photo Band (Gallery + Grain S-MD + Vignette -5/3 + Watermark) */
    gx9_live_exif_t ex = { 0x0200, 0x0700, 400u, 2000u, 1u, 1u, 1u, 1u };
    t0 = now_ms();
    for (int it = 0; it < iters_photo; it++) {
        gx9_post_render_gallery_band(src_y, src_c, W, 0u, BH,
                                     dst_y, dst_c, 0u, W, BH, W,
                                     0u, FULL_H, &wm, &geom);
        u32 y0 = geom.pad_t, y1 = BH;
        u8 *sub_y = dst_y + (size_t)y0 * W + geom.pad_x;
        u8 *sub_c = dst_c + (size_t)y0 * W + (geom.pad_x & ~1u);
        gx9_grain_apply_band(sub_y, sub_y, geom.inner_w, y1 - y0, W, GX9_GRAIN_S_MED, 4u, 0x99887766u);
        gx9_post_apply_vignette_ex_yuv(sub_y, sub_c, 0u, geom.inner_w, y1 - y0, W, 0u, geom.inner_h, -5, 3);
        gx9_post_apply_watermark_orient(dst_y, dst_c, 0u, W, BH, W, 0u, FULL_H,
                                        &wm, &geom, "Classic Chrome", "'27 01 01", &ex, WM_ORIENT_LANDSCAPE);
    }
    double ms_combo = (now_ms() - t0) / (double)iters_photo;
    u32 h_combo = hash_bytes(dst_y, band_sz) ^ hash_bytes(dst_c, band_sz);
    printf("  combo_photo_band : %8.2f ms/band  (hash=0x%08x)\n", ms_combo, h_combo);

    /* 7. OSD Custom HUD 30-Band Full Frame Render (Leica 2D level + Thirds grid) */
    gx9_hud_state_t st;
    memset(&st, 0, sizeof(st));
    st.lut_enabled = 1u; st.wm_enabled = 1u; st.bat_pct = 76u;
    st.ev_valid = 1u; st.ev_thirds = -2; st.show_lut_badge = 1u;
    st.mode_kind = HUD_MODE_A; st.qual_mode = HUD_QUAL_RAWJ;
    st.flash_mode = HUD_FLASH_ON; st.meter_mode = HUD_METER_MULTI;
    st.is_stabilized = 1u; st.preserve_fn = 1u;
    st.level_valid = 1; st.level_ori = 1u; st.level_style = HUD_LEVEL_STYLE_2D;
    st.roll10 = 115; st.pitch10 = -65; st.hud_grid = HUD_GRID_THIRDS;
    st.wb_ab = 3; st.wb_gm = -2; st.shots_left = 1284u;
    strcpy(st.mode_str, "A"); strcpy(st.af_str, "AFS"); strcpy(st.wb_str, "AWB");
    strcpy(st.film_name, "Classic Chrome"); strcpy(st.clock_str, "07:45");
    st.exif = ex;

    u32 *hud_fb = calloc(864u * 480u, 4u);
    u32 *band   = calloc(864u * 16u, 4u);
    assert(hud_fb && band);

    t0 = now_ms();
    for (int it = 0; it < iters_hud; it++) {
        for (u32 y = 0u; y < 480u; y += 16u) {
            gx9_hud_render_band(&st, y, 16u, band);
            memcpy(hud_fb + y * 864u, band, 864u * 16u * 4u);
        }
    }
    double ms_hud_full = (now_ms() - t0) / (double)iters_hud;
    u32 h_hud_full = hash_u32(hud_fb, 864u * 480u);
    printf("  hud_30band_full  : %8.3f ms/frame (hash=0x%08x)\n", ms_hud_full, h_hud_full);

    /* 8. OSD Partial Leica 2D Level Rect Render (tilted) */
    u32 rr[4], pr[4];
    gx9_hud_level_axis_rects(&st, rr, pr);
    u32 *part = calloc(rr[2] * rr[3], 4u);
    assert(part != NULL);
    t0 = now_ms();
    for (int it = 0; it < iters_hud * 4; it++) {
        gx9_hud_render_level_rect(&st, rr[0], rr[1], rr[2], rr[3], part);
    }
    double ms_lvl2d = (now_ms() - t0) / (double)(iters_hud * 4);
    u32 h_lvl2d = hash_u32(part, (size_t)rr[2] * rr[3]);
    printf("  hud_level2d_rect : %8.3f ms/rect  (hash=0x%08x)\n", ms_lvl2d, h_lvl2d);

    free(part); free(band); free(hud_fb);
    free(dst_c); free(dst_y); free(src_c); free(src_y);
    gx9_hud_set_fonts(NULL, NULL, NULL);
    free(ui_blob);
    return 0;
}
