#pragma once
#include "gx9_post.h"

/* Each capture request layout can be presented more than once. Check only
 * unmodified requests and track the two layouts independently. */
typedef struct {
    u32 tick[2];
    u32 recent;
    u32 seen;
    u32 hold;
} capture_guard_t;

static int gx9_capture_busy(capture_guard_t *guard, u32 layout, u32 now, int held)
{
    u32 mask=1u<<layout;
    if (now-guard->recent>1250u) guard->hold=0;
    if ((guard->seen&mask) && now-guard->tick[layout]<800u) guard->hold=1;
    guard->seen|=mask;
    guard->tick[layout]=now;
    guard->recent=now;
    return guard->hold || held;
}

/* ---- P5 Shot-Boundary, Stamp-Ring, Worker-Ownership & Per-Frame Band State ----
 * Shared by both camera firmware (gx9_ldr.c) and ASan host regression (tools/test_p.c).
 * Zero heap, zero FPU, bounded static footprint (<1.2 KiB).
 */
#define GX9_STAMP_RING_N       8u
#define GX9_POST_FRAME_SLOTS   4u
#define GX9_STAMP_TTL_MS       8000u
#define GX9_WORKER_TIMEOUT_MS  4000u

enum {
    GX9_SKIP_NONE        = 0u,
    GX9_SKIP_POST_OFF    = 1u,
    GX9_SKIP_ALT_23C     = 2u,
    GX9_SKIP_OEM_FILTER  = 3u,
    GX9_SKIP_BURST_GUARD = 4u,
    GX9_SKIP_WORKER_BUSY = 5u,
    GX9_SKIP_OUR_RECHECK = 6u,
};

/* P1 fix: count shots within a single continuous full-shutter press rather than using a fixed 220ms
 * timer, so a single shot delayed >=220ms by AF-C/moving-subject tracking + TTL pre-flash + readout
 * is NEVER misclassified as a burst! Only the 2nd+ shot while full shutter stays held triggers burst. */
typedef struct {
    volatile u32 held;
    volatile u32 shots_in_press;
    volatile u32 press_tick;
} gx9_shutter_press_t;

static void gx9_shutter_reset(gx9_shutter_press_t *sp)
{
    if (!sp) return;
    sp->held = 0u;
    sp->shots_in_press = 0u;
    sp->press_tick = 0u;
}

static void gx9_shutter_update(gx9_shutter_press_t *sp, int full_down, u32 now)
{
    if (!sp) return;
    if (full_down) {
        if (!sp->held) {
            sp->held = 1u;
            sp->shots_in_press = 0u;
            sp->press_tick = now;
        }
    } else {
        sp->held = 0u;
        sp->shots_in_press = 0u;
    }
}

static int gx9_shutter_is_burst_hold(const gx9_shutter_press_t *sp, int full_down)
{
    if (!sp || !full_down) return 0;
    return (sp->held && sp->shots_in_press >= 1u) ? 1 : 0;
}

static void gx9_shutter_note_shot(gx9_shutter_press_t *sp, int full_down)
{
    if (!sp) return;
    if (full_down && sp->held) {
        if (sp->shots_in_press < 255u) sp->shots_in_press++;
    }
}

enum {
    GX9_GAL_NONE           = 0u,
    GX9_GAL_SINGLE         = 1u,
    GX9_GAL_PORTRAIT_2B    = 2u,
    GX9_GAL_LANDSCAPE_FULL = 3u,
    GX9_GAL_LANDSCAPE_2B   = 4u,
};

typedef struct {
    u32 req_id;
    u32 tick;
    u8  layout;
    u8  valid;
} gx9_stamp_ent_t;

typedef struct {
    gx9_stamp_ent_t ent[GX9_STAMP_RING_N];
    u32 next_idx;
} gx9_stamp_ring_t;

typedef struct {
    gx9_wm_cfg_t    wm;
    gx9_live_exif_t exif;
    u32             orient;
    u32             grain_level;
    int             grain_ev;
    u32             grain_iso;
    u8              grain_dyn;
    i8              vignette;
    u8              cool_edge;
    u8              hdf_level;
    u8              cnr_level;
    u8              is_thumb;
    u8              post_active;
    u8              pad0;
    u32             seed_base;
    char            film_name[28];
    char            date_str[16];
} gx9_post_snap_t;

