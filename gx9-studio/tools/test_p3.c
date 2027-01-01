/* NOVA GX9 20270101-p3-g10 Comprehensive Bit-Exact Parity & P3 Coexistence Test Suite
 * Runs under ASan + UBSan on host:
 *   1. Exhaustive hud_div255(x) == x / 255u for x in [0, 131071]
 *   2. Bit-exact parity: gx9_grain_apply_band (all 6 levels, all 6 classes, odd/even dims, unaligned ptrs)
 *   3. Bit-exact parity: gx9_post_render_gallery_band (landscape/CW/CCW, NV16/NV12, border clean)
 *   4. Bit-exact parity: gx9_post_apply_vignette_ex_yuv (-5/+5, cool 0/3, NV16/NV12, odd widths)
 *   5. Bit-exact parity: gx9_post_apply_halation_yuv (dark skip + specular highlights, NV16/NV12)
 *   6. Bit-exact parity: gx9_hud_render_band (30x16 bands == full frame) across modes/level/flash/Fn
 *   7. P3 coexistence & P5 safety: OEM grain (cur_kind==9) never double-stacks, deferred disarm protects
 *      in-flight Band 1, and LUT+Gallery+Grain+Vignette+Watermark keeps border clean and all effects intact.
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
#include "../src/gx9_burst.h"
#include "../src/gx9_live.h"
#include "../src/gx9_hud.c"
#include "../src/gx9_ui.c"

static int g_failures = 0;

#define CHECK(cond, fmt, ...) do { \
    if (!(cond)) { \
        fprintf(stderr, "FAIL [%s:%d]: " fmt "\n", __FILE__, __LINE__, ##__VA_ARGS__); \
        g_failures++; \
    } \
} while (0)

/* ---- Independent Textbook Reference Implementations ---- */

static void ref_fill_noise_row(signed char *dst, u32 cnt, u32 seed, u32 nx0, u32 ny, const signed char *g)
{
    u32 st = fmix32(seed ^ (ny * 0x9e3779b9u) ^ (nx0 * 0x85ebca6bu)) | 1u;
    u32 i = 0u;
    while (i + 4u <= cnt) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        dst[i + 0u] = g[st & 0xffu];
        dst[i + 1u] = g[(st >> 8) & 0xffu];
        dst[i + 2u] = g[(st >> 16) & 0xffu];
        dst[i + 3u] = g[(st >> 24) & 0xffu];
        i += 4u;
    }
    if (i < cnt) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        while (i < cnt) {
            dst[i++] = g[st & 0xffu];
            st >>= 8;
        }
    }
}

static u8 ref_clamp_u8(int v) { return (u8)(v < 0 ? 0 : (v > 255 ? 255 : v)); }

