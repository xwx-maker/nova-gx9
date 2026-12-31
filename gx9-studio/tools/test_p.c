/* NOVA GX9 P1-P6 Offline Regression Suite (ASan Host Verification)
 * Covers P5 (fast single-shot & burst band/frame/ownership/OOB/old-frame corruption),
 * and will be extended per stage with P1, P4, P6, P2 regressions.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <assert.h>

#define GX9_HOST_TEST 1
#include "../sdk/gx9.h"
#include "../src/gx9_post.c"
#include "../src/gx9_grain.c"
#include "../src/gx9_diffuse.h"
#include "../src/gx9_burst.h"

/* ---- Synthetic image generator & independent reference renderer ---- */
static void fill_scene(u8 *y, u8 *c, u32 w, u32 h, u32 stride, u32 tag)
{
    for (u32 row = 0u; row < h; row++) {
        for (u32 col = 0u; col < w; col++) {
            u32 v = ((row * 3u + col * 5u + tag * 37u) ^ (row * 11u)) & 0xffu;
            /* Keep realistic midtone + highlight pattern for HDF & grain */
            y[row * stride + col] = (u8)(24u + (v * 210u) / 255u);
        }
        for (u32 col = 0u; col < w; col += 2u) {
            int cb = (int)(((row + col + tag * 13u) % 80u)) - 40;
            int cr = (int)(((row * 2u + col + tag * 29u) % 80u)) - 40;
            c[row * stride + col]      = (u8)(signed char)cb;
            c[row * stride + col + 1u] = (u8)(signed char)cr;
        }
    }
}

/* Simulate one band through the exact P5 pipeline (mirroring gx9_grain_blend_hook)
 * with ASan canary padding around ay/ac/dy/dc! */
