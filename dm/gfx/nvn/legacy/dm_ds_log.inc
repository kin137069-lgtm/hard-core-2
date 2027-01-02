// dm_ds_log.inc — hard core 2 advanced logs. Included by the
// classic-engine overlay in nvn_mtl_legacy.inc just before mtl_set_frame
// (bp_now / g_dev / MLOG are already declared there). Cheap aggregates
// only: one timestamp + ring store per frame, one summary line per 300
// frames from mtl_mem_stat, spike lines capped at 1/s, input edges are
// logged by DmGamepad ([ds-input], capped 300). DM_DS_LOG=0 turns all
// of it off (one cached getenv check per frame).
//
// [ds] frame= fps= ft_ms p50/p95/max spikes>50ms footprint/avail/gpu MB
//      thermal bc_tex_mb archive hit/miss/added deltas input
//      samples/presses/camera_drags deltas draws delta
//      cond_skip/cond_draw (conditional-render blocks) prim_fail
// [ds-spike] frame= ft_ms= + per-frame-interval attribution deltas
//      (archive miss/added, pipeline compile n/ms, shader lib n/ms,
//      upload MB/ms, draws) and a labelled cause guess (max 1/s).
//      Proven need (2026-12-27 cambao log): spikes50=79 and heavy-area
//      p95=45ms with dmiss=0 in some windows, so compile alone does not
//      explain the lag; draws/frame and uploads must be separated.
// [ds-verify] per 300 frames: runtime pipelines added/missed SINCE the
//      gate baseline (first stat). On a second launch with recorded
//      exact rows baked in the gate these must trend to 0; a rising
//      runtime_new_added is the proof the gate/archive did not hold.
// [ds-black] first pipeline failure vs first gameplay frame timestamps,
//      conditional-render summary. No brightness/gamma faking anywhere.

static uint64_t g_stat_draw, g_stat_pass;   // tentative; defined below

__attribute__((weak)) extern volatile uint64_t dm_ds_input_samples;
__attribute__((weak)) extern volatile uint64_t dm_ds_input_presses;
__attribute__((weak)) extern volatile uint64_t dm_ds_cam_drags;
__attribute__((weak)) extern volatile uint64_t dm_ds_cam_moves, dm_ds_cam_lat_us_total, dm_ds_cam_lat_us_max;
__attribute__((weak)) extern volatile int32_t dm_ds_cam_rx_now, dm_ds_cam_ry_now;
__attribute__((weak)) extern volatile int64_t dm_ds_cam_drain_dx_milli, dm_ds_cam_drain_dy_milli;
__attribute__((weak)) extern volatile int32_t dm_ds_cam_rem_x_milli, dm_ds_cam_rem_y_milli;
// Primitive-id emulation (overlay v13): DM_DS_PRIM=1 default; 0 =
// v12 exactly (pipeline rejected on A13, AO pass missing).
static uint64_t dm_prim_subdraws, dm_prim_gate_rejects;
static int dm_ds_prim_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_DS_PRIM"); on = !(e && !strcmp(e, "0"));
        MLOG("[ds-black] prim_emu %s (DM_DS_PRIM=%s; main0_q buffer28 layer=primitive_id split 4x3)",
             on ? "on" : "OFF v12-missing-pass", e ?: "1-default"); }
    return on;
}
// v29 watcher only (preload+alpha undone exactly): cheap counters +
// capped samples, no behaviour. Pass signatures, sync-vs-predictive
// compile misses, delivered alpha state (never applied), AO store.
static uint64_t ds_w_pass_n, ds_w_pass_bytes, ds_w_pso_sync, ds_w_pso_taken,
    ds_w_pso_lmap, ds_w_pso_variant, ds_w_pso_fail, ds_w_pso_kicked;