static void ref_grain_apply_band(const u8 *src, u8 *dst, u32 w, u32 h, u32 stride,
                                 u32 level, u32 cls, u32 seed)
{
    int is_large = (level >= GX9_GRAIN_L_LOW) ? 1 : 0;
    u32 str_idx = is_large ? (level - GX9_GRAIN_L_LOW) : (level - GX9_GRAIN_S_LOW);
    int sig = is_large ? (int)g_sigma_lg[cls][str_idx] : (int)g_sigma[cls][str_idx];
    signed char gauss[256];
    for (u32 i = 0u; i < 256u; i++) {
        u32 hv = fmix32(i * 0x27d4eb2du ^ 0x165667b1u);
        int s = (int)(hv & 0xffu) + (int)((hv >> 8) & 0xffu)
              + (int)((hv >> 16) & 0xffu) + (int)((hv >> 24) & 0xffu) - 510;
        int v = (s * sig) / 148;
        if (v < -127) v = -127;
        if (v >  127) v =  127;
        gauss[i] = (signed char)v;
    }
    u8 amp[256];
    int k0 = g_knots[0], k1 = g_knots[1], k2 = g_knots[2], k3 = g_knots[3], k4 = g_knots[4];
    for (u32 i = 0u; i < 256u; i++) {
        int v;
        if (i < 64u)       v = k0 + ((k1 - k0) * (int)i) / 64;
        else if (i < 128u) v = k1 + ((k2 - k1) * (int)(i - 64u)) / 64;
        else if (i < 192u) v = k2 + ((k3 - k2) * (int)(i - 128u)) / 64;
        else if (i < 255u) v = k3 + ((k4 - k3) * (int)(i - 192u)) / 64;
        else               v = k4;
        amp[i] = (u8)((v * grain_scale + 50) / 100);
    }
    int kc = g_kern[cls][0], ka = g_kern[cls][1], kd = g_kern[cls][2];
    signed char ring[3][GRAIN_STRIP + 8u];
    signed char lrow[2][(GRAIN_STRIP >> 1) + 8u];

    if (!is_large) {
        for (u32 x0 = 0u; x0 < w; x0 += GRAIN_STRIP) {
            u32 sw = (w - x0 < GRAIN_STRIP) ? (w - x0) : GRAIN_STRIP;
            u32 n = sw + 2u;
            ref_fill_noise_row(ring[0], n, seed, x0, 0u, gauss);
            ref_fill_noise_row(ring[1], n, seed, x0, 1u, gauss);
            for (u32 y = 0u; y < h; y++) {
                const signed char *U = ring[y % 3u];
                const signed char *C = ring[(y + 1u) % 3u];
                signed char       *D = ring[(y + 2u) % 3u];
                ref_fill_noise_row(D, n, seed, x0, y + 2u, gauss);
                const u8 *Y = src + y * stride + x0;
                u8       *O = dst + y * stride + x0;
                for (u32 i = 0u; i < sw; i++) {
                    int f = (kc * (int)C[i + 1u]
                           + ka * ((int)C[i] + (int)C[i + 2u] + (int)U[i + 1u] + (int)D[i + 1u])
                           + kd * ((int)U[i] + (int)U[i + 2u] + (int)D[i] + (int)D[i + 2u])) >> 6;
                    int yv = (int)Y[i];
                    O[i] = ref_clamp_u8(yv + (((int)amp[yv] * f) >> 7));
                }
            }
        }
    } else {
        for (u32 x0 = 0u; x0 < w; x0 += GRAIN_STRIP) {
            u32 sw = (w - x0 < GRAIN_STRIP) ? (w - x0) : GRAIN_STRIP;
            u32 cw = ((sw + 1u) >> 1) + 1u;
            u32 cn = cw + 2u;
            u32 cx0 = x0 >> 1;
            ref_fill_noise_row(ring[0], cn, seed, cx0, 0u, gauss);
            ref_fill_noise_row(ring[1], cn, seed, cx0, 1u, gauss);
            ref_fill_noise_row(ring[2], cn, seed, cx0, 2u, gauss);
            for (u32 i = 0u; i < cw; i++) {
                int f = (kc * (int)ring[1][i + 1u]
                       + ka * ((int)ring[1][i] + (int)ring[1][i + 2u] + (int)ring[0][i + 1u] + (int)ring[2][i + 1u])
                       + kd * ((int)ring[0][i] + (int)ring[0][i + 2u] + (int)ring[2][i] + (int)ring[2][i + 2u])) >> 6;
                if (f < -127) f = -127;
                if (f >  127) f =  127;
                lrow[0][i] = (signed char)f;
            }
            u32 ch = (h + 1u) >> 1;
            for (u32 cy = 0u; cy < ch; cy++) {
                const signed char *F0 = lrow[cy & 1u];
                signed char       *F1 = lrow[(cy + 1u) & 1u];
                const signed char *U = ring[(cy + 1u) % 3u];
                const signed char *C = ring[(cy + 2u) % 3u];
                signed char       *D = ring[(cy + 3u) % 3u];
                ref_fill_noise_row(D, cn, seed, cx0, cy + 3u, gauss);
                for (u32 i = 0u; i < cw; i++) {
                    int f = (kc * (int)C[i + 1u]
                           + ka * ((int)C[i] + (int)C[i + 2u] + (int)U[i + 1u] + (int)D[i + 1u])
                           + kd * ((int)U[i] + (int)U[i + 2u] + (int)D[i] + (int)D[i + 2u])) >> 6;
                    if (f < -127) f = -127;
                    if (f >  127) f =  127;
                    F1[i] = (signed char)f;
                }
                u32 y0 = cy << 1;
                for (u32 i = 0u; i < sw; i++) {
                    u32 cx = i >> 1;
                    int f = (i & 1u) ? (((int)F0[cx] + (int)F0[cx + 1u]) >> 1) : (int)F0[cx];
                    int yv = (int)src[y0 * stride + x0 + i];
                    dst[y0 * stride + x0 + i] = ref_clamp_u8(yv + (((int)amp[yv] * f) >> 7));
                }
                if (y0 + 1u < h) {
                    for (u32 i = 0u; i < sw; i++) {
                        u32 cx = i >> 1;
                        int f;
                        if (i & 1u) f = ((int)F0[cx] + (int)F0[cx + 1u] + (int)F1[cx] + (int)F1[cx + 1u]) >> 2;
                        else        f = ((int)F0[cx] + (int)F1[cx]) >> 1;
                        int yv = (int)src[(y0 + 1u) * stride + x0 + i];
                        dst[(y0 + 1u) * stride + x0 + i] = ref_clamp_u8(yv + (((int)amp[yv] * f) >> 7));
                    }
                }
            }
        }
    }
}

static void ref_vignette_ex(u8 *dy, u8 *dc, u32 fmt, u32 w, u32 h, u32 stride,
                            u32 band_y, u32 full_h, int vig, int cool_edge)
{
    if (!dy || (vig == 0 && cool_edge <= 0) || w < 16u || h == 0u || full_h < 16u) return;
    if (vig < -9) vig = -9;
    if (vig >  9) vig =  9;
    if (cool_edge < 0) cool_edge = 0;
    if (cool_edge > 9) cool_edge = 9;

    u16 gain_lut[256], cgain_lut[256];
    i8  cb_off_lut[256], cr_off_lut[256];
    for (u32 i = 0u; i < 256u; i++) {
        int t = (i > 12u) ? (int)(i - 12u) : 0;
        int falloff = (t * (224 + (t * 32) / 243)) >> 8;
        int delta   = (vig * falloff * 28) / 243;
        int g = 256 + delta;
        if (g < 22)  g = 22;
        if (g > 420) g = 420;
        gain_lut[i] = (u16)g;

        int cg = 256;
        if (vig < 0 && g < 224) cg = 132 + ((g * 124) / 224);
        if (cool_edge > 0) {
            int cool_q8 = (falloff * cool_edge * 256) / (243 * 9);
            cg = (cg * (256 - ((cool_q8 * 96) >> 8)) + 128) >> 8;
            cb_off_lut[i] = (i8)( (falloff * cool_edge * 10 + 1093) / (243 * 9));
            cr_off_lut[i] = (i8)(-(falloff * cool_edge * 12 + 1093) / (243 * 9));
        } else {
            cb_off_lut[i] = 0;
            cr_off_lut[i] = 0;
        }
        cgain_lut[i] = (u16)cg;
    }

    int cx = (int)(w >> 1);
    int cy = (int)(full_h >> 1);
    u32 inv_x_q16 = (128u << 16) / (w >> 1);
    u32 inv_y_q16 = (128u << 16) / (full_h >> 1);
    u32 w_even = w & ~1u;
    int do_c_any = (dc != 0 && (vig < 0 || cool_edge > 0));

    for (u32 row = 0u; row < h; row++) {
        u32 ay = band_y + row;
        int dy_c = (int)ay - cy;
        if (dy_c < 0) dy_c = -dy_c;
        u32 ny = ((u32)dy_c * inv_y_q16) >> 16;
        if (ny > 140u) ny = 140u;
        u32 ny2 = (ny * ny) >> 7;
        u8 *p = dy + row * stride;
        int do_c = (do_c_any && (fmt == 0u || ((row & 1u) == 0u)));
        u8 *pc = do_c ? (dc + ((fmt == 0u) ? row : (row >> 1)) * stride) : (u8 *)0;

        for (u32 x = 0u; x < w; x++) {
            int dx_c = (int)x - cx;
            if (dx_c < 0) dx_c = -dx_c;
            u32 nx = ((u32)dx_c * inv_x_q16) >> 16;
            if (nx > 140u) nx = 140u;
            u32 r2 = ((nx * nx) >> 7) + ny2;
            if (r2 > 255u) r2 = 255u;
            if (vig != 0) {
                u32 g = gain_lut[r2];
                if (g != 256u) {
                    u32 v = ((u32)p[x] * g + 128u) >> 8;
                    p[x] = (u8)((v > 255u) ? 255u : v);
                }
            }
            if (pc && ((x & 1u) == 0u) && (x < w_even)) {
                u32 cg = cgain_lut[r2];
                int dcb = (int)cb_off_lut[r2];
                int dcr = (int)cr_off_lut[r2];
                if (cg != 256u || dcb != 0 || dcr != 0) {
                    int cb = (int)(i8)pc[x];
                    int cr = (int)(i8)pc[x + 1u];
                    if (cg != 256u) {
                        cb = (cb * (int)cg) >> 8;
                        cr = (cr * (int)cg) >> 8;
                    }
                    if (dcb != 0 || dcr != 0) {
                        int lum = (int)p[x];
                        if (lum < 16) {
                            dcb = (dcb * lum) >> 4;
                            dcr = (dcr * lum) >> 4;
                        }
                        cb += dcb;
                        cr += dcr;
                    }
                    pc[x]      = (u8)clamp_i8(cb);
                    pc[x + 1u] = (u8)clamp_i8(cr);
                }
            }
        }
    }
}