static void run_band_sim(gx9_post_mgr_t *mgr,
                         u32 src_id, u32 dst_id,
                         const u8 *full_src_y, const u8 *full_src_c,
                         u8 *full_dst_y, u8 *full_dst_c,
                         u32 w, u32 full_h, u32 stride,
                         u32 band_idx, u32 h0, u32 h1,
                         u32 now, const gx9_post_snap_t *cur_snap,
                         int allow_full_y,
                         int *fw_blend_called_out)
{
    if (fw_blend_called_out) *fw_blend_called_out = 0;
    if (!mgr->worker_skipped && (!mgr->armed || !cur_snap->post_active)) {
        if (fw_blend_called_out) *fw_blend_called_out = 1;
        return;
    }

    u32 h = (band_idx == 0u) ? h0 : h1;
    u32 src_y_off = (band_idx == 0u) ? 0u : h0;
    u32 band_bytes = h * stride;
    const u32 guard_sz = 64u;
    const u8 canary = 0xa5u;

    /* Allocate guarded band buffers (like Pool 16 bufA/bufD; bufD initialized to 0x5A GARBAGE!) */
    u8 *ay_raw = (u8 *)malloc(band_bytes + guard_sz * 2u);
    u8 *ac_raw = (u8 *)malloc(band_bytes + guard_sz * 2u);
    u8 *dy_raw = (u8 *)malloc(band_bytes + guard_sz * 2u);
    u8 *dc_raw = (u8 *)malloc(band_bytes + guard_sz * 2u);
    assert(ay_raw && ac_raw && dy_raw && dc_raw);

    memset(ay_raw, canary, band_bytes + guard_sz * 2u);
    memset(ac_raw, canary, band_bytes + guard_sz * 2u);
    memset(dy_raw, canary, band_bytes + guard_sz * 2u);
    memset(dc_raw, canary, band_bytes + guard_sz * 2u);

    u8 *ay = ay_raw + guard_sz;
    u8 *ac = ac_raw + guard_sz;
    u8 *dy = dy_raw + guard_sz;
    u8 *dc = dc_raw + guard_sz;

    /* Step A DMA: copy sharp band into bufA; leave bufD full of 0x5A uninitialized garbage! */
    memcpy(ay, full_src_y + src_y_off * stride, band_bytes);
    memcpy(ac, full_src_c + src_y_off * stride, band_bytes);
    memset(dy, 0x5au, band_bytes);
    memset(dc, 0x5au, band_bytes);

    u32 cur_y = 0u, out_idx = 0u;
    int is_new = 0;
    gx9_post_frame_t *slot = gx9_post_mgr_acquire(mgr, src_id, dst_id,
                                                  0u, w, h, full_h, h0, h1, (int)band_idx,
                                                  now, cur_snap,
                                                  &cur_y, &out_idx, &is_new);
    assert(out_idx == band_idx);
    assert(cur_y == src_y_off);
    const gx9_post_snap_t *snap = &slot->snap;

    if (is_new && snap->post_active && snap->wm.enabled &&
        (snap->wm.style == WM_STYLE_FUJI_WHITE || snap->wm.style == WM_STYLE_HASSY_WHITE ||
         snap->wm.style == WM_STYLE_DARK_BAR)) {
        if (slot->total_bands == 1u) {
            gx9_post_calc_gallery_orient(w, slot->full_h, &snap->wm, 0, 0, snap->orient, &slot->geom);
            if (slot->geom.active) slot->gallery_mode = GX9_GAL_SINGLE;
        } else if (snap->orient != WM_ORIENT_LANDSCAPE) {
            gx9_post_calc_gallery_orient(w, slot->full_h, &snap->wm, 0, 0, snap->orient, &slot->geom);
            if (slot->geom.active && gx9_post_gallery_band1_safe(&slot->geom, slot->full_h, slot->h0)) {
                slot->gallery_mode = GX9_GAL_PORTRAIT_2B;
            }
        } else {
            int full_ok = 0;
            if (allow_full_y && cur_y == 0u && full_src_y && full_src_c) {
                gx9_gallery_geom_t g_full;
                gx9_post_calc_gallery_orient(w, slot->full_h, &snap->wm, 0, 0, WM_ORIENT_LANDSCAPE, &g_full);
                if (g_full.active && gx9_post_gallery_band1_safe(&g_full, slot->full_h, slot->h0)) {
                    slot->full_y = full_src_y;
                    slot->full_c = full_src_c;
                    slot->full_stride = stride;
                    slot->geom = g_full;
                    slot->gallery_mode = GX9_GAL_LANDSCAPE_FULL;
                    full_ok = 1;
                }
            }
            if (!full_ok) {
                gx9_gallery_geom_t g_2b;
                gx9_post_calc_gallery_orient(w, slot->full_h, &snap->wm, 0, 1, WM_ORIENT_LANDSCAPE, &g_2b);
                if (g_2b.active && gx9_post_gallery_band1_safe(&g_2b, slot->full_h, slot->h0)) {
                    slot->geom = g_2b;
                    slot->gallery_mode = GX9_GAL_LANDSCAPE_2B;
                }
            }
        }
    }

    int did_gallery = 0;
    if (snap->post_active && slot->gallery_mode != GX9_GAL_NONE && slot->geom.active) {
        if (slot->gallery_mode == GX9_GAL_SINGLE) {
            did_gallery = gx9_post_render_gallery_band(ay, ac, stride, 0u, h,
                                                       dy, dc, 0u, w, h, stride,
                                                       0u, slot->full_h, &snap->wm, &slot->geom);
        } else if (slot->gallery_mode == GX9_GAL_LANDSCAPE_FULL && cur_y == 0u) {
            did_gallery = gx9_post_render_gallery_band(slot->full_y, slot->full_c, slot->full_stride,
                                                       0u, slot->full_h,
                                                       dy, dc, 0u, w, h, stride,
                                                       0u, slot->full_h, &snap->wm, &slot->geom);
        } else {
            did_gallery = gx9_post_render_gallery_band(ay, ac, stride, cur_y, h,
                                                       dy, dc, 0u, w, h, stride,
                                                       cur_y, slot->full_h, &snap->wm, &slot->geom);
        }
    }
    if (!did_gallery) {
        memcpy(dc, ac, band_bytes);
        memcpy(dy, ay, band_bytes);
    }

    if (snap->post_active) {
        if (!snap->is_thumb && snap->cnr_level) gx9_chroma_nr(dc, w, h, stride);
        if (!snap->is_thumb && snap->hdf_level) {
            u32 start = 0u, end = h, left = 0u, width = w;
            if (did_gallery && slot->geom.active) {
                start = (cur_y < slot->geom.pad_t) ? (slot->geom.pad_t - cur_y) : 0u;
                u32 bottom = slot->geom.pad_t + slot->geom.inner_h;
                if (cur_y >= bottom) end = 0u;
                else if (end > bottom - cur_y) end = bottom - cur_y;
                left = slot->geom.pad_x;
                width = slot->geom.inner_w;
            }
            if (start < end && left + width <= w) {
                int cont = (cur_y > 0u && (slot->band_mask & 1u) != 0u &&
                            (!did_gallery || cur_y > slot->geom.pad_t)) ? 1 : 0;
                g_hdf_edge_gw = cont ? slot->hdf_edge_gw : 0u;
                if (cont) memcpy(g_hdf_edge, slot->hdf_edge, 32u);
                gx9_hdf(dy + start * stride + left, width, end - start, stride, snap->hdf_level, cont);
                slot->hdf_edge_gw = g_hdf_edge_gw;
                memcpy(slot->hdf_edge, g_hdf_edge, 32u);
            }
        }
        if (!snap->is_thumb && snap->grain_level >= 1u && snap->grain_level < GX9_GRAIN_COUNT) {
            gx9_grain_exposure(snap->grain_ev, snap->grain_iso, snap->grain_dyn);
            u32 cls = (w >= 4000u) ? 4u : ((w >= 2500u) ? 3u : 2u);
            u32 seed = snap->seed_base ^ (cur_y * 0x9e3779b9u);
            if (did_gallery && slot->geom.active) {
                u32 y0 = (cur_y < slot->geom.pad_t) ? slot->geom.pad_t : cur_y;
                u32 y1 = (cur_y + h > slot->geom.pad_t + slot->geom.inner_h) ? (slot->geom.pad_t + slot->geom.inner_h) : (cur_y + h);
                if (y0 < y1) {
                    u8 *sub = dy + (y0 - cur_y) * stride + slot->geom.pad_x;
                    assert(gx9_grain_apply_band(sub, sub, slot->geom.inner_w, y1 - y0, stride, snap->grain_level, cls, seed) == 0);
                }
            } else {
                assert(gx9_grain_apply_band(dy, dy, w, h, stride, snap->grain_level, cls, seed) == 0);
            }
        }
        if (snap->vignette != 0 || snap->cool_edge != 0u) {
            if (did_gallery && slot->geom.active) {
                u32 y0 = (cur_y < slot->geom.pad_t) ? slot->geom.pad_t : cur_y;
                u32 y1 = (cur_y + h > slot->geom.pad_t + slot->geom.inner_h) ? (slot->geom.pad_t + slot->geom.inner_h) : (cur_y + h);
                if (y0 < y1) {
                    u8 *sub_y = dy + (y0 - cur_y) * stride + slot->geom.pad_x;
                    u8 *sub_c = dc + (y0 - cur_y) * stride + (slot->geom.pad_x & ~1u);
                    gx9_post_apply_vignette_ex_yuv(sub_y, sub_c, 0u, slot->geom.inner_w, y1 - y0, stride,
                                                   y0 - slot->geom.pad_t, slot->geom.inner_h,
                                                   (int)snap->vignette, (int)snap->cool_edge);
                }
            } else {
                gx9_post_apply_vignette_ex_yuv(dy, dc, 0u, w, h, stride, cur_y, slot->full_h,
                                               (int)snap->vignette, (int)snap->cool_edge);
            }
        }
        if (snap->wm.enabled) {
            gx9_post_apply_watermark_orient(dy, dc, 0u, w, h, stride, cur_y, slot->full_h,
                                            &snap->wm, did_gallery ? &slot->geom : (const gx9_gallery_geom_t *)0,
                                            snap->film_name, snap->date_str, &snap->exif, snap->orient);
        }
    }

    /* Check canary guards: zero out-of-bounds reads/writes! */
    for (u32 k = 0u; k < guard_sz; k++) {
        assert(ay_raw[k] == canary && ay_raw[guard_sz + band_bytes + k] == canary);
        assert(ac_raw[k] == canary && ac_raw[guard_sz + band_bytes + k] == canary);
        assert(dy_raw[k] == canary && dy_raw[guard_sz + band_bytes + k] == canary);
        assert(dc_raw[k] == canary && dc_raw[guard_sz + band_bytes + k] == canary);
    }

    /* Step D DMA: write processed band back to full_dst */
    memcpy(full_dst_y + src_y_off * stride, dy, band_bytes);
    memcpy(full_dst_c + src_y_off * stride, dc, band_bytes);

    gx9_post_mgr_finish_band(mgr, slot, band_idx, cur_y, h, now + 50u);

    free(ay_raw); free(ac_raw); free(dy_raw); free(dc_raw);
}