typedef struct {
    u32               src_id;
    u32               dst_id;
    u32               w;
    u32               full_h;
    u32               h0;
    u32               h1;
    u32               fmt;
    u32               last_tick;
    u32               seq;
    const u8         *full_y;
    const u8         *full_c;
    u32               full_stride;
    u8                valid;
    u8                committed;
    u8                done;
    u8                total_bands;
    u8                band_mask;     /* bit 0 = Band 0 rendered, bit 1 = Band 1 rendered */
    u8                gallery_mode;  /* GX9_GAL_* */
    u8                hdf_edge_gw;
    u8                pad0;
    u8                hdf_edge[32];
    gx9_gallery_geom_t geom;
    gx9_post_snap_t   snap;
} gx9_post_frame_t;

typedef struct {
    capture_guard_t   guard;
    gx9_stamp_ring_t  stamps;
    gx9_post_frame_t  frames[GX9_POST_FRAME_SLOTS];
    volatile u32      armed;
    volatile u32      worker_active;
    volatile u32      worker_skipped;
    volatile u32      worker_tick;
    volatile u32      disarm_pending;
    volatile u32      last_skip_reason;
    u32               shot_seq;
} gx9_post_mgr_t;

static void gx9_post_copy_bytes(void *dst, const void *src, u32 n)
{
    u8 *d = (u8 *)dst;
    const u8 *s = (const u8 *)src;
    for (u32 i = 0u; i < n; i++) d[i] = s[i];
}

static void gx9_post_copy_str(char *dst, const char *src, u32 max_len)
{
    if (!dst || max_len == 0u) return;
    u32 i = 0u;
    if (src) {
        while (i + 1u < max_len && src[i]) {
            dst[i] = src[i];
            i++;
        }
    }
    dst[i] = '\0';
}

static void gx9_post_mgr_reset(gx9_post_mgr_t *m)
{
    if (!m) return;
    u8 *p = (u8 *)m;
    for (u32 i = 0u; i < (u32)sizeof(*m); i++) p[i] = 0u;
}

static inline int gx9_tick_expired(u32 now, u32 ref_tick, u32 ttl_ms)
{
    u32 age = now - ref_tick;
    return (age >= ttl_ms && age < 0x80000000u) ? 1 : 0;
}

static int gx9_stamp_lookup(const gx9_stamp_ring_t *r, u32 req_id, u32 now)
{
    if (!r || req_id == 0u) return 0;
    for (u32 i = 0u; i < GX9_STAMP_RING_N; i++) {
        if (r->ent[i].valid && r->ent[i].req_id == req_id &&
            !gx9_tick_expired(now, r->ent[i].tick, GX9_STAMP_TTL_MS)) {
            return 1;
        }
    }
    return 0;
}

static int gx9_stamp_has_active(const gx9_stamp_ring_t *r, u32 now)
{
    if (!r) return 0;
    for (u32 i = 0u; i < GX9_STAMP_RING_N; i++) {
        if (r->ent[i].valid && (now - r->ent[i].tick) < GX9_WORKER_TIMEOUT_MS) return 1;
    }
    return 0;
}

static void gx9_stamp_record(gx9_stamp_ring_t *r, u32 req_id, u32 layout, u32 now)
{
    if (!r || req_id == 0u) return;
    for (u32 i = 0u; i < GX9_STAMP_RING_N; i++) {
        if (r->ent[i].valid && r->ent[i].req_id == req_id) {
            r->ent[i].tick = now;
            r->ent[i].layout = (u8)layout;
            return;
        }
    }
    u32 idx = r->next_idx % GX9_STAMP_RING_N;
    r->next_idx++;
    r->ent[idx].req_id = req_id;
    r->ent[idx].tick   = now;
    r->ent[idx].layout = (u8)layout;
    r->ent[idx].valid  = 1u;
}

/* Returns 1 if any tracked frame slot is still incomplete and within timeout;
 * auto-retires stale/cancelled frames past GX9_WORKER_TIMEOUT_MS. */