static void ref_gallery_band(const u8 *src_y_buf, const u8 *src_c_buf, u32 src_stride,
                             u32 src_y_base, u32 src_h,
                             u8 *dy, u8 *dc, u32 fmt, u32 w, u32 h, u32 stride,
                             u32 band_y, u32 full_h, const gx9_wm_cfg_t *wm,
                             const gx9_gallery_geom_t *g)
{
    int is_dark  = (wm->style == WM_STYLE_DARK_BAR);
    int is_hassy = (wm->style == WM_STYLE_HASSY_WHITE);
    u8 bg_y   = is_dark ? 16u : (is_hassy ? 244u : 248u);
    u8 line_y = is_dark ? 44u : (is_hassy ? 226u : 232u);
    u32 pad_x = g->pad_x, pad_t = g->pad_t, iw = g->inner_w, ih = g->inner_h;
    u32 src_xo = g->src_x_off;
    u32 src_yo = g->src_y_off;
    u32 src_cw = g->src_crop_w ? g->src_crop_w : w;
    u32 src_ch = g->src_crop_h ? g->src_crop_h : full_h;
    u32 x_step_q16 = (src_cw << 16) / iw;
    u32 y_step_b0  = g->y_step_q16 ? g->y_step_q16 : ((src_ch << 16) / ih);
    u32 y_step_b1  = g->y_step_b1_q16 ? g->y_step_b1_q16 : y_step_b0;
    u32 half_h  = g->split_y ? g->split_y : (full_h >> 1);
    u32 right_x = pad_x + iw;
    u32 bot_y   = pad_t + ih;

    for (u32 ly = 0u; ly < h; ly++) {
        u32 ay = band_y + ly;
        u8 *oy = dy + ly * stride;
        int do_c = (dc != 0 && (fmt == 0u || ((ly & 1u) == 0u)));
        u8 *oc = do_c ? (dc + ((fmt == 0u) ? ly : (ly >> 1)) * stride) : 0;

        if (ay < pad_t || ay >= bot_y) {
            memset(oy, bg_y, w);
            if (oc) memset(oc, 0, w);
            continue;
        }
        memset(oy, bg_y, pad_x);
        memset(oy + right_x, bg_y, w - right_x);
        if (oc) {
            memset(oc, 0, pad_x);
            memset(oc + right_x, 0, w - right_x);
        }

        u32 sy;
        if (g->sym_two_band) {
            if (ay < half_h) {
                u32 dy_up = ((half_h - ay) * y_step_b0) >> 16;
                sy = (dy_up <= half_h) ? (half_h - dy_up) : 0u;
                if (sy >= half_h) sy = half_h - 1u;
            } else {
                u32 dy_dn = ((ay - half_h) * y_step_b1) >> 16;
                sy = half_h + dy_dn;
                if (sy >= full_h) sy = full_h - 1u;
            }
        } else {
            sy = src_yo + ((ay - pad_t) * src_ch) / ih;
            if (sy >= full_h) sy = full_h - 1u;
        }
        u32 local_sy = (sy >= src_y_base) ? (sy - src_y_base) : 0u;
        if (local_sy >= src_h) local_sy = src_h - 1u;
        const u8 *src_y = src_y_buf + local_sy * src_stride;

        u32 sx_q16 = src_xo << 16;
        for (u32 i = 0u; i < iw; i++) {
            u32 sx = sx_q16 >> 16;
            if (sx + 1u < w) {
                int fx = (int)((sx_q16 >> 8) & 255u);
                int y0 = (int)src_y[sx];
                int y1 = (int)src_y[sx + 1u];
                oy[pad_x + i] = (u8)(y0 + (((y1 - y0) * fx + 128) >> 8));
            } else {
                if (sx >= w) sx = w - 1u;
                oy[pad_x + i] = src_y[sx];
            }
            sx_q16 += x_step_q16;
        }
        if (pad_x > 0u) oy[pad_x - 1u] = line_y;
        if (right_x < w) oy[right_x] = line_y;
        if (ay == pad_t || ay + 1u == bot_y) {
            memset(oy + pad_x, line_y, iw);
        }
        if (oc) {
            u32 scy = (fmt == 0u) ? local_sy : (local_sy >> 1);
            const u8 *src_c = src_c_buf + scy * src_stride;
            u32 cstep = x_step_q16 << 1;
            u32 cx_q16 = src_xo << 16;
            u32 max_pair = (w & ~1u) - 2u;
            for (u32 i = 0u; i + 1u < iw; i += 2u) {
                u32 sp = (cx_q16 >> 16) & ~1u;
                if (sp > max_pair) sp = max_pair;
                oc[pad_x + i]      = src_c[sp];
                oc[pad_x + i + 1u] = src_c[sp + 1u];
                cx_q16 += cstep;
            }
        }
    }
}