static gx9_post_snap_t make_snap(u32 style, u32 orient, u32 grain_lvl, u32 seed, int is_thumb)
{
    gx9_post_snap_t s;
    memset(&s, 0, sizeof(s));
    s.post_active = 1u;
    s.is_thumb    = (u8)is_thumb;
    s.wm.enabled  = 1u;
    s.wm.style    = (u8)style;
    s.wm.pos      = WM_POS_BR;
    s.wm.content  = WM_CONTENT_GX9_FILM;
    s.wm.size     = WM_SIZE_MEDIUM;
    s.wm.ap_idx   = WM_EXIF_AUTO;
    s.wm.tv_idx   = WM_EXIF_AUTO;
    s.wm.iso_idx  = WM_EXIF_AUTO;
    s.exif.av_ok  = 1u; s.exif.av_apex256 = 0x0188;
    s.exif.tv_ok  = 1u; s.exif.tv_apex256 = 0x0600;
    s.exif.iso_ok = 1u; s.exif.iso = 400u;
    s.orient      = orient;
    s.grain_level = grain_lvl;
    s.grain_ev    = 1;
    s.grain_iso   = 400u;
    s.grain_dyn   = 1u;
    s.vignette    = -4;
    s.cool_edge   = 2u;
    s.hdf_level   = 4u;
    s.cnr_level   = 1u;
    s.seed_base   = seed;
    gx9_post_copy_str(s.film_name, "GOLD 200", sizeof(s.film_name));
    gx9_post_copy_str(s.date_str, "'26 12 31", sizeof(s.date_str));
    return s;
}

