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
// Alpha test (overlay v28): legacy renderer never wired NVN alpha
// func/ref, so BC1-RGBA punch-through foliage/decal quads drew solid
// (dotted checker/wire boxes, v26 pics; cache 100% miss 0). Port of
// pinned modern atest/at_fn/at_bind using shipped _ba metallibs.
// DM_DS_ALPHA=0 restores v27 exactly. DM_DS_BC1_ALPHA must stay unset:
// alpha-one would defeat the test and break real cutouts.
static _Atomic uint64_t dm_alpha_key_on, dm_alpha_no_alpha, dm_alpha_int_cfmt,
    dm_alpha_slice, dm_alpha_swap, dm_alpha_miss, dm_alpha_specialized,
    dm_alpha_binds, dm_alpha_load_ok, dm_alpha_load_fail,
    dm_alpha_prim_conflict, dm_alpha_func_hist[8];
static _Atomic uint32_t dm_alpha_last_ref_bits;
static int dm_ds_alpha_on(void) {
    static int on = -1;
    if (on < 0) { const char *e = getenv("DM_DS_ALPHA"); on = !(e && !strcmp(e, "0"));
        MLOG("[ds-alpha] alpha test %s (DM_DS_ALPHA=%s; _ba metallibs buffer30; DM_DS_BC1_ALPHA must be unset)",
             on ? "on" : "OFF v27-behaviour", e ?: "1-default"); }
    return on;
}
static void dm_ds_store_note(int idx, int depth, int imgw, int wrote, int dontcare) {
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
    dm_ds_alpha_on();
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
    { static uint64_t p_key, p_no, p_int, p_slice, p_swap, p_miss, p_spec, p_binds, p_ok, p_fail, p_prim;
      uint64_t a_key = atomic_load(&dm_alpha_key_on), a_no = atomic_load(&dm_alpha_no_alpha),
               a_int = atomic_load(&dm_alpha_int_cfmt), a_slice = atomic_load(&dm_alpha_slice),
               a_swap = atomic_load(&dm_alpha_swap), a_miss = atomic_load(&dm_alpha_miss),
               a_spec = atomic_load(&dm_alpha_specialized), a_binds = atomic_load(&dm_alpha_binds),
               a_ok = atomic_load(&dm_alpha_load_ok), a_fail = atomic_load(&dm_alpha_load_fail),
               a_prim = atomic_load(&dm_alpha_prim_conflict);
      uint32_t ref_bits = atomic_load(&dm_alpha_last_ref_bits); float ref; memcpy(&ref, &ref_bits, 4);
      MLOG("[ds-alpha] frame=%llu dkey_on=%llu dno_alpha=%llu dint_cfmt=%llu dslice=%llu "
           "dswap=%llu dmiss=%llu dspecialized_skip=%llu dbinds=%llu dload_ok=%llu dload_fail=%llu "
           "dprim_conflict=%llu func_hist=%llu/%llu/%llu/%llu/%llu/%llu/%llu last_ref=%.4f total_binds=%llu",
           frame, (unsigned long long)(a_key-p_key), (unsigned long long)(a_no-p_no),
           (unsigned long long)(a_int-p_int), (unsigned long long)(a_slice-p_slice),
           (unsigned long long)(a_swap-p_swap), (unsigned long long)(a_miss-p_miss),
           (unsigned long long)(a_spec-p_spec), (unsigned long long)(a_binds-p_binds),
           (unsigned long long)(a_ok-p_ok), (unsigned long long)(a_fail-p_fail),
           (unsigned long long)(a_prim-p_prim),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[1]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[2]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[3]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[4]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[5]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[6]),
           (unsigned long long)atomic_load(&dm_alpha_func_hist[7]),
           ref, (unsigned long long)a_binds);
      p_key=a_key; p_no=a_no; p_int=a_int; p_slice=a_slice; p_swap=a_swap; p_miss=a_miss;
      p_spec=a_spec; p_binds=a_binds; p_ok=a_ok; p_fail=a_fail; p_prim=a_prim; }
    ds_prev_bc = bc_mb; ds_prev_pso_n = g_bp_pso_n; ds_prev_pso_ns = g_bp_pso_ns;
    ds_prev_hit = cs.hits; ds_prev_miss = cs.misses; ds_prev_added = cs.added;
    ds_prev_samples = samples; ds_prev_presses = presses; ds_prev_drags = drags;
    ds_prev_cam_moves = cam_moves; ds_prev_cam_lat = cam_lat;
    ds_prev_drain_dx = drain_dx; ds_prev_drain_dy = drain_dy;
    ds_prev_prim_sub = dm_prim_subdraws; ds_prev_prim_rej = dm_prim_gate_rejects;
    ds_prev_draw = g_stat_draw;
    ds_prev_cond_skip = ds_cond_skip; ds_prev_cond_draw = ds_cond_draw;
}