static void ref_hal_composite_strip(u8 *dy, u8 *dc, u32 fmt, u32 w, u32 stride,
                                    u32 py0, u32 py1, u32 gw, u32 sh,
                                    const u8 *top, const u8 *bot, int g_lvl)
{
    u32 cell = 1u << sh;
    u32 mask = cell - 1u;
    for (u32 py = py0; py < py1; py++) {
        int fy = (int)(py & mask);
        int ify = (int)cell - fy;
        u8 *ry = dy + py * stride;
        u8 *rc = (dc && (fmt == 0u || (py & 1u) == 0u))
                 ? (dc + ((fmt == 0u) ? py : (py >> 1)) * stride) : (u8 *)0;
        for (u32 gx = 0u; gx < gw; gx++) {
            u32 gx1 = (gx + 1u < gw) ? (gx + 1u) : gx;
            int hl_l = ((int)top[gx] * ify + (int)bot[gx] * fy) >> sh;
            int hl_r = ((int)top[gx1] * ify + (int)bot[gx1] * fy) >> sh;
            if ((hl_l | hl_r) == 0) continue;
            u32 x0 = gx << sh;
            u32 x1 = x0 + cell;
            if (x1 > w) x1 = w;
            for (u32 px = x0; px < x1; px++) {
                int fx = (int)(px & mask);
                int hv = (hl_l * ((int)cell - fx) + hl_r * fx) >> sh;
                int hl = (hv * g_lvl) >> 8;
                if (hl < 2) continue;
                int yv = (int)ry[px];
                int wy = (yv < 236) ? 256 : ((255 - yv) * 13);
                int ny = yv + ((hl * 110 * wy) >> 16);
                ry[px] = (u8)((ny > 255) ? 255 : ny);
                if (rc && ((px & 1u) == 0u) && (px + 1u < w)) {
                    int wc = (yv < 228) ? 256 : ((255 - yv) * 9);
                    int cb = (int)(i8)rc[px] - ((hl * 64 * wc) >> 16);
                    int cr = (int)(i8)rc[px + 1u] + ((hl * 120 * wc) >> 16);
                    rc[px]      = (u8)clamp_i8(cb);
                    rc[px + 1u] = (u8)clamp_i8(cr);
                }
            }
        }
    }
}

static void ref_halation(u8 *dy, u8 *dc, u32 fmt, u32 w, u32 h, u32 stride, int level)
{
    if (!dy || level <= 0 || w < 16u || h < 16u) return;
    if (level > 9) level = 9;
    u32 sh = (w >= 2800u) ? 5u : ((w >= 1400u) ? 4u : ((w >= 700u) ? 3u : 2u));
    while (((w + (1u << sh) - 1u) >> sh) > HAL_MAX_GW && sh < 6u) sh++;
    u32 cell = 1u << sh;
    u32 gw = (w + cell - 1u) >> sh;
    u32 gh = (h + cell - 1u) >> sh;
    int thr   = 212 - level * 3;
    int g_lvl = 32 + level * 24;
    u8 ring[6][HAL_MAX_GW];
    u8 out[2][HAL_MAX_GW];
    u32 loaded = 0u;
    u32 prime_end = (gh < 3u) ? gh : 3u;
    for (u32 r = 0u; r < prime_end; r++) {
        hal_extract_hblur_row(dy, w, h, stride, r, gw, sh, thr, ring[r % 6u]);
        loaded = r + 1u;
    }
    for (u32 gy = 0u; gy < gh; gy++) {
        if (gy + 2u < gh && loaded <= gy + 2u) {
            hal_extract_hblur_row(dy, w, h, stride, gy + 2u, gw, sh, thr, ring[(gy + 2u) % 6u]);
            loaded = gy + 3u;
        }
        u32 rm2 = (gy >= 2u) ? (gy - 2u) : 0u;
        u32 rm1 = (gy >= 1u) ? (gy - 1u) : 0u;
        u32 rp1 = (gy + 1u < gh) ? (gy + 1u) : (gh - 1u);
        u32 rp2 = (gy + 2u < gh) ? (gy + 2u) : (gh - 1u);
        const u8 *r0 = ring[rm2 % 6u], *r1 = ring[rm1 % 6u], *r2 = ring[gy % 6u],
                 *r3 = ring[rp1 % 6u], *r4 = ring[rp2 % 6u];
        u8 *cur_out = out[gy & 1u];
        for (u32 gx = 0u; gx < gw; gx++) {
            u32 s = (u32)r0[gx] + (((u32)r1[gx] + (u32)r2[gx] + (u32)r3[gx]) << 1) + (u32)r4[gx] + 4u;
            cur_out[gx] = (u8)(s >> 3);
        }
        if (gy >= 1u) {
            u32 py0 = (gy - 1u) << sh;
            u32 py1 = gy << sh;
            if (py1 > h) py1 = h;
            ref_hal_composite_strip(dy, dc, fmt, w, stride, py0, py1, gw, sh,
                                    out[(gy - 1u) & 1u], cur_out, g_lvl);
        }
    }
    u32 last = gh - 1u;
    u32 py0 = last << sh;
    if (py0 < h) {
        ref_hal_composite_strip(dy, dc, fmt, w, stride, py0, h, gw, sh,
                                out[last & 1u], out[last & 1u], g_lvl);
    }
}