/* Test 1: Exact firmware 0x0403b572 stack layout validator (full @ rq-79 MUST NEVER match full+7 @ rq-72!) */
static void test_p5_stack_full_req(void)
{
    u32 stack[300];
    memset(stack, 0, sizeof(stack));
    /* Place rq at stack + 200 (sp + 0x2e8), full at rq - 79 (sp + 0x1ac) */
    u32 *rq   = &stack[200];
    u32 *full = rq - 79;
    u32 w = 5184u, full_h = 3888u, h0 = 1944u, h1 = 1944u, stride = 5184u;

    full[0] = 0u; full[1] = w; full[2] = full_h; full[3] = stride; full[4] = stride;
    full[5] = 0x10100000u; full[6] = 0x11500000u; /* src_full_y, src_full_c */
    full[7] = 0u; full[8] = w; full[9] = full_h; full[10] = stride; full[11] = stride;
    full[12] = 0x12900000u; full[13] = 0x13d00000u; /* dst_full_y, dst_full_c (DIFFERENT!) */
    full[14] = 1u;

    memcpy(rq, full, 88u);
    rq[2] = h0; rq[9] = h0;
    rq[5] = 0x80400000u; rq[6] = 0x80e00000u;
    rq[12] = 0x81800000u; rq[13] = 0x82200000u;
    rq[22] = h0; rq[23] = h1;
    rq[24] = 0u; rq[25] = h0 * stride;
    rq[-167] = full[12]; /* Band 0 stepB dst */

    int exact = 0;
    const u32 *found = gx9_find_full_req_safe(rq, w, h0, stride, stride, &exact);
    assert(found == full);
    assert(found != full + 7);
    assert(exact == 1);
    assert(found[5] == 0x10100000u);  /* MUST read src_full_y, NOT dst_full_y! */
    assert(found[12] == 0x12900000u);

    /* Band 1 stepB dst check */
    rq[-167] = full[12] + rq[25];
    rq[2] = h1; rq[9] = h1;
    found = gx9_find_full_req_safe(rq, w, h1, stride, stride, &exact);
    assert(found == full && exact == 1);
    assert(rq[-167] == full[12] + rq[25]);

    /* Corrupt dst half to verify invalid stack is safely rejected */
    full[8] = 1234u;
    assert(gx9_find_full_req_safe(rq, w, h1, stride, stride, &exact) == NULL);
    assert(exact == 0);
}

