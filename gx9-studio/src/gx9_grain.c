/* GX9 G9-Class Film Grain Engine (Zero-FPU, no libc, ~6 KiB static work memory) */
#include "gx9_grain.h"

#define GRAIN_STRIP 256u
#define GRAIN_MAXW  6000u

/* Calibrated subtle-to-rich organic 35mm film grain sigma per (cls, strength 0..2):
 * Fine 3x3 silver-halide texture; LOW=subtle Portra 400, MED=classic Tri-X, HIGH=rich pushed 1600 */
static const u8 g_sigma[6][3] = {
    {  5, 10, 16 }, {  7, 14, 22 }, {  8, 16, 26 },
    {  9, 18, 30 }, { 10, 20, 34 }, { 12, 24, 40 }
};

/* Slightly boosted sigma for Large 2x2 bilinear grain to compensate bilinear variance attenuation */
static const u8 g_sigma_lg[6][3] = {
    {  7, 13, 21 }, {  9, 17, 27 }, { 10, 20, 32 },
    { 12, 23, 37 }, { 13, 26, 42 }, { 15, 30, 48 }
};

/* 3x3 symmetric kernel weights (center, axial, diagonal), sum = 64 — fine organic grain */
static const u8 g_kern[6][3] = {
    { 40, 5, 1 }, { 40, 5, 1 }, { 40, 5, 1 },
    { 40, 5, 1 }, { 40, 5, 1 }, { 36, 6, 1 }
};

/* G9 tone-dependent grain amplitude curve: peaks in midtones, rolls off in blacks/highlights */
static const u8 g_knots[5] = { 56, 64, 115, 98, 56 };

static const char * const g_grain_names[GX9_GRAIN_COUNT] = {
    "OFF", "S-LO", "S-MD", "S-HI", "L-LO", "L-MD", "L-HI"
};

/* Static work buffers (~3.3 KiB total in BSS); signed i8 centered at 0 for fast inner loop */
/* Packed stores into byte storage require aligned rows and alias-safe access. */
typedef u32 grain_word_t __attribute__((__may_alias__));
static signed char g_ring[3][GRAIN_STRIP + 8u] __attribute__((aligned(4)));
_Static_assert(sizeof g_ring[0] % 4u == 0, "grain row alignment");
static signed char g_lrow[2][(GRAIN_STRIP >> 1) + 8u];
static signed char g_gauss[256];
static u8          g_amp[256];
static int         g_cur_sig = -1;
static int         g_cur_scale = -1;

const char *gx9_grain_name(u32 level)
{
    return (level < GX9_GRAIN_COUNT) ? g_grain_names[level] : "OFF";
}

static inline u32 fmix32(u32 v)
{
    v ^= v >> 16;
    v *= 0x85ebca6bu;
    v ^= v >> 13;
    v *= 0xc2b2ae35u;
    v ^= v >> 16;
    return v;
}

/* Build 256-entry zero-FPU signed normal quantile table centered at 0 (-127..+127) */
static void build_gauss_table(int sigma)
{
    for (u32 i = 0u; i < 256u; i++) {
        u32 h = fmix32(i * 0x27d4eb2du ^ 0x165667b1u);
        int s = (int)(h & 0xffu) + (int)((h >> 8) & 0xffu)
              + (int)((h >> 16) & 0xffu) + (int)((h >> 24) & 0xffu) - 510;
        int v = (s * sigma) / 148;
        if (v < -127) v = -127;
        if (v >  127) v =  127;
        g_gauss[i] = (signed char)v;
    }
}

static int grain_scale=100;
void gx9_grain_exposure(int thirds, u32 iso, int enabled)
{
    int scale=100;
    if(enabled) {
        if(thirds>6) thirds=6;
        if(thirds< -6) thirds=-6;
        scale-=thirds*4;
        /* Keep shadow texture, reduce synthetic grain over high ISO sensor noise. */
        if(iso>=3200) scale-=24;
        else if(iso>=1600) scale-=14;
        else if(iso>=800) scale-=6;
    }
    if(scale!=grain_scale){
        grain_scale=scale;
        g_cur_sig=-1;
    }
}
static void build_amp_table(void)
{
    int k0 = g_knots[0], k1 = g_knots[1], k2 = g_knots[2], k3 = g_knots[3], k4 = g_knots[4];
    for (u32 i = 0u; i < 256u; i++) {
        int v;
        if (i < 64u)       v = k0 + ((k1 - k0) * (int)i) / 64;
        else if (i < 128u) v = k1 + ((k2 - k1) * (int)(i - 64u)) / 64;
        else if (i < 192u) v = k2 + ((k3 - k2) * (int)(i - 128u)) / 64;
        else if (i < 255u) v = k3 + ((k4 - k3) * (int)(i - 192u)) / 64;
        else               v = k4;
        g_amp[i] = (u8)((v*grain_scale+50)/100);
    }
}