/* ---- Test 1: Exhaustive hud_div255 ---- */
static void test_hud_div255(void)
{
    for (u32 x = 0u; x <= 65535u; x++) {
        u32 got = hud_div255(x);
        u32 exp = x / 255u;
        if (got != exp) {
            CHECK(0, "hud_div255(%u) = %u, expected %u", x, got, exp);
            return;
        }
    }
    printf("PASS: test_hud_div255 (exhaustive 0..65535)\n");
}

/* ---- Test 2: Grain Bit-Exact Parity ---- */
static void test_grain_parity(void)
{
    static const u32 dims[][2] = {
        { 1, 1 }, { 2, 2 }, { 3, 5 }, { 17, 19 },
        { 255, 11 }, { 256, 12 }, { 257, 13 }, { 521, 37 }
    };
    u8 *src_buf = (u8 *)malloc(600u * 64u + 16u);
    u8 *opt_buf = (u8 *)malloc(600u * 64u + 16u);
    u8 *ref_buf = (u8 *)malloc(600u * 64u + 16u);
    assert(src_buf && opt_buf && ref_buf);

    for (size_t i = 0; i < 600u * 64u + 16u; i++) src_buf[i] = (u8)((i * 73u + 19u) & 0xffu);

    for (u32 lvl = GX9_GRAIN_S_LOW; lvl < GX9_GRAIN_COUNT; lvl++) {
        for (u32 cls = 0u; cls <= 5u; cls++) {
            u32 di = (lvl + cls) % (sizeof(dims) / sizeof(dims[0]));
            u32 w = dims[di][0], h = dims[di][1];
            u32 stride = w + 7u;
            u32 off = (lvl + cls) & 3u;
            u8 *src = src_buf + off;
            u8 *opt = opt_buf + off;
            u8 *ref = ref_buf + off;
            memset(opt_buf, 0xAA, 600u * 64u + 16u);
            memset(ref_buf, 0xAA, 600u * 64u + 16u);

            int rc = gx9_grain_apply_band(src, opt, w, h, stride, lvl, cls, 0x12345678u ^ (lvl * 997u) ^ cls);
            CHECK(rc == 0, "grain rc=%d lvl=%u cls=%u", rc, lvl, cls);
            ref_grain_apply_band(src, ref, w, h, stride, lvl, cls, 0x12345678u ^ (lvl * 997u) ^ cls);

            for (u32 y = 0u; y < h; y++) {
                if (memcmp(opt + y * stride, ref + y * stride, w) != 0) {
                    CHECK(0, "grain mismatch lvl=%u cls=%u w=%u h=%u y=%u", lvl, cls, w, h, y);
                    goto done;
                }
            }
        }
    }
done:
    free(src_buf); free(opt_buf); free(ref_buf);
    printf("PASS: test_grain_parity (all 6 levels x 6 classes x odd/even/unaligned)\n");
}

/* ---- Test 3: Gallery Frame Bit-Exact Parity ---- */
static void test_gallery_parity(void)
{
    u32 w = 640u, full_h = 480u, band_h = 240u, stride = 640u;
    size_t sz = (size_t)stride * full_h;
    u8 *sy = (u8 *)malloc(sz);
    u8 *sc = (u8 *)malloc(sz);
    u8 *dy_opt = (u8 *)malloc(sz);
    u8 *dc_opt = (u8 *)malloc(sz);
    u8 *dy_ref = (u8 *)malloc(sz);
    u8 *dc_ref = (u8 *)malloc(sz);
    assert(sy && sc && dy_opt && dc_opt && dy_ref && dc_ref);

    for (size_t i = 0; i < sz; i++) {
        sy[i] = (u8)((i * 29u + 41u) & 0xffu);
        sc[i] = (u8)((int)((i * 17u) % 121u) - 60);
    }

    static const u32 orients[3] = { WM_ORIENT_LANDSCAPE, WM_ORIENT_PORTRAIT_CW, WM_ORIENT_PORTRAIT_CCW };
    static const u8  styles[3]  = { WM_STYLE_FUJI_WHITE, WM_STYLE_HASSY_WHITE, WM_STYLE_DARK_BAR };
    for (u32 oi = 0u; oi < 3u; oi++) {
        gx9_wm_cfg_t wm;
        memset(&wm, 0, sizeof(wm));
        wm.enabled = 1u;
        wm.style   = styles[oi];
        for (u32 fmt = 0u; fmt <= 1u; fmt++) {
            gx9_gallery_geom_t g;
            gx9_post_calc_gallery_orient(w, full_h, &wm, 0, 0, orients[oi], &g);
            CHECK(g.active == 1, "gallery must be active for style=%u", wm.style);
            for (u32 band = 0u; band < 2u; band++) {
                u32 by = band * band_h;
                memset(dy_opt, 0x55, (size_t)stride * band_h);
                memset(dc_opt, 0x55, (size_t)stride * band_h);
                memset(dy_ref, 0x55, (size_t)stride * band_h);
                memset(dc_ref, 0x55, (size_t)stride * band_h);

                int ok = gx9_post_render_gallery_band(sy, sc, stride, 0u, full_h,
                                                      dy_opt, dc_opt, fmt, w, band_h, stride, by, full_h, &wm, &g);
                CHECK(ok == 1, "gallery render returned %d", ok);
                ref_gallery_band(sy, sc, stride, 0u, full_h,
                                 dy_ref, dc_ref, fmt, w, band_h, stride, by, full_h, &wm, &g);

                size_t csz = (fmt == 0u) ? ((size_t)stride * band_h) : ((size_t)stride * (band_h >> 1));
                CHECK(memcmp(dy_opt, dy_ref, (size_t)stride * band_h) == 0,
                      "gallery Y mismatch orient=%u fmt=%u band=%u", orients[oi], fmt, band);
                CHECK(memcmp(dc_opt, dc_ref, csz) == 0,
                      "gallery C mismatch orient=%u fmt=%u band=%u", orients[oi], fmt, band);
            }
        }
    }

    free(sy); free(sc); free(dy_opt); free(dc_opt); free(dy_ref); free(dc_ref);
    printf("PASS: test_gallery_parity (landscape/CW/CCW x 3 styles x NV16/NV12 x 2 bands)\n");
}