static uint64_t ds_w_pso_sync_ns, ds_w_pso_taken_ns;
static uint64_t ds_w_alpha_ref_ops, ds_w_alpha_miss_hist[9];
static float ds_w_alpha_ref_last, ds_w_alpha_ref_min, ds_w_alpha_ref_max;
static uint64_t ds_w_ao_n, ds_w_ao_imgw, ds_w_ao_wrote, ds_w_ao_dc, ds_w_ao_store;
// v32 compact archive-bypass counters only (no samples, appended to the
// existing 300-frame ds-watch2 line; texture class still unproven, no
// texture behaviour change): 0 fn_u 1 dual 2 fn_p 3 nonpoint
// 4 fsfn/merged 5 stageless 6 quarantined 7 runtime variant 8 archive-dead.
static _Atomic uint64_t ds_bypass_cls[9];
static void dm_ds_bypass_note(int cls) {
    if (cls >= 0 && cls < 9) atomic_fetch_add(&ds_bypass_cls[cls], 1);
}
extern _Atomic uint64_t g_ds_fill_kicked, g_ds_fill_skipped, g_ds_fill_done;
extern _Atomic uint32_t g_ds_fill_resident;
typedef struct { uint64_t sig, n, bytes; uint32_t tw, th, c0, df, sf, samples; int mode, natt, nload; } ds_w_pass_ent;
static ds_w_pass_ent ds_w_pass_tab[32];
static void dm_ds_watch_pass(unsigned tw, unsigned th, const uint32_t cfmt[8],
                             uint32_t df, uint32_t sf, uint32_t samples,
                             int mode, int natt, int nload, uint64_t bytes) {
    uint64_t sig = 1469598103934665603ull;
    uint32_t v[13] = {tw, th, cfmt[0], cfmt[1], cfmt[2], cfmt[3], cfmt[4], cfmt[5], cfmt[6], cfmt[7], df, sf, samples};
    for (int i = 0; i < 13; i++) { sig ^= v[i] + (uint64_t)mode * 131 + (uint64_t)natt * 17 + (uint64_t)nload; sig *= 1099511628211ull; }
    ds_w_pass_n++; ds_w_pass_bytes += bytes;
    ds_w_pass_ent *e = &ds_w_pass_tab[sig & 31];
    if (e->sig != sig) {
        static int samples_logged;
        *e = (ds_w_pass_ent){sig, 0, 0, tw, th, cfmt[0], df, sf, samples, mode, natt, nload};
        if (samples_logged++ < 24)
            MLOG("[ds-watch2] pass sig=%016llx dims=%ux%u cfmt=%u/%u/%u/%u dfmt=%u sfmt=%u samples=%u mode=%d natt=%d nload=%d bytes=%llu",
                 (unsigned long long)sig, tw, th, cfmt[0], cfmt[1], cfmt[2], cfmt[3], df, sf, samples, mode, natt, nload,
                 (unsigned long long)bytes);
    }
    e->n++; e->bytes += bytes;
}
static void dm_ds_watch_pso(int taken, int lmap, int variant, int ok,
                            uint64_t kicked_delta, uint64_t ns,
                            const char *vs, const char *fs, unsigned tw, unsigned th, unsigned alpha_func) {
    ds_w_pso_kicked += kicked_delta;
    if (taken) { ds_w_pso_taken++; ds_w_pso_taken_ns += ns; }
    else { ds_w_pso_sync++; ds_w_pso_sync_ns += ns; }
    if (lmap) ds_w_pso_lmap++;
    if (variant) ds_w_pso_variant++;
    if (!ok) ds_w_pso_fail++;
    static int samples_logged;
    if (!taken && samples_logged++ < 24)
        MLOG("[ds-watch2] pso sync-miss vs=%s fs=%s dims=%ux%u lmap=%d variant=%d ok=%d kicked_delta=%llu ms=%.1f alpha_func=%u alpha_ref=%.4f",
             vs ?: "-", fs ?: "-", tw, th, lmap, variant, ok,
             (unsigned long long)kicked_delta, ns / 1e6,
             alpha_func, ds_w_alpha_ref_last);
}
static void dm_ds_watch_alpha_ref(float ref) {
    if (!ds_w_alpha_ref_ops || ref < ds_w_alpha_ref_min) ds_w_alpha_ref_min = ref;
    if (!ds_w_alpha_ref_ops || ref > ds_w_alpha_ref_max) ds_w_alpha_ref_max = ref;
    ds_w_alpha_ref_last = ref; ds_w_alpha_ref_ops++;
}
static void dm_ds_watch_alpha_miss(unsigned func, const char *fs) {
    if (func < 9) ds_w_alpha_miss_hist[func]++;
    static int samples_logged;
    if (func && func != 8 && samples_logged++ < 16)
        MLOG("[ds-watch2] alpha delivered fs=%s func=%u ref=%.4f ref_ops=%llu applied=0 (v28 alpha undone)",
             fs ?: "-", func, ds_w_alpha_ref_last, (unsigned long long)ds_w_alpha_ref_ops);
}
static void dm_ds_store_note(int idx, int depth, int imgw, int wrote, int dontcare) {
    ds_w_ao_n++; ds_w_ao_imgw += !!imgw; ds_w_ao_wrote += !!wrote;
    if (dontcare) ds_w_ao_dc++; else ds_w_ao_store++;
    static int n;
    if (n++ < 8) MLOG("[ds-black] store decision idx=%d depth=%d prim_emu=1 imgw=%d raster_wrote=%d store=%s",
                      idx, depth, imgw, wrote, dontcare ? "DontCare" : "Store");
}