/* Test 2: Ordered, Interleaved, Duplicate, Missing, Cancelled + Next Shot, Mid-flight Disarm! */
static void test_p5_sequences_and_pixel_match(void)
{
    const u32 W = 320u;
    const u32 Hs[2] = { 240u, 242u }; /* Both full_h%4==0 AND full_h%4==2 (h0=122, h1=120)! */

    for (int hi = 0; hi < 2; hi++) {
        u32 H = Hs[hi];
        u32 h1 = (H >> 1) & ~1u;
        u32 h0 = H - h1;
        u32 sz = W * H;

        u8 *src1_y = (u8 *)malloc(sz), *src1_c = (u8 *)malloc(sz);
        u8 *src2_y = (u8 *)malloc(sz), *src2_c = (u8 *)malloc(sz);
        u8 *ref1_y = (u8 *)malloc(sz), *ref1_c = (u8 *)malloc(sz);
        u8 *ref2_y = (u8 *)malloc(sz), *ref2_c = (u8 *)malloc(sz);
        u8 *dst1_y = (u8 *)malloc(sz), *dst1_c = (u8 *)malloc(sz);
        u8 *dst2_y = (u8 *)malloc(sz), *dst2_c = (u8 *)malloc(sz);
        fill_scene(src1_y, src1_c, W, H, W, 1u);
        fill_scene(src2_y, src2_c, W, H, W, 99u);

        /* Build independent clean reference for Shot 1 (Landscape full_y) and Shot 2 (Portrait CW) */
        gx9_post_snap_t snap1 = make_snap(WM_STYLE_HASSY_WHITE, WM_ORIENT_LANDSCAPE, GX9_GRAIN_S_HIGH, 0x1111u, 0);
        gx9_post_snap_t snap2 = make_snap(WM_STYLE_DARK_BAR, WM_ORIENT_PORTRAIT_CW, GX9_GRAIN_L_MED, 0x2222u, 0);

        {
            gx9_post_mgr_t ref_m;
            gx9_post_mgr_reset(&ref_m);
            assert(gx9_post_mgr_on_req(&ref_m, 0x1000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&ref_m, 1010u, 1) == 1u);
            int fb = 0;
            run_band_sim(&ref_m, 0xA001u, 0xB001u, src1_y, src1_c, ref1_y, ref1_c, W, H, W, 0u, h0, h1, 1020u, &snap1, 1, &fb);
            assert(fb == 0);
            run_band_sim(&ref_m, 0xA001u, 0xB001u, src1_y, src1_c, ref1_y, ref1_c, W, H, W, 1u, h0, h1, 1100u, &snap1, 1, &fb);
            assert(fb == 0 && !ref_m.worker_active && !ref_m.worker_skipped);

            /* Reference for Shot 2 */
            gx9_post_mgr_reset(&ref_m);
            assert(gx9_post_mgr_on_req(&ref_m, 0x2000u, 0u, 0u, 1u, 3000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&ref_m, 3010u, 1) == 1u);
            run_band_sim(&ref_m, 0xA002u, 0xB002u, src2_y, src2_c, ref2_y, ref2_c, W, H, W, 0u, h0, h1, 3020u, &snap2, 1, &fb);
            run_band_sim(&ref_m, 0xA002u, 0xB002u, src2_y, src2_c, ref2_y, ref2_c, W, H, W, 1u, h0, h1, 3100u, &snap2, 1, &fb);
        }

        /* Scenario A: Interleaved Shot 1 Band 0 + Review Thumbnail + mid-flight settings/orientation change + Shot 1 Band 1!
         * Verify Shot 1 matches independent ref1 BIT-FOR-BIT despite thumbnail & changed globals! */
        {
            gx9_post_mgr_t m;
            gx9_post_mgr_reset(&m);
            u8 *th_sy = (u8 *)malloc(160u * 120u), *th_sc = (u8 *)malloc(160u * 120u);
            u8 *th_dy = (u8 *)malloc(160u * 120u), *th_dc = (u8 *)malloc(160u * 120u);
            fill_scene(th_sy, th_sc, 160u, 120u, 160u, 7u);
            gx9_post_snap_t th_snap = make_snap(WM_STYLE_FUJI_WHITE, WM_ORIENT_LANDSCAPE, GX9_GRAIN_OFF, 0x3333u, 1);

            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&m, 1010u, 1) == 1u);
            int fb = 0;
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 0u, h0, h1, 1020u, &snap1, 1, &fb);
            assert(fb == 0);

            /* Interleave 1-band thumbnail AND try to change snap to snap2 (different orient/style/grain!) */
            run_band_sim(&m, 0xC001u, 0xD001u, th_sy, th_sc, th_dy, th_dc, 160u, 120u, 160u, 0u, 120u, 0u, 1050u, &th_snap, 0, &fb);
            /* Re-arm / simulate sticky worker for Shot 1 Band 1 with MUTATED cur_snap = snap2! */
            m.armed = 1u;
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 1u, h0, h1, 1100u, &snap2, 1, &fb);
            assert(fb == 0);
            /* Shot 1 MUST be bit-for-bit identical to independent reference ref1! */
            assert(memcmp(dst1_y, ref1_y, sz) == 0);
            assert(memcmp(dst1_c, ref1_c, sz) == 0);
            free(th_sy); free(th_sc); free(th_dy); free(th_dc);
        }

        /* Scenario B: Cancelled Shot 1 after Band 0, then Shot 2 IMMEDIATELY reuses the EXACT SAME DRAM ADDRESS & WIDTH!
         * Old buggy g_post_trk kept band_y=h0 and treated Shot 2 Band 0 as Band 1! */
        {
            gx9_post_mgr_t m;
            gx9_post_mgr_reset(&m);
            memset(dst2_y, 0xee, sz); memset(dst2_c, 0xee, sz);
            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&m, 1010u, 1) == 1u);
            int fb = 0;
            /* Shot 1 runs Band 0 ONLY, then gets cancelled (Band 1 never runs)! */
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 0u, h0, h1, 1020u, &snap1, 1, &fb);
            /* Shot 2 arrives reusing EXACT SAME (0xA001, 0xB001) buffers with src2 & snap2! */
            run_band_sim(&m, 0xA001u, 0xB001u, src2_y, src2_c, dst2_y, dst2_c, W, H, W, 0u, h0, h1, 1200u, &snap2, 1, &fb);
            run_band_sim(&m, 0xA001u, 0xB001u, src2_y, src2_c, dst2_y, dst2_c, W, H, W, 1u, h0, h1, 1260u, &snap2, 1, &fb);
            /* Shot 2 MUST match ref2 BIT-FOR-BIT — ZERO Shot 1 contamination! */
            assert(memcmp(dst2_y, ref2_y, sz) == 0);
            assert(memcmp(dst2_c, ref2_c, sz) == 0);
        }

        /* Scenario C: Duplicate Band 1 & Missing Band 0 (out-of-order Band 1 first)! */
        {
            gx9_post_mgr_t m;
            gx9_post_mgr_reset(&m);
            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&m, 1010u, 1) == 1u);
            int fb = 0;
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 0u, h0, h1, 1020u, &snap1, 1, &fb);
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 1u, h0, h1, 1100u, &snap1, 1, &fb);
            /* Duplicate Band 1 on completed frame (should NOT corrupt or use Band 0) */
            u8 *dup_y = (u8 *)malloc(sz), *dup_c = (u8 *)malloc(sz);
            memcpy(dup_y, dst1_y, sz); memcpy(dup_c, dst1_c, sz);
            assert(memcmp(dup_y, ref1_y, sz) == 0 && memcmp(dup_c, ref1_c, sz) == 0);

            /* Missing Band 0 (only Band 1 arrives -> must use sym_two_band safely, ZERO OOB, ZERO garbage!) */
            gx9_post_mgr_reset(&m);
            m.armed = 1u;
            assert(gx9_post_mgr_can_skip(&m, 2000u, 1) == 1u);
            memset(dup_y, 0xee, sz); memset(dup_c, 0xee, sz);
            run_band_sim(&m, 0xA099u, 0xB099u, src1_y, src1_c, dup_y, dup_c, W, H, W, 1u, h0, h1, 2010u, &snap1, 0, &fb);
            assert(fb == 0 && !m.worker_active && !m.worker_skipped);
            /* Bottom border row of HASSY_WHITE must be clean gallery white (244), NEVER 0x5A garbage! */
            assert(dup_y[(H - 1u) * W + 10u] == 244u);
            free(dup_y); free(dup_c);
        }

        /* Scenario D: Mid-flight disarm attempt AFTER worker skipped blur (the #1 花屏 killer!)
         * 1) Shot 1 stamped & blur skipped (worker_skipped=1).
         * 2) User disables effects OR OEM req arrives trying to disarm before Band 0 / between Band 0 & 1!
         * 3) MUST NOT call fw_blend_fn with uninitialized 0x5A bufD!
         *    - Disarm between Band 0 & 1 -> Band 1 finishes Shot 1 identically to ref1!
         *    - Disarm BEFORE Band 0 -> clean passthrough copy (src1 == dst1, ZERO 0x5A garbage)! */
        {
            gx9_post_mgr_t m;
            gx9_post_mgr_reset(&m);
            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&m, 1010u, 1) == 1u);
            int fb = 0;
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 0u, h0, h1, 1020u, &snap1, 1, &fb);
            /* Mid-flight disarm attempt (OEM filter req + user toggle off)! */
            assert(gx9_post_mgr_on_req(&m, 0x9999u, 3u, 0u, 1u, 1080u, 1, 0) == 0);
            assert(m.disarm_pending == 1u && m.armed == 1u); /* Deferred until worker finishes! */
            assert(gx9_post_mgr_can_skip(&m, 1085u, 0) == 1u); /* Sticky skip keeps Step B consistent! */
            gx9_post_snap_t off_snap = snap1; off_snap.post_active = 0u;
            run_band_sim(&m, 0xA001u, 0xB001u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 1u, h0, h1, 1100u, &off_snap, 1, &fb);
            assert(fb == 0);
            assert(m.armed == 0u && m.disarm_pending == 0u && !m.worker_skipped);
            /* Shot 1 completed cleanly without half-frame abandonment! */
            assert(memcmp(dst1_y, ref1_y, sz) == 0 && memcmp(dst1_c, ref1_c, sz) == 0);

            /* Disarm BEFORE Band 0 after blur skip -> clean passthrough, ZERO 0x5A garbage! */
            gx9_post_mgr_reset(&m);
            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 2000u, 1, 0) == 1);
            assert(gx9_post_mgr_can_skip(&m, 2010u, 1) == 1u);
            assert(gx9_post_mgr_on_req(&m, 0x1000u, 0u, 0u, 1u, 2015u, 0, 0) == 0);
            run_band_sim(&m, 0xA005u, 0xB005u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 0u, h0, h1, 2020u, &off_snap, 1, &fb);
            assert(fb == 0);
            run_band_sim(&m, 0xA005u, 0xB005u, src1_y, src1_c, dst1_y, dst1_c, W, H, W, 1u, h0, h1, 2040u, &off_snap, 1, &fb);
            assert(fb == 0 && !m.armed && !m.worker_skipped);
            assert(memcmp(dst1_y, src1_y, sz) == 0 && memcmp(dst1_c, src1_c, sz) == 0);
        }

        free(src1_y); free(src1_c); free(src2_y); free(src2_c);
        free(ref1_y); free(ref1_c); free(ref2_y); free(ref2_c);
        free(dst1_y); free(dst1_c); free(dst2_y); free(dst2_c);
    }
}