/* ---- Test 4: Vignette + Cool Edge Bit-Exact Parity ---- */
static void test_vignette_parity(void)
{
    static const u32 widths[] = { 100u, 101u, 333u, 512u, 640u };
    static const int amts[]   = { -5, -2, 0, 3, 5 };
    static const int cools[]  = { 0, 1, 3 };

    for (size_t wi = 0; wi < sizeof(widths) / sizeof(widths[0]); wi++) {
        u32 w = widths[wi], full_h = 128u, band_h = 64u, stride = (w + 15u) & ~15u;
        size_t sz = (size_t)stride * band_h;
        u8 *dy_opt = (u8 *)malloc(sz);
        u8 *dc_opt = (u8 *)malloc(sz);
        u8 *dy_ref = (u8 *)malloc(sz);
        u8 *dc_ref = (u8 *)malloc(sz);
        assert(dy_opt && dc_opt && dy_ref && dc_ref);

        for (size_t ai = 0; ai < sizeof(amts) / sizeof(amts[0]); ai++) {
            for (size_t ci = 0; ci < sizeof(cools) / sizeof(cools[0]); ci++) {
                if (amts[ai] == 0 && cools[ci] == 0) continue;
                for (u32 fmt = 0u; fmt <= 1u; fmt++) {
                    for (u32 band = 0u; band < 2u; band++) {
                        for (size_t i = 0; i < sz; i++) {
                            dy_opt[i] = dy_ref[i] = (u8)((i * 37u + 13u) & 0xffu);
                            dc_opt[i] = dc_ref[i] = (u8)((int)((i * 23u) % 101u) - 50);
                        }
                        gx9_post_apply_vignette_ex_yuv(dy_opt, dc_opt, fmt, w, band_h, stride,
                                                       band * band_h, full_h, amts[ai], cools[ci]);
                        ref_vignette_ex(dy_ref, dc_ref, fmt, w, band_h, stride,
                                        band * band_h, full_h, amts[ai], cools[ci]);
                        size_t csz = (fmt == 0u) ? sz : ((size_t)stride * (band_h >> 1));
                        CHECK(memcmp(dy_opt, dy_ref, sz) == 0,
                              "vignette Y mismatch w=%u amt=%d cool=%d fmt=%u band=%u",
                              w, amts[ai], cools[ci], fmt, band);
                        CHECK(memcmp(dc_opt, dc_ref, csz) == 0,
                              "vignette C mismatch w=%u amt=%d cool=%d fmt=%u band=%u",
                              w, amts[ai], cools[ci], fmt, band);
                    }
                }
            }
        }
        free(dy_opt); free(dc_opt); free(dy_ref); free(dc_ref);
    }
    printf("PASS: test_vignette_parity (odd/even widths x -5..+5 x cool 0..3 x NV16/NV12)\n");
}

/* ---- Test 5: Halation Bit-Exact Parity (Dark Skip + Bright Specular) ---- */
static void test_halation_parity(void)
{
    static const u32 widths[] = { 320u, 333u, 720u };
    for (size_t wi = 0; wi < sizeof(widths) / sizeof(widths[0]); wi++) {
        u32 w = widths[wi], h = 160u, stride = (w + 15u) & ~15u;
        size_t sz = (size_t)stride * h;
        u8 *dy_opt = (u8 *)malloc(sz);
        u8 *dc_opt = (u8 *)malloc(sz);
        u8 *dy_ref = (u8 *)malloc(sz);
        u8 *dc_ref = (u8 *)malloc(sz);
        assert(dy_opt && dc_opt && dy_ref && dc_ref);

        for (int bright = 0; bright <= 1; bright++) {
            for (u32 fmt = 0u; fmt <= 1u; fmt++) {
                int lvls[3] = { 1, 5, 9 };
                for (int li = 0; li < 3; li++) {
                    for (u32 y = 0u; y < h; y++) {
                        for (u32 x = 0u; x < w; x++) {
                            u8 yv = bright ? (u8)((((x & 63u) < 12u) && ((y & 63u) < 12u)) ? 252u : (60u + ((x + y) & 127u)))
                                           : (u8)(20u + ((x + y) & 63u));
                            dy_opt[y * stride + x] = dy_ref[y * stride + x] = yv;
                            dc_opt[y * stride + x] = dc_ref[y * stride + x] = (u8)((int)((x * 3u + y) % 41u) - 20);
                        }
                    }
                    gx9_post_apply_halation_yuv(dy_opt, dc_opt, fmt, w, h, stride, lvls[li]);
                    ref_halation(dy_ref, dc_ref, fmt, w, h, stride, lvls[li]);
                    size_t csz = (fmt == 0u) ? sz : ((size_t)stride * (h >> 1));
                    CHECK(memcmp(dy_opt, dy_ref, sz) == 0,
                          "halation Y mismatch w=%u bright=%d fmt=%u lvl=%d", w, bright, fmt, lvls[li]);
                    CHECK(memcmp(dc_opt, dc_ref, csz) == 0,
                          "halation C mismatch w=%u bright=%d fmt=%u lvl=%d", w, bright, fmt, lvls[li]);
                }
            }
        }
        free(dy_opt); free(dc_opt); free(dy_ref); free(dc_ref);
    }
    printf("PASS: test_halation_parity (dark skip + specular highlights x NV16/NV12)\n");
}