static int dm_ds_log_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_DS_LOG"); on = !(e && !strcmp(e, "0")); }
    return on;
}
#define DS_FT_RING 300
static uint32_t ds_ft_us[DS_FT_RING];
static uint64_t ds_last_frame_ns, ds_frame_seen;
static uint64_t ds_spikes, ds_last_spike_log_ns;
static uint64_t ds_prev_draw, ds_prev_hit, ds_prev_miss, ds_prev_added;
static uint64_t ds_prev_samples, ds_prev_presses, ds_prev_drags, ds_prev_cam_moves, ds_prev_cam_lat;
static int64_t ds_prev_drain_dx, ds_prev_drain_dy;
static uint64_t ds_prev_prim_sub, ds_prev_prim_rej;
static uint64_t ds_first_fail_ns, ds_first_gameplay_ns, ds_prim_fails;
static uint64_t ds_cond_unknown;   // ds_cond_skip/draw declared at the mtl_set_frame hook
static uint64_t ds_prev_cond_skip, ds_prev_cond_draw;
// Spike attribution + second-launch verification counters. g_bp_* are
// declared before this include in the classic renderer; dm_bake_ram_log
// is declared by the overlay prologue (it also drives exact-pipeline
// recording, throttled inside dm_bake.inc).
typedef struct { uint64_t hit, miss, added, pso_n, pso_ns, lib_n, lib_ns, up_bytes, up_ns, draws; } ds_counters;
static ds_counters ds_prev_frame_c, ds_base_c;
static int ds_have_prev_frame, ds_have_base;
static uint64_t ds_prev_bc, ds_prev_pso_n, ds_prev_pso_ns;
static uint64_t ds_spike_compile, ds_spike_upload, ds_spike_draws, ds_spike_other;
static ds_counters ds_snapshot(void) {
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    return (ds_counters){cs.hits, cs.misses, cs.added, g_bp_pso_n, g_bp_pso_ns,
                         g_bp_lib_n, g_bp_lib_ns, g_bp_up_bytes, g_up_total_ns, g_stat_draw};
}