/* Fast 4-pixel-per-step PRNG noise row generator (static ring buffers are 4-byte aligned) */
static void fill_noise_row(signed char *dst, u32 cnt, u32 seed, u32 nx0, u32 ny)
{
    const signed char *g = g_gauss;
    u32 st = fmix32(seed ^ (ny * 0x9e3779b9u) ^ (nx0 * 0x85ebca6bu)) | 1u;
    u32 i = 0u;
    grain_word_t *d32 = (grain_word_t *)(void *)dst;
    for (; i + 4u <= cnt; i += 4u) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        *d32++ = (u32)(u8)g[st & 0xffu]
               | ((u32)(u8)g[(st >> 8) & 0xffu] << 8)
               | ((u32)(u8)g[(st >> 16) & 0xffu] << 16)
               | ((u32)(u8)g[(st >> 24) & 0xffu] << 24);
    }
    if (i < cnt) {
        st ^= st << 13; st ^= st >> 17; st ^= st << 5;
        while (i < cnt) {
            dst[i++] = g[st & 0xffu];
            st >>= 8;
        }
    }
}

/* Filter one coarse 3x3 noise row into out[0..cnt-1] (signed i8, centered at 0) */
static void filter_noise_row(signed char *out, u32 cnt,
                             const signed char *U, const signed char *C, const signed char *D,
                             int kc, int ka, int kd)
{
    int sm = (int)U[0] + (int)D[0], mm = (int)C[0];
    int s0 = (int)U[1] + (int)D[1], m0 = (int)C[1];
    for (u32 i = 0u; i < cnt; i++) {
        int sp = (int)U[i + 2u] + (int)D[i + 2u];
        int mp = (int)C[i + 2u];
        int f  = (kc * m0 + ka * (mm + mp + s0) + kd * (sm + sp)) >> 6;
        if (f < -127) f = -127;
        if (f >  127) f =  127;
        out[i] = (signed char)f;
        sm = s0; s0 = sp; mm = m0; m0 = mp;
    }
}

static inline u8 apply_px(int yv, int f, const u8 *amp)
{
    int nv = yv + (((int)amp[yv] * f) >> 7);
#ifdef __arm__
    __asm__("usat %0, #8, %1" : "=r"(nv) : "r"(nv));
#else
    if (nv < 0) nv = 0; else if (nv > 255) nv = 255;
#endif
    return (u8)nv;
}