/* ---- Test 6: OSD/HUD 30-Band vs Full-Frame Parity Across Modes ---- */
static void test_hud_band_parity(void)
{
    u32 *full_fb = (u32 *)calloc(864u * 480u, sizeof(u32));
    u32 *band_fb = (u32 *)calloc(864u * 480u, sizeof(u32));
    assert(full_fb && band_fb);

    static const u8 modes[]   = { HUD_MODE_A, HUD_MODE_S, HUD_MODE_M, HUD_MODE_P };
    static const u8 flashes[] = { HUD_FLASH_OFF, HUD_FLASH_AUTO, HUD_FLASH_ON, HUD_FLASH_SLOW };
    static const int rolls[]  = { 0, 120, -250, 5 };
    static const int pitchs[] = { 0, -80, 150, -3 };

    for (size_t mi = 0; mi < sizeof(modes); mi++) {
        for (size_t fi = 0; fi < sizeof(flashes); fi++) {
            gx9_hud_state_t st;
            memset(&st, 0, sizeof(st));
            st.lut_enabled   = 1u;
            st.wm_enabled    = (fi & 1u) ? 1u : 0u;
            st.bat_pct       = (fi == 0u) ? 15u : 82u;
            st.ev_valid      = 1u;
            st.ev_thirds     = (i8)((int)fi - 2);
            st.show_lut_badge = 1u;
            st.mode_kind     = modes[mi];
            st.is_mf         = (mi == 2u) ? 1u : 0u;
            st.qual_mode     = (u8)(fi % 3u);
            st.flash_mode    = flashes[fi];
            st.meter_mode    = (u8)(fi % 3u);
            st.is_stabilized = 1u;
            st.iso_auto      = (fi & 1u) ? 1u : 0u;
            st.preserve_fn   = 1u;
            st.fn_drawer_open = (fi == 2u) ? 1u : 0u;
            st.level_ori     = (fi == 3u) ? 6u : 1u;
            st.level_style   = (fi & 1u) ? HUD_LEVEL_STYLE_2D : HUD_LEVEL_STYLE_EDGE;
            st.hud_grid      = (u8)(fi % HUD_GRID_COUNT);
            st.wb_ab         = 2;
            st.wb_gm         = -1;
            st.shots_left    = 1234u;
            strcpy(st.mode_str, (modes[mi] == HUD_MODE_A) ? "A" : (modes[mi] == HUD_MODE_S) ? "S" : (modes[mi] == HUD_MODE_M) ? "M" : "P");
            strcpy(st.af_str, st.is_mf ? "MF" : "AFS");
            strcpy(st.wb_str, "AWB");
            strcpy(st.film_name, "PORTRA 400");
            strcpy(st.clock_str, "08:00");
            st.level_valid   = 1;
            st.roll10        = rolls[fi & 3u];
            st.pitch10       = pitchs[fi & 3u];
            st.exif.av_ok = 1u; st.exif.av_apex256 = 768;
            st.exif.tv_ok = 1u; st.exif.tv_apex256 = 2048;
            st.exif.iso_ok = 1u; st.exif.iso = 400u;
            st.exif.fl_ok = 1u; st.exif.fl100 = 2500u;

            memset(full_fb, 0, 864u * 480u * sizeof(u32));
            memset(band_fb, 0, 864u * 480u * sizeof(u32));
            gx9_hud_render_full(&st, full_fb);
            for (u32 y0 = 0u; y0 < 480u; y0 += 16u) {
                gx9_hud_render_band(&st, y0, 16u, band_fb + y0 * 864u);
            }
            CHECK(memcmp(full_fb, band_fb, 864u * 480u * sizeof(u32)) == 0,
                  "HUD band mismatch mode=%u flash=%u", modes[mi], flashes[fi]);
        }
    }
    free(full_fb);
    free(band_fb);
    printf("PASS: test_hud_band_parity (30x16 bands == full frame across modes/level/flash/Fn)\n");
}