static int gx9_post_mgr_has_inflight_frame(gx9_post_mgr_t *m, u32 now, u32 *latest_tick_out)
{
    if (!m) return 0;
    int inflight = 0;
    u32 best_age = 0xffffffffu;
    u32 best_tick = 0u;
    for (u32 i = 0u; i < GX9_POST_FRAME_SLOTS; i++) {
        gx9_post_frame_t *s = &m->frames[i];
        if (s->valid && !s->done) {
            if (!gx9_tick_expired(now, s->last_tick, GX9_WORKER_TIMEOUT_MS)) {
                u32 age = now - s->last_tick;
                if (age >= 0x80000000u) age = 0u;
                inflight = 1;
                if (age < best_age) {
                    best_age = age;
                    best_tick = s->last_tick;
                }
            } else {
                s->done = 1u;
            }
        }
    }
    if (latest_tick_out && inflight) *latest_tick_out = best_tick;
    return inflight;
}

static int gx9_post_mgr_worker_busy(gx9_post_mgr_t *m, u32 now)
{
    if (!m) return 0;
    u32 inflight_tick = now;
    if (gx9_post_mgr_has_inflight_frame(m, now, &inflight_tick)) {
        return 1;
    }
    if (m->worker_active || m->worker_skipped) {
        if (!gx9_tick_expired(now, m->worker_tick, GX9_WORKER_TIMEOUT_MS)) return 1;
        /* Auto-recover cleanly if OEM worker cancelled/aborted without calling Band 1 */
        m->worker_active  = 0u;
        m->worker_skipped = 0u;
        if (m->disarm_pending) {
            m->armed = 0u;
            m->disarm_pending = 0u;
        }
    }
    return 0;
}

/* Safe disarm helper: NEVER clears armed while a worker that already skipped blur or any
 * incomplete multi-band frame is in-flight; clears immediately when idle so the next OEM
 * filter job recovers cleanly. */
static void gx9_post_mgr_request_disarm(gx9_post_mgr_t *m, u32 now)
{
    if (!m) return;
    if (gx9_post_mgr_worker_busy(m, now)) {
        m->disarm_pending = 1u;
    } else {
        m->armed = 0u;
        m->disarm_pending = 0u;
    }
}

/* Request-hook decision (called from gx9_grain_on_req / gx9_grain_on_req_158).
 * Returns 1 if caller should stamp req (kind=2, flag=1, var=0); 0 otherwise. */
static int gx9_post_mgr_on_req(gx9_post_mgr_t *m, u32 req_id, u32 cur_kind, u32 alt_val,
                               u32 layout, u32 now, int post_active, int held_burst)
{
    if (!m) return 0;
    if (req_id == 0u || !post_active) {
        m->last_skip_reason = GX9_SKIP_POST_OFF;
        gx9_post_mgr_request_disarm(m, now);
        return 0;
    }
    if (alt_val != 0u) {
        /* Digital zoom / alt path active: do not stamp, but never disarm an in-flight worker! */
        m->last_skip_reason = GX9_SKIP_ALT_23C;
        gx9_post_mgr_request_disarm(m, now);
        return 0;
    }
    if (cur_kind != 0u) {
        if (cur_kind == 2u && gx9_stamp_lookup(&m->stamps, req_id, now)) {
            m->armed = 1u;
            m->disarm_pending = 0u;
            m->last_skip_reason = GX9_SKIP_OUR_RECHECK;
            return 0; /* Already stamped by us (e.g. CHK1 review after CHK0 full-res) */
        }
        /* Genuine OEM creative filter: defer disarm if our own worker is still mid-flight */
        m->last_skip_reason = GX9_SKIP_OEM_FILTER;
        gx9_post_mgr_request_disarm(m, now);
        return 0;
    }
    int busy = gx9_post_mgr_worker_busy(m, now);
    if (gx9_capture_busy(&m->guard, layout, now, held_burst || busy)) {
        /* Fast repeat / burst / worker busy: leave OEM req untouched (fast-path JPEG + 3D LUT),
         * and preserve armed state for any earlier in-flight stamped job. */
        m->last_skip_reason = busy ? GX9_SKIP_WORKER_BUSY : GX9_SKIP_BURST_GUARD;
        return 0;
    }
    gx9_stamp_record(&m->stamps, req_id, layout, now);
    m->armed = 1u;
    m->disarm_pending = 0u;
    m->last_skip_reason = GX9_SKIP_NONE;
    return 1;
}