int gx9_grain_apply_band(const u8 *src, u8 *dst, u32 w, u32 h, u32 stride,
                         u32 level, u32 cls, u32 seed)
{
    if (level < GX9_GRAIN_S_LOW || level >= GX9_GRAIN_COUNT || cls > 5u) return -1;
    if (!src || !dst || w == 0u || h == 0u || w > GRAIN_MAXW || stride < w) return -1;

    int is_large = (level >= GX9_GRAIN_L_LOW) ? 1 : 0;
    u32 str_idx  = is_large ? (level - GX9_GRAIN_L_LOW) : (level - GX9_GRAIN_S_LOW);
    int sig      = is_large ? (int)g_sigma_lg[cls][str_idx] : (int)g_sigma[cls][str_idx];
    if (sig != g_cur_sig || grain_scale != g_cur_scale) {
        build_gauss_table(sig);
        build_amp_table();
        g_cur_sig = sig;
        g_cur_scale = grain_scale;
    }

    int kc = (int)g_kern[cls][0];
    int ka = (int)g_kern[cls][1];
    int kd = (int)g_kern[cls][2];
    const u8 *amp = g_amp;

    if (!is_large) {
        /* SMALL (Fine 3x3 silver-halide grain at native 1:1 resolution):
         * Pointer-rotated ring buffer + 4x unrolled inner loop + specialized {40,5,1} shift-add kernel
         * (100% bit-exact to original scalar path!). */
        int std_kern = (kc == 40 && ka == 5 && kd == 1);
        for (u32 x0 = 0u; x0 < w; x0 += GRAIN_STRIP) {
            u32 sw = (w - x0 < GRAIN_STRIP) ? (w - x0) : GRAIN_STRIP;
            u32 n  = sw + 2u;
            signed char *U = g_ring[0];
            signed char *C = g_ring[1];
            signed char *D = g_ring[2];
            fill_noise_row(U, n, seed, x0, 0u);
            fill_noise_row(C, n, seed, x0, 1u);

            const u8 *Yrow = src + x0;
            u8       *Orow = dst + x0;
            for (u32 y = 0u; y < h; y++) {
                fill_noise_row(D, n, seed, x0, y + 2u);

                const u8 *Y = Yrow;
                u8       *O = Orow;
                int sm = (int)U[0] + (int)D[0], mm = (int)C[0];
                int s0 = (int)U[1] + (int)D[1], m0 = (int)C[1];
                u32 i = 0u;
                if (std_kern) {
                    for (; i + 2u <= sw; i += 2u) {
                        int sp0 = (int)U[i + 2u] + (int)D[i + 2u], mp0 = (int)C[i + 2u];
                        int f0  = ((m0 * 8 + mm + mp0 + s0) * 5 + (sm + sp0)) >> 6;
                        int sp1 = (int)U[i + 3u] + (int)D[i + 3u], mp1 = (int)C[i + 3u];
                        int f1  = ((mp0 * 8 + m0 + mp1 + sp0) * 5 + (s0 + sp1)) >> 6;
                        O[i + 0u] = apply_px((int)Y[i + 0u], f0, amp);
                        O[i + 1u] = apply_px((int)Y[i + 1u], f1, amp);
                        sm = sp0; s0 = sp1; mm = mp0; m0 = mp1;
                    }
                    if (i < sw) {
                        int sp = (int)U[i + 2u] + (int)D[i + 2u];
                        int mp = (int)C[i + 2u];
                        int f  = ((m0 * 8 + mm + mp + s0) * 5 + (sm + sp)) >> 6;
                        O[i] = apply_px((int)Y[i], f, amp);
                    }
                } else {
                    for (; i < sw; i++) {
                        int sp = (int)U[i + 2u] + (int)D[i + 2u];
                        int mp = (int)C[i + 2u];
                        int f  = (kc * m0 + ka * (mm + mp + s0) + kd * (sm + sp)) >> 6;
                        O[i] = apply_px((int)Y[i], f, amp);
                        sm = s0; s0 = sp; mm = m0; m0 = mp;
                    }
                }
                Yrow += stride;
                Orow += stride;
                signed char *tmp = U; U = C; C = D; D = tmp;
            }
        }
        return 0;
    }

    /* LARGE (Organic 2x2 silver-halide cluster grain: 3x3 filtered half-grid + fused 2x2 bilinear upsample) */
    for (u32 x0 = 0u; x0 < w; x0 += GRAIN_STRIP) {
        u32 sw = (w - x0 < GRAIN_STRIP) ? (w - x0) : GRAIN_STRIP;
        u32 cw = ((sw + 1u) >> 1) + 1u;   /* +1 right neighbor for horizontal bilinear */
        u32 cn = cw + 2u;                 /* +2 border for 3x3 filter */
        u32 cx0 = x0 >> 1;
        u32 sw_even = sw & ~1u;

        signed char *R0 = g_ring[0];
        signed char *R1 = g_ring[1];
        signed char *R2 = g_ring[2];
        fill_noise_row(R0, cn, seed, cx0, 0u);
        fill_noise_row(R1, cn, seed, cx0, 1u);
        fill_noise_row(R2, cn, seed, cx0, 2u);
        filter_noise_row(g_lrow[0], cw, R0, R1, R2, kc, ka, kd);

        u32 ch = (h + 1u) >> 1;
        const u8 *Y0 = src + x0;
        u8       *O0 = dst + x0;
        for (u32 cy = 0u; cy < ch; cy++) {
            const signed char *F0 = g_lrow[cy & 1u];
            signed char       *F1 = g_lrow[(cy + 1u) & 1u];
            signed char *tmp = R0; R0 = R1; R1 = R2; R2 = tmp;
            fill_noise_row(R2, cn, seed, cx0, cy + 3u);
            filter_noise_row(F1, cw, R0, R1, R2, kc, ka, kd);

            u32 y0 = cy << 1;
            if (y0 + 1u < h) {
                const u8 *Y1 = Y0 + stride;
                u8       *O1 = O0 + stride;
                int f00 = (int)F0[0];
                int f10 = (int)F1[0];
                u32 cx = 0u;
                for (u32 i = 0u; i < sw_even; i += 2u, cx++) {
                    int f01 = (int)F0[cx + 1u];
                    int f11 = (int)F1[cx + 1u];
                    int s0  = f00 + f01;
                    int s1  = f10 + f11;
                    O0[i]      = apply_px((int)Y0[i],      f00,             amp);
                    O0[i + 1u] = apply_px((int)Y0[i + 1u], s0 >> 1,         amp);
                    O1[i]      = apply_px((int)Y1[i],      (f00 + f10) >> 1, amp);
                    O1[i + 1u] = apply_px((int)Y1[i + 1u], (s0 + s1) >> 2,  amp);
                    f00 = f01;
                    f10 = f11;
                }
                if (sw & 1u) {
                    O0[sw_even] = apply_px((int)Y0[sw_even], f00, amp);
                    O1[sw_even] = apply_px((int)Y1[sw_even], (f00 + f10) >> 1, amp);
                }
            } else {
                int f00 = (int)F0[0];
                u32 cx = 0u;
                for (u32 i = 0u; i < sw_even; i += 2u, cx++) {
                    int f01 = (int)F0[cx + 1u];
                    O0[i]      = apply_px((int)Y0[i],      f00,            amp);
                    O0[i + 1u] = apply_px((int)Y0[i + 1u], (f00 + f01) >> 1, amp);
                    f00 = f01;
                }
                if (sw & 1u) {
                    O0[sw_even] = apply_px((int)Y0[sw_even], f00, amp);
                }
            }
            Y0 += stride << 1;
            O0 += stride << 1;
        }
    }
    return 0;
}