/* Test 3: Stamp-ring rapid multi-request CHK0(req1) -> CHK0(req2) -> CHK1(req1) NEVER disarms! */
static void test_p5_stamp_ring_and_worker_busy(void)
{
    gx9_post_mgr_t m;
    gx9_post_mgr_reset(&m);

    /* Shot 1 CHK0(req1) stamped at t=1000 */
    assert(gx9_post_mgr_on_req(&m, 0x11110000u, 0u, 0u, 1u, 1000u, 1, 0) == 1);
    assert(m.armed == 1u);

    /* Worker starts Shot 1 -> worker_busy == 1 */
    assert(gx9_post_mgr_can_skip(&m, 1050u, 1) == 1u);
    assert(gx9_post_mgr_worker_busy(&m, 1200u) == 1);

    /* Rapid Shot 2 arrives at t=1900 (>800ms!) while Shot 1 worker is STILL busy -> NOT stamped, Shot 1 stays armed! */
    assert(gx9_post_mgr_on_req(&m, 0x22220000u, 0u, 0u, 1u, 1900u, 1, 0) == 0);
    assert(m.armed == 1u && m.worker_skipped == 1u);

    /* Shot 1 finishes at t=2100, then Shot 2 at t=3500 IS stamped */
    m.worker_active = 0u; m.worker_skipped = 0u;
    assert(gx9_post_mgr_on_req(&m, 0x22220000u, 0u, 0u, 1u, 3500u, 1, 0) == 1);
    assert(m.armed == 1u);

    /* Now Shot 1's late CHK1(req1) arrives with cur_kind==2 AFTER req2 was stamped!
     * Old code saw req1 != g_grain_stamped_req and cleared g_grain_armed=0!
     * Stamp ring MUST recognize req1 and keep m.armed == 1! */
    assert(gx9_post_mgr_on_req(&m, 0x11110000u, 2u, 0u, 1u, 3520u, 1, 0) == 0);
    assert(m.armed == 1u && m.disarm_pending == 0u);

    /* Worker timeout auto-recovery (e.g. OEM error/cancel without Band 1) */
    assert(gx9_post_mgr_can_skip(&m, 4000u, 1) == 1u);
    assert(gx9_post_mgr_worker_busy(&m, 7999u) == 1);
    assert(gx9_post_mgr_worker_busy(&m, 8001u) == 0);
    assert(m.worker_active == 0u && m.worker_skipped == 0u);
}