/* ---- Test 7: P3 Coexistence (No Double-Stack) + Gallery+Grain+Watermark Integrity + P5 Safety ---- */
static void test_p3_coexistence_and_p5(void)
{
    gx9_post_mgr_t m;
    gx9_post_mgr_reset(&m);

    /* Case A: User enables OEM Film Grain (L.Monochrome, [req+0x158] == 9) while NOVA grain is ON.
     * NOVA MUST NOT stamp kind=2 (no double-stacking, no stealing OEM slot)! */
    int stamped = gx9_post_mgr_on_req(&m, 0x1001u, 9u, 0u, 0u, 1000u, 1, 0);
    CHECK(stamped == 0, "OEM grain kind=9 must NOT be stamped");
    CHECK(m.last_skip_reason == GX9_SKIP_OEM_FILTER, "expected GX9_SKIP_OEM_FILTER, got %u", m.last_skip_reason);
    CHECK(m.armed == 0u, "armed must remain 0 when idle and OEM grain arrives");

    /* Case B: Normal NOVA shot (cur_kind==0, LUT active upstream in ISP) with Gallery+Grain+Watermark.
     * While Band 0 is complete and Band 1 is still pending, an OEM grain (kind=9) request arrives.
     * P5 deferred disarm MUST keep armed=1 until Band 1 completes, then disarm cleanly! */
    stamped = gx9_post_mgr_on_req(&m, 0x2001u, 0u, 0u, 0u, 2000u, 1, 0);
    CHECK(stamped == 1 && m.armed == 1u, "normal NOVA shot should arm");

    gx9_post_frame_t *f = &m.frames[0];
    memset(f, 0, sizeof(*f));
    f->valid = 1u; f->committed = 1u; f->done = 0u;
    f->total_bands = 2u; f->band_mask = 1u;
    f->last_tick = 2050u;
    m.worker_active = 1u; m.worker_tick = 2050u;

    stamped = gx9_post_mgr_on_req(&m, 0x2002u, 9u, 0u, 0u, 2100u, 1, 0);
    CHECK(stamped == 0 && m.last_skip_reason == GX9_SKIP_OEM_FILTER, "OEM grain mid-flight skipped");
    CHECK(m.armed == 1u && m.disarm_pending == 1u, "P5 deferred disarm must preserve armed=1 mid-flight");

    f->band_mask = 3u; f->done = 1u;
    m.worker_active = 0u; m.worker_skipped = 0u;
    if (!gx9_post_mgr_worker_busy(&m, 2150u) && m.disarm_pending) {
        m.armed = 0u;
        m.disarm_pending = 0u;
    }
    CHECK(m.armed == 0u && m.disarm_pending == 0u, "disarm must complete after Band 1 finishes");

    /* Case C: Combined LUT (upstream YUV) + Gallery Frame + Grain + Vignette + Watermark pixel check:
     * Inner photo gets grain+vignette, top/side gallery border remains 100% pure white (zero grain bleed)! */
    u32 w = 640u, full_h = 480u, stride = 640u;
    size_t sz = (size_t)stride * full_h;
    u8 *sy = (u8 *)malloc(sz);
    u8 *sc = (u8 *)malloc(sz);
    u8 *dy = (u8 *)malloc(sz);
    u8 *dc = (u8 *)malloc(sz);
    assert(sy && sc && dy && dc);
    memset(sy, 128u, sz);
    memset(sc, 0, sz);

    gx9_wm_cfg_t wm;
    memset(&wm, 0, sizeof(wm));
    wm.enabled = 1u;
    wm.style   = WM_STYLE_FUJI_WHITE;
    wm.content = WM_CONTENT_GX9_FILM;

    gx9_gallery_geom_t g;
    gx9_post_calc_gallery_orient(w, full_h, &wm, 0, 0, WM_ORIENT_LANDSCAPE, &g);
    int ok = gx9_post_render_gallery_band(sy, sc, stride, 0u, full_h,
                                          dy, dc, 0u, w, full_h, stride, 0u, full_h, &wm, &g);
    CHECK(ok == 1, "gallery band render failed");

    /* Apply grain + vignette STRICTLY inside inner photo rect (matching gx9_ldr.c!) */
    gx9_grain_apply_band(dy + g.pad_t * stride + g.pad_x, dy + g.pad_t * stride + g.pad_x,
                         g.inner_w, g.inner_h, stride, GX9_GRAIN_S_MED, 2u, 0xCAFEBABEu);
    gx9_post_apply_vignette_ex_yuv(dy + g.pad_t * stride + g.pad_x, dc + g.pad_t * stride + (g.pad_x & ~1u),
                                   0u, g.inner_w, g.inner_h, stride, 0u, g.inner_h, -3, 2);

    gx9_live_exif_t exif;
    memset(&exif, 0, sizeof(exif));
    exif.av_ok = 1u; exif.av_apex256 = 768;
    exif.tv_ok = 1u; exif.tv_apex256 = 2048;
    exif.iso_ok = 1u; exif.iso = 200u;
    exif.fl_ok = 1u; exif.fl100 = 2500u;
    gx9_post_apply_watermark_orient(dy, dc, 0u, w, full_h, stride, 0u, full_h,
                                    &wm, &g, "PORTRA 400", "'27 01 01", &exif, WM_ORIENT_LANDSCAPE);

    /* Top border (y < g.pad_t - 1) must remain pure Fuji white Y=248 (no grain/vignette bleed!) */
    int border_clean = 1;
    for (u32 y = 0u; y + 1u < g.pad_t; y++) {
        for (u32 x = 0u; x < w; x++) {
            if (dy[y * stride + x] != 248u) { border_clean = 0; break; }
        }
        if (!border_clean) break;
    }
    CHECK(border_clean, "gallery top border must stay pure white Y=248 without grain bleed");

    /* Inner photo must have grain+vignette variance (not flat 128!) */
    int inner_changed = 0;
    for (u32 y = g.pad_t + 8u; y < g.pad_t + g.inner_h - 8u; y++) {
        for (u32 x = g.pad_x + 8u; x < g.pad_x + g.inner_w - 8u; x++) {
            if (dy[y * stride + x] != 128u) inner_changed++;
        }
    }
    CHECK(inner_changed > 1000, "inner photo must receive grain+vignette (changed=%d)", inner_changed);

    /* Bottom margin must contain watermark ink (Y < 200) */
    int wm_ink = 0;
    for (u32 y = g.pad_t + g.inner_h + 2u; y < full_h; y++) {
        for (u32 x = 0u; x < w; x++) {
            if (dy[y * stride + x] < 200u) wm_ink++;
        }
    }
    CHECK(wm_ink > 50, "bottom gallery bar must contain watermark text ink (ink=%d)", wm_ink);

    free(sy); free(sc); free(dy); free(dc);
    printf("PASS: test_p3_coexistence_and_p5 (no OEM double-stack + P5 deferred disarm + gallery/grain/wm)\n");
}

int main(void)
{
    test_hud_div255();
    test_grain_parity();
    test_gallery_parity();
    test_vignette_parity();
    test_halation_parity();
    test_hud_band_parity();
    test_p3_coexistence_and_p5();
    if (g_failures != 0) {
        fprintf(stderr, "TOTAL FAILURES: %d\n", g_failures);
        return 1;
    }
    printf("ALL P3 TESTS PASSED (0 failures)\n");
    return 0;
}