/* Blur-skip decision (called at 0x0403b696 / b7b2 / b852 / b9d4 inside worker 0x0403b572).
 * Once any blur pass is skipped for the current worker invocation, sticky worker_skipped=1
 * guarantees gx9_grain_blend_hook will NEVER fall back to fw_blend_fn with uninitialized bufD! */
static u32 gx9_post_mgr_can_skip(gx9_post_mgr_t *m, u32 now, int post_active)
{
    if (!m) return 0u;
    (void)gx9_post_mgr_worker_busy(m, now);
    if (m->worker_skipped) {
        m->worker_tick = now;
        return 1u;
    }
    if (m->armed && post_active) {
        m->worker_active  = 1u;
        m->worker_skipped = 1u;
        m->worker_tick    = now;
        return 1u;
    }
    return 0u;
}

/* Blend-hook entry decision: auto-expires timed-out abandoned frames/workers first, then
 * guarantees takeover whenever blur was skipped (or armed & active). */
static int gx9_post_mgr_should_handle(gx9_post_mgr_t *m, u32 now, int post_now)
{
    if (!m) return 0;
    (void)gx9_post_mgr_worker_busy(m, now);
    if (m->worker_skipped) return 1;
    return (m->armed && post_now) ? 1 : 0;
}

/* Exact verified firmware 0x0403b572 stack layout validator:
 *   rq   = sp + 0x2e8
 *   full = sp + 0x1ac = rq - 79  (NEVER matches full+7 = rq - 72!)
 *   band_h[0..1]   = sp + 0x340 = rq[22..23]
 *   band_off[0..1] = sp + 0x348 = rq[24..25]
 *   stepB_dst_y    = sp + 0x04c = rq[-167] (== full[12] + band_off[r4])
 * Requires BOTH src (f[1]==w, f[2]==full_h) AND dst (f[8]==w, f[9]==full_h) to match! */
static const u32 *gx9_find_full_req_safe(const u32 *rq, u32 w, u32 h, u32 raw_src_stride,
                                         u32 raw_dst_stride, int *exact_stack_out)
{
    if (exact_stack_out) *exact_stack_out = 0;
    if (!rq || w == 0u || h == 0u) return (const u32 *)0;
    const u32 *f = rq - 79;
    if (f[0] == rq[0] && f[1] == w && f[8] == w &&
        f[2] == f[9] && f[2] >= h && f[2] <= 5000u &&
        f[3] == raw_src_stride && f[10] == raw_dst_stride &&
        f[14] <= 1u &&
        (f[2] * 4u >= w * 2u) && (f[2] * 2u <= w * 3u)) {
        if (exact_stack_out &&
            rq[22] + rq[23] == f[2] &&
            rq[24] == 0u &&
            rq[25] == rq[22] * f[3]) {
            *exact_stack_out = 1;
        }
        return f;
    }
    return (const u32 *)0;
}

/* Determine band_idx (0 or 1), cur_y, and acquire/init the keyed frame slot.
 * If forced_cur_y >= 0, uses that explicit row offset (for deterministic host/unit testing). */