static void dm_ds_black_note(const char *what, const char *detail) {
    if (!dm_ds_log_on()) return;
    uint64_t now = bp_now();
    if (!ds_first_fail_ns) {
        ds_first_fail_ns = now;
        MLOG("[ds-black] first failure t=%.3fs %s %s first_gameplay=%s",
             (now - g_bp_t0) / 1e9, what, detail ?: "-",
             ds_first_gameplay_ns ? "already seen" : "not yet");
    }
    ds_prim_fails++;
}
// Called from OP_RENDER_COND replay (overlay hook), i.e. on the submit
// thread: also the safe thread to poll g_pso for exact-pipeline
// recording (dm_bake.inc refuses to iterate it off the submit thread).
static void dm_ds_cond_note(int would_skip, int known) {
    if (!known) ds_cond_unknown++;
    else if (would_skip) ds_cond_skip++;
    else ds_cond_draw++;
    static uint64_t notes;
    if ((++notes & 511) == 0) dm_bake_ram_log(atomic_load(&g_cur_frame));
}
static int ds_cmp_u32(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return x < y ? -1 : x > y;
}
static uint64_t ds_footprint_mb(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS)
        return 0;
    return info.phys_footprint >> 20;
}
// BC/ASTC resident texture MB from the residency set (root textures
// only, views canonicalised). Runs once per 300 frames.
static uint64_t ds_bc_tex_mb(void) {
    uint64_t bytes = 0;
    @autoreleasepool {
        pthread_mutex_lock(&g_res_mu);
        NSArray *roots = g_res_objects ? g_res_objects.allObjects : @[];
        pthread_mutex_unlock(&g_res_mu);
        CFMutableSetRef seen = CFSetCreateMutable(NULL, 0, NULL);
        for (id<MTLResource> r in roots) {
            if (![r conformsToProtocol:@protocol(MTLTexture)]) continue;
            id<MTLTexture> mt = (id<MTLTexture>)r;
            while (mt.parentTexture) mt = mt.parentTexture;
            if (mt.buffer) continue;
            const void *key = (__bridge const void *)mt;
            if (CFSetContainsValue(seen, key)) continue;
            CFSetAddValue(seen, key);
            MTLPixelFormat f = mt.pixelFormat;
            int bc = f >= (MTLPixelFormat)DM_MTL_BC1 && f <= (MTLPixelFormat)DM_MTL_BC7_SRGB;
            int astc = f == (MTLPixelFormat)DM_MTL_ASTC4 || f == (MTLPixelFormat)DM_MTL_ASTC4_SRGB;
            if (bc || astc) bytes += mt.allocatedSize;
        }
        CFRelease(seen);
    }
    return bytes >> 20;
}
// Per-frame hook (mtl_set_frame overlay): frame time + spike + the
// first-gameplay-frame mark (first frame with a real draw count).
static void dm_ds_log_frame(uint64_t frame) {
    // Exact-pipeline recording cadence (throttled + thread-checked in
    // dm_bake.inc); runs even with DM_DS_LOG=0.
    if (frame && frame % 60 == 0) dm_bake_ram_log(frame);
    if (!ds_have_base && frame) {
        // Gate baseline at the first presented frame: everything the
        // bake/warm added before gameplay is not a runtime miss, and
        // pipelines created in frames 1..300 still count as runtime.
        nvn_cache_status cs; nvn_cache_snapshot(&cs);
        ds_have_base = 1;
        ds_base_c = (ds_counters){cs.hits, cs.misses, cs.added, g_bp_pso_n, g_bp_pso_ns,
                                  g_bp_lib_n, g_bp_lib_ns, g_bp_up_bytes, g_up_total_ns, g_stat_draw};
        ds_prev_hit = cs.hits; ds_prev_miss = cs.misses; ds_prev_added = cs.added;
        ds_prev_draw = g_stat_draw; ds_prev_bc = ds_bc_tex_mb();
        ds_prev_pso_n = g_bp_pso_n; ds_prev_pso_ns = g_bp_pso_ns;
        if (dm_ds_log_on())
            MLOG("[ds-verify] baseline frame=%llu archive loaded=%d hits=%llu misses=%llu added=%llu "
                 "saved=%llu write_failed=%d disabled=%d (runtime_new must trend to 0 on later launches)",
                 (unsigned long long)frame, cs.loaded, (unsigned long long)cs.hits,
                 (unsigned long long)cs.misses, (unsigned long long)cs.added,
                 (unsigned long long)cs.saved, cs.write_failed, cs.disabled);
    }
    if (!dm_ds_log_on()) return;
    uint64_t now = bp_now();
    ds_counters cur = ds_snapshot();
    if (ds_last_frame_ns && frame > ds_frame_seen) {
        uint64_t dt = now - ds_last_frame_ns;
        if (dt < 2000000000ull) {   // ignore background gaps
            ds_ft_us[frame % DS_FT_RING] = (uint32_t)(dt / 1000);
            if (dt > 50000000ull) {
                ds_spikes++;
                // Attribution for THIS frame interval: what the submit
                // path actually did while the frame was late.
                uint64_t dmiss = ds_have_prev_frame ? cur.miss - ds_prev_frame_c.miss : 0;
                uint64_t dadded = ds_have_prev_frame ? cur.added - ds_prev_frame_c.added : 0;
                uint64_t dpso = ds_have_prev_frame ? cur.pso_n - ds_prev_frame_c.pso_n : 0;
                double pso_ms = ds_have_prev_frame ? (cur.pso_ns - ds_prev_frame_c.pso_ns) / 1e6 : 0;
                uint64_t dlib = ds_have_prev_frame ? cur.lib_n - ds_prev_frame_c.lib_n : 0;
                double lib_ms = ds_have_prev_frame ? (cur.lib_ns - ds_prev_frame_c.lib_ns) / 1e6 : 0;
                double up_mb = ds_have_prev_frame ? (cur.up_bytes - ds_prev_frame_c.up_bytes) / 1048576.0 : 0;
                double up_ms = ds_have_prev_frame ? (cur.up_ns - ds_prev_frame_c.up_ns) / 1e6 : 0;
                uint64_t ddraws = ds_have_prev_frame ? cur.draws - ds_prev_frame_c.draws : 0;
                const char *cause = "gpu-or-game";
                if (pso_ms >= 10.0 || lib_ms >= 10.0 || dmiss >= 3) { cause = "compile"; ds_spike_compile++; }
                else if (up_ms >= 10.0 || up_mb >= 4.0) { cause = "upload"; ds_spike_upload++; }
                else if (ddraws >= 1200) { cause = "draws"; ds_spike_draws++; }
                else ds_spike_other++;
                if (now - ds_last_spike_log_ns >= 1000000000ull) {
                    ds_last_spike_log_ns = now;
                    MLOG("[ds-spike] frame=%llu ft=%.1fms draws=%llu ddraws=%llu footprint=%lluMB "
                         "bc_tex=%lluMB thermal=%ld archive dmiss=%llu dadded=%llu "
                         "pso_compile n=%llu ms=%.1f lib n=%llu ms=%.1f upload mb=%.2f ms=%.1f cause_guess=%s",
                         (unsigned long long)frame, dt / 1e6,
                         (unsigned long long)g_stat_draw, (unsigned long long)ddraws,
                         (unsigned long long)ds_footprint_mb(),
                         (unsigned long long)ds_bc_tex_mb(),
                         (long)NSProcessInfo.processInfo.thermalState,
                         (unsigned long long)dmiss, (unsigned long long)dadded,
                         (unsigned long long)dpso, pso_ms,
                         (unsigned long long)dlib, lib_ms, up_mb, up_ms, cause);
                }
            }
        }
    }
    ds_prev_frame_c = cur; ds_have_prev_frame = 1;
    ds_last_frame_ns = now; ds_frame_seen = frame;
    if (!ds_first_gameplay_ns && g_stat_draw > 200) {
        ds_first_gameplay_ns = now;
        MLOG("[ds-black] first gameplay frame=%llu t=%.3fs draws=%llu first_failure=%s",
             (unsigned long long)frame, (now - g_bp_t0) / 1e9,
             (unsigned long long)g_stat_draw,
             ds_first_fail_ns ? "before gameplay" : "none yet");
    }
}
// Per-300-frames summary (mtl_mem_stat overlay hook, before its own
// low-frequency early return).
static void dm_ds_log_stat(unsigned long long frame, unsigned long long rss_mb) {
    dm_ds_prim_on();   // log toggle once early
    if (!dm_ds_log_on()) return;
    uint32_t sorted[DS_FT_RING]; int n = 0;
    for (int i = 0; i < DS_FT_RING; i++) if (ds_ft_us[i]) sorted[n++] = ds_ft_us[i];
    qsort(sorted, n, sizeof *sorted, ds_cmp_u32);
    double p50 = n ? sorted[n / 2] / 1000.0 : 0;
    double p95 = n ? sorted[(n * 95) / 100] / 1000.0 : 0;
    double mx = n ? sorted[n - 1] / 1000.0 : 0;
    double fps = p50 > 0 ? 1000.0 / p50 : 0;
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    uint64_t bc_mb = ds_bc_tex_mb();
    if (!ds_have_base) {
        // Fallback baseline if the frame hook never ran. Without a
        // baseline the first [ds] line reported the whole bake as
        // dmiss/dadded (2026-12-27 log: dmiss=1723 at frame 300).
        ds_have_base = 1;
        ds_base_c = (ds_counters){cs.hits, cs.misses, cs.added, g_bp_pso_n, g_bp_pso_ns,
                                  g_bp_lib_n, g_bp_lib_ns, g_bp_up_bytes, g_up_total_ns, g_stat_draw};
        ds_prev_hit = cs.hits; ds_prev_miss = cs.misses; ds_prev_added = cs.added;
        ds_prev_draw = g_stat_draw; ds_prev_bc = bc_mb;
        ds_prev_pso_n = g_bp_pso_n; ds_prev_pso_ns = g_bp_pso_ns;
        MLOG("[ds-verify] baseline frame=%llu archive loaded=%d hits=%llu misses=%llu added=%llu "
             "saved=%llu write_failed=%d disabled=%d (runtime_new must trend to 0 on later launches)",
             frame, cs.loaded, (unsigned long long)cs.hits, (unsigned long long)cs.misses,
             (unsigned long long)cs.added, (unsigned long long)cs.saved,
             cs.write_failed, cs.disabled);
    }
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    uint64_t samples = &dm_ds_input_samples ? dm_ds_input_samples : 0;
    uint64_t presses = &dm_ds_input_presses ? dm_ds_input_presses : 0;
    uint64_t drags = &dm_ds_cam_drags ? dm_ds_cam_drags : 0;
    uint64_t cam_moves = &dm_ds_cam_moves ? dm_ds_cam_moves : 0;
    uint64_t cam_lat = &dm_ds_cam_lat_us_total ? dm_ds_cam_lat_us_total : 0;
    uint64_t dcam_moves = cam_moves - ds_prev_cam_moves;
    int64_t drain_dx = &dm_ds_cam_drain_dx_milli ? dm_ds_cam_drain_dx_milli : 0;
    int64_t drain_dy = &dm_ds_cam_drain_dy_milli ? dm_ds_cam_drain_dy_milli : 0;
    double cam_lat_avg_ms = dcam_moves ? (cam_lat - ds_prev_cam_lat) / 1000.0 / dcam_moves : 0;
    MLOG("[ds] frame=%llu fps=%.1f ft_ms p50=%.2f p95=%.2f max=%.2f spikes50=%llu "
         "footprint=%lluMB rss=%lluMB avail=%lluMB gpu=%lluMB thermal=%ld bc_tex=%lluMB "
         "archive dhit=%llu dmiss=%llu dadded=%llu input dsamples=%llu dpress=%llu dcamera=%llu "
         "draws=%llu ddraws=%llu cond dskip=%llu ddraw=%llu unknown=%llu prim_fail=%llu "
         "cam dx=%.2f dy=%.2f rx=%d ry=%d remx=%.2f remy=%.2f moves=%llu lat_avg=%.2fms lat_max=%.2fms "
         "prim_subdraws=%llu prim_gate_reject=%llu",
         frame, fps, p50, p95, mx, (unsigned long long)ds_spikes,
         (unsigned long long)ds_footprint_mb(), rss_mb, avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (long)NSProcessInfo.processInfo.thermalState,
         (unsigned long long)bc_mb,
         (unsigned long long)(cs.hits - ds_prev_hit),
         (unsigned long long)(cs.misses - ds_prev_miss),
         (unsigned long long)(cs.added - ds_prev_added),
         (unsigned long long)(samples - ds_prev_samples),
         (unsigned long long)(presses - ds_prev_presses),
         (unsigned long long)(drags - ds_prev_drags),
         (unsigned long long)g_stat_draw,
         (unsigned long long)(g_stat_draw - ds_prev_draw),
         (unsigned long long)(ds_cond_skip - ds_prev_cond_skip),
         (unsigned long long)(ds_cond_draw - ds_prev_cond_draw),
         (unsigned long long)ds_cond_unknown,
         (unsigned long long)ds_prim_fails,
         (drain_dx - ds_prev_drain_dx) / 1000.0, (drain_dy - ds_prev_drain_dy) / 1000.0,
         &dm_ds_cam_rx_now ? dm_ds_cam_rx_now : 0,
         &dm_ds_cam_ry_now ? dm_ds_cam_ry_now : 0,
         (&dm_ds_cam_rem_x_milli ? dm_ds_cam_rem_x_milli : 0) / 1000.0,
         (&dm_ds_cam_rem_y_milli ? dm_ds_cam_rem_y_milli : 0) / 1000.0,
         (unsigned long long)dcam_moves, cam_lat_avg_ms,
         (&dm_ds_cam_lat_us_max ? dm_ds_cam_lat_us_max : 0) / 1000.0,
         (unsigned long long)(dm_prim_subdraws - ds_prev_prim_sub),
         (unsigned long long)(dm_prim_gate_rejects - ds_prev_prim_rej));
    { uint64_t bw_l=0,bw_s=0,bw_f=0; mtl_bw(&bw_l,&bw_s,&bw_f);
      static uint64_t prev_bw_l, prev_bw_s;
      MLOG("[ds-gpu] frame=%llu att_load=%.1fMB/frame att_store=%.1fMB/frame full_rw_passes=%llu thermal=%ld (v18: seed+uncapped fill, mmap cache, 16MB staging)",
           frame, (bw_l-prev_bw_l)/300.0/1048576.0, (bw_s-prev_bw_s)/300.0/1048576.0,
           (unsigned long long)bw_f, (long)NSProcessInfo.processInfo.thermalState);
      prev_bw_l=bw_l; prev_bw_s=bw_s; }
    MLOG("[ds-verify] frame=%llu runtime_new_added=%llu dadded300=%llu runtime_miss=%llu dmiss300=%llu "
         "archive saved=%llu write_failed=%d loaded=%d pso_compile300 n=%llu ms=%.1f "
         "draws_per_frame=%.0f bc_tex=%lluMB dbc300=%lldMB spikes50=%llu "
         "spike_causes compile=%llu upload=%llu draws=%llu gpu-or-game=%llu",
         frame,
         (unsigned long long)(cs.added - ds_base_c.added),
         (unsigned long long)(cs.added - ds_prev_added),
         (unsigned long long)(cs.misses - ds_base_c.miss),
         (unsigned long long)(cs.misses - ds_prev_miss),
         (unsigned long long)cs.saved, cs.write_failed, cs.loaded,
         (unsigned long long)(g_bp_pso_n - ds_prev_pso_n),
         (g_bp_pso_ns - ds_prev_pso_ns) / 1e6,
         (g_stat_draw - ds_prev_draw) / 300.0,
         (unsigned long long)bc_mb, (long long)bc_mb - (long long)ds_prev_bc,
         (unsigned long long)ds_spikes,
         (unsigned long long)ds_spike_compile, (unsigned long long)ds_spike_upload,
         (unsigned long long)ds_spike_draws, (unsigned long long)ds_spike_other);
    { static uint64_t pp, psync, ptaken, pkick, pao;
      MLOG("[ds-watch2] frame=%llu pass d=%llu sig_top_n=%llu att_bytes_per_pass=%.0f "
           "pso sync=%llu/%.1fms taken=%llu/%.1fms kicked=%llu lmap=%llu variant=%llu fail=%llu "
           "alpha ref_ops=%llu ref=%.4f min=%.4f max=%.4f miss_hist=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu applied=0 "
           "ao d=%llu imgw=%llu wrote=%llu dontcare=%llu store=%llu "
           "bypass fn_u=%llu dual=%llu fn_p=%llu nonpoint=%llu fsfn=%llu stageless=%llu quar=%llu runtime_variant=%llu archive_dead=%llu "
           "fill kicked=%llu skipped=%llu done=%llu resident=%u",
           frame, (unsigned long long)(ds_w_pass_n - pp),
           (unsigned long long)ds_w_pass_tab[0].n,
           ds_w_pass_n ? (double)ds_w_pass_bytes / (double)ds_w_pass_n : 0,
           (unsigned long long)(ds_w_pso_sync - psync), ds_w_pso_sync_ns / 1e6,
           (unsigned long long)(ds_w_pso_taken - ptaken), ds_w_pso_taken_ns / 1e6,
           (unsigned long long)(ds_w_pso_kicked - pkick),
           (unsigned long long)ds_w_pso_lmap, (unsigned long long)ds_w_pso_variant,
           (unsigned long long)ds_w_pso_fail,
           (unsigned long long)ds_w_alpha_ref_ops, ds_w_alpha_ref_last,
           ds_w_alpha_ref_min, ds_w_alpha_ref_max,
           (unsigned long long)ds_w_alpha_miss_hist[0], (unsigned long long)ds_w_alpha_miss_hist[1],
           (unsigned long long)ds_w_alpha_miss_hist[2], (unsigned long long)ds_w_alpha_miss_hist[3],
           (unsigned long long)ds_w_alpha_miss_hist[4], (unsigned long long)ds_w_alpha_miss_hist[5],
           (unsigned long long)ds_w_alpha_miss_hist[6], (unsigned long long)ds_w_alpha_miss_hist[7],
           (unsigned long long)ds_w_alpha_miss_hist[8],
           (unsigned long long)(ds_w_ao_n - pao), (unsigned long long)ds_w_ao_imgw,
           (unsigned long long)ds_w_ao_wrote, (unsigned long long)ds_w_ao_dc,
           (unsigned long long)ds_w_ao_store,
           (unsigned long long)atomic_load(&ds_bypass_cls[0]),
           (unsigned long long)atomic_load(&ds_bypass_cls[1]),
           (unsigned long long)atomic_load(&ds_bypass_cls[2]),
           (unsigned long long)atomic_load(&ds_bypass_cls[3]),
           (unsigned long long)atomic_load(&ds_bypass_cls[4]),
           (unsigned long long)atomic_load(&ds_bypass_cls[5]),
           (unsigned long long)atomic_load(&ds_bypass_cls[6]),
           (unsigned long long)atomic_load(&ds_bypass_cls[7]),
           (unsigned long long)atomic_load(&ds_bypass_cls[8]),
           (unsigned long long)atomic_load(&g_ds_fill_kicked),
           (unsigned long long)atomic_load(&g_ds_fill_skipped),
           (unsigned long long)atomic_load(&g_ds_fill_done),
           atomic_load(&g_ds_fill_resident));
      pp = ds_w_pass_n; psync = ds_w_pso_sync; ptaken = ds_w_pso_taken;
      pkick = ds_w_pso_kicked; pao = ds_w_ao_n; }
    ds_prev_bc = bc_mb; ds_prev_pso_n = g_bp_pso_n; ds_prev_pso_ns = g_bp_pso_ns;
    ds_prev_hit = cs.hits; ds_prev_miss = cs.misses; ds_prev_added = cs.added;
    ds_prev_samples = samples; ds_prev_presses = presses; ds_prev_drags = drags;
    ds_prev_cam_moves = cam_moves; ds_prev_cam_lat = cam_lat;
    ds_prev_drain_dx = drain_dx; ds_prev_drain_dy = drain_dy;
    ds_prev_prim_sub = dm_prim_subdraws; ds_prev_prim_rej = dm_prim_gate_rejects;
    ds_prev_draw = g_stat_draw;
    ds_prev_cond_skip = ds_cond_skip; ds_prev_cond_draw = ds_cond_draw;
}