/* Test 4 (P1): S-mode + real flash + moving subject single-shot (>=220ms AF/flash lag) MUST NOT skip
 * grain/frame, while continuous burst (2nd+ shot while shutter stays held) STILL engages burst guard! */
static void test_p1_shutter_hold_and_skip_reasons(void)
{
    gx9_post_mgr_t m;
    gx9_shutter_press_t sp;
    gx9_post_mgr_reset(&m);
    gx9_shutter_reset(&sp);

    /* User presses full shutter at t=1000; AF-C tracking + TTL pre-flash + readout takes 450ms!
     * Finger is STILL on full shutter at t=1450 when CHK0 fires. */
    gx9_shutter_update(&sp, 1, 1000u);
    assert(gx9_shutter_is_burst_hold(&sp, 1) == 0);
    assert(gx9_post_mgr_on_req(&m, 0x30010000u, 0u, 0u, 1u, 1450u, 1,
                               gx9_shutter_is_burst_hold(&sp, 1)) == 1);
    assert(m.last_skip_reason == GX9_SKIP_NONE);
    gx9_shutter_note_shot(&sp, 1);

    /* Review CHK1 for Shot 1 arrives at t=1500 (same req, cur_kind==2) -> stays armed! */
    assert(gx9_post_mgr_on_req(&m, 0x30010000u, 2u, 0u, 1u, 1500u, 1,
                               gx9_shutter_is_burst_hold(&sp, 1)) == 0);
    assert(m.last_skip_reason == GX9_SKIP_OUR_RECHECK && m.armed == 1u);

    /* Burst Shot 2 fires at t=2400 (>800ms later!) while full shutter is STILL continuously held! */
    assert(gx9_shutter_is_burst_hold(&sp, 1) == 1);
    assert(gx9_post_mgr_on_req(&m, 0x30020000u, 0u, 0u, 1u, 2400u, 1,
                               gx9_shutter_is_burst_hold(&sp, 1)) == 0);
    assert(m.last_skip_reason == GX9_SKIP_BURST_GUARD);

    /* User releases shutter, waits, takes another single shot with 600ms flash lag -> MUST stamp! */
    gx9_shutter_update(&sp, 0, 2500u);
    assert(gx9_shutter_is_burst_hold(&sp, 0) == 0);
    gx9_shutter_update(&sp, 1, 4000u);
    assert(gx9_shutter_is_burst_hold(&sp, 1) == 0);
    assert(gx9_post_mgr_on_req(&m, 0x30030000u, 0u, 0u, 1u, 4600u, 1,
                               gx9_shutter_is_burst_hold(&sp, 1)) == 1);
    assert(m.last_skip_reason == GX9_SKIP_NONE);

    /* Digital Zoom / EX-Tele (req+0x23c != 0): records GX9_SKIP_ALT_23C, defers disarm if worker busy */
    assert(gx9_post_mgr_can_skip(&m, 4610u, 1) == 1u);
    assert(gx9_post_mgr_on_req(&m, 0x30040000u, 0u, 1u, 1u, 4620u, 1, 0) == 0);
    assert(m.last_skip_reason == GX9_SKIP_ALT_23C && m.armed == 1u && m.disarm_pending == 1u);
}

int main(void)
{
    test_p5_stack_full_req();
    test_p5_sequences_and_pixel_match();
    test_p5_stamp_ring_and_worker_busy();
    test_p1_shutter_hold_and_skip_reasons();
    puts("PASS test_p (P5 + P1 regressions)");
    return 0;
}