static gx9_post_frame_t *gx9_post_mgr_acquire(gx9_post_mgr_t *m,
                                              u32 src_id, u32 dst_id,
                                              u32 fmt, u32 w, u32 h, u32 full_h,
                                              u32 h0, u32 h1, int hint_band,
                                              u32 now,
                                              const gx9_post_snap_t *cur_snap,
                                              u32 *cur_y_out, u32 *band_idx_out,
                                              int *is_new_frame_out)
{
    u32 total_bands = (h >= full_h) ? 1u : 2u;
    if (total_bands == 1u) { h0 = full_h; h1 = 0u; }
    else if (h0 == 0u || h0 + h1 != full_h) {
        h1 = (full_h >> 1) & ~1u;
        h0 = full_h - h1;
    }

    /* Find existing slot with exact frame identity (src_id, dst_id, w, full_h, fmt) */
    gx9_post_frame_t *slot = (gx9_post_frame_t *)0;
    for (u32 i = 0u; i < GX9_POST_FRAME_SLOTS; i++) {
        gx9_post_frame_t *s = &m->frames[i];
        if (s->valid && s->src_id == src_id && s->dst_id == dst_id &&
            s->w == w && s->full_h == full_h && s->fmt == fmt) {
            slot = s;
            break;
        }
    }

    /* Determine band index (0 or 1) */
    u32 band_idx = 0u;
    if (total_bands == 1u) {
        band_idx = 0u;
    } else if (hint_band == 0 || hint_band == 1) {
        band_idx = (u32)hint_band;
    } else if (slot && !slot->done && !gx9_tick_expired(now, slot->last_tick, GX9_STAMP_TTL_MS)) {
        if ((slot->band_mask & 1u) && !(slot->band_mask & 2u) && h == slot->h1) band_idx = 1u;
        else if (!(slot->band_mask & 1u) && (slot->band_mask & 2u) && h == slot->h0) band_idx = 0u;
        else band_idx = 0u;
    } else {
        band_idx = 0u;
    }

    /* Detect new shot reusing same DRAM address, or stale/completed slot */
    int need_init = 0;
    if (!slot) {
        /* Pick free, done, or oldest slot */
        gx9_post_frame_t *best = &m->frames[0];
        for (u32 i = 0u; i < GX9_POST_FRAME_SLOTS; i++) {
            if (!m->frames[i].valid) { best = &m->frames[i]; break; }
            if (m->frames[i].done && !best->done) { best = &m->frames[i]; continue; }
            if (m->frames[i].done == best->done && m->frames[i].seq < best->seq) best = &m->frames[i];
        }
        slot = best;
        need_init = 1;
    } else if (slot->done || gx9_tick_expired(now, slot->last_tick, GX9_STAMP_TTL_MS)) {
        need_init = 1;
    } else if (total_bands == 1u) {
        need_init = 1;
    } else if (band_idx == 0u && (slot->band_mask & 1u)) {
        /* Band 0 arrived again on same buffer: either previous shot was cancelled after Band 0
         * and a new shot reused the buffer, or Band 0 is being restarted fresh. Re-init cleanly! */
        need_init = 1;
    }

    if (need_init) {
        u8 *p = (u8 *)slot;
        for (u32 i = 0u; i < (u32)sizeof(*slot); i++) p[i] = 0u;
        slot->src_id      = src_id;
        slot->dst_id      = dst_id;
        slot->w           = w;
        slot->full_h      = full_h;
        slot->h0          = h0;
        slot->h1          = h1;
        slot->fmt         = fmt;
        slot->total_bands = (u8)total_bands;
        slot->valid       = 1u;
        slot->committed   = 1u;
        slot->last_tick   = now;
        slot->seq         = ++m->shot_seq;
        if (cur_snap) gx9_post_copy_bytes(&slot->snap, cur_snap, (u32)sizeof(slot->snap));
    }

    u32 cur_y = (band_idx == 0u) ? 0u : slot->h0;
    if (cur_y_out) *cur_y_out = cur_y;
    if (band_idx_out) *band_idx_out = band_idx;
    if (is_new_frame_out) *is_new_frame_out = need_init;
    m->worker_active = 1u;
    m->worker_tick   = now;
    return slot;
}

static void gx9_post_mgr_finish_band(gx9_post_mgr_t *m, gx9_post_frame_t *slot,
                                     u32 band_idx, u32 cur_y, u32 h, u32 now)
{
    if (!m || !slot) return;
    slot->band_mask |= (u8)(1u << (band_idx & 1u));
    slot->last_tick  = now;
    m->worker_tick   = now;

    int finished = 0;
    if (slot->total_bands <= 1u) {
        finished = 1;
    } else if (slot->band_mask == 3u) {
        finished = 1;
    } else if (band_idx == 1u && cur_y + h >= slot->full_h) {
        /* Band 1 reached bottom of image (even if Band 0 was missing/dropped): worker call is done */
        finished = 1;
    }
    if (finished) {
        slot->done = 1u;
        u32 inflight_tick = now;
        if (gx9_post_mgr_has_inflight_frame(m, now, &inflight_tick)) {
            /* Another frame (e.g. 2-band main photo while a 1-band thumbnail finished) is
             * still mid-flight: preserve worker_skipped / armed / disarm_pending until it ends! */
            m->worker_tick = inflight_tick;
        } else {
            m->worker_active  = 0u;
            m->worker_skipped = 0u;
            if (m->disarm_pending) {
                m->armed = 0u;
                m->disarm_pending = 0u;
            }
        }
    }
}
