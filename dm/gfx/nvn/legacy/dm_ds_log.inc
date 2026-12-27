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
// [ds-spike] frame= ft_ms= (max 1/s)
// [ds-black] first pipeline failure vs first gameplay frame timestamps,
//      conditional-render summary. No brightness/gamma faking anywhere.

static uint64_t g_stat_draw, g_stat_pass;   // tentative; defined below

__attribute__((weak)) extern volatile uint64_t dm_ds_input_samples;
__attribute__((weak)) extern volatile uint64_t dm_ds_input_presses;
__attribute__((weak)) extern volatile uint64_t dm_ds_cam_drags;
__attribute__((weak)) extern volatile uint64_t dm_ds_cam_moves, dm_ds_cam_lat_us_total, dm_ds_cam_lat_us_max;
__attribute__((weak)) extern volatile int32_t dm_ds_cam_rx_now, dm_ds_cam_ry_now;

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
static uint64_t ds_first_fail_ns, ds_first_gameplay_ns, ds_prim_fails;
static uint64_t ds_cond_unknown;   // ds_cond_skip/draw declared at the mtl_set_frame hook
static uint64_t ds_prev_cond_skip, ds_prev_cond_draw;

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
// Called from OP_RENDER_COND replay (overlay hook).
static void dm_ds_cond_note(int would_skip, int known) {
    if (!known) ds_cond_unknown++;
    else if (would_skip) ds_cond_skip++;
    else ds_cond_draw++;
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
    if (!dm_ds_log_on()) return;
    uint64_t now = bp_now();
    if (ds_last_frame_ns && frame > ds_frame_seen) {
        uint64_t dt = now - ds_last_frame_ns;
        if (dt < 2000000000ull) {   // ignore background gaps
            ds_ft_us[frame % DS_FT_RING] = (uint32_t)(dt / 1000);
            if (dt > 50000000ull) {
                ds_spikes++;
                if (now - ds_last_spike_log_ns >= 1000000000ull) {
                    ds_last_spike_log_ns = now;
                    MLOG("[ds-spike] frame=%llu ft=%.1fms draws=%llu footprint=%lluMB",
                         (unsigned long long)frame, dt / 1e6,
                         (unsigned long long)g_stat_draw,
                         (unsigned long long)ds_footprint_mb());
                }
            }
        }
    }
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
    if (!dm_ds_log_on()) return;
    uint32_t sorted[DS_FT_RING]; int n = 0;
    for (int i = 0; i < DS_FT_RING; i++) if (ds_ft_us[i]) sorted[n++] = ds_ft_us[i];
    qsort(sorted, n, sizeof *sorted, ds_cmp_u32);
    double p50 = n ? sorted[n / 2] / 1000.0 : 0;
    double p95 = n ? sorted[(n * 95) / 100] / 1000.0 : 0;
    double mx = n ? sorted[n - 1] / 1000.0 : 0;
    double fps = p50 > 0 ? 1000.0 / p50 : 0;
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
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
    double cam_lat_avg_ms = dcam_moves ? (cam_lat - ds_prev_cam_lat) / 1000.0 / dcam_moves : 0;
    MLOG("[ds] frame=%llu fps=%.1f ft_ms p50=%.2f p95=%.2f max=%.2f spikes50=%llu "
         "footprint=%lluMB rss=%lluMB avail=%lluMB gpu=%lluMB thermal=%ld bc_tex=%lluMB "
         "archive dhit=%llu dmiss=%llu dadded=%llu input dsamples=%llu dpress=%llu dcamera=%llu "
         "draws=%llu ddraws=%llu cond dskip=%llu ddraw=%llu unknown=%llu prim_fail=%llu "
         "cam rx=%d ry=%d moves=%llu lat_avg=%.2fms lat_max=%.2fms",
         frame, fps, p50, p95, mx, (unsigned long long)ds_spikes,
         (unsigned long long)ds_footprint_mb(), rss_mb, avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (long)NSProcessInfo.processInfo.thermalState,
         (unsigned long long)ds_bc_tex_mb(),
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
         &dm_ds_cam_rx_now ? dm_ds_cam_rx_now : 0,
         &dm_ds_cam_ry_now ? dm_ds_cam_ry_now : 0,
         (unsigned long long)dcam_moves, cam_lat_avg_ms,
         (&dm_ds_cam_lat_us_max ? dm_ds_cam_lat_us_max : 0) / 1000.0);
    ds_prev_hit = cs.hits; ds_prev_miss = cs.misses; ds_prev_added = cs.added;
    ds_prev_samples = samples; ds_prev_presses = presses; ds_prev_drags = drags;
    ds_prev_cam_moves = cam_moves; ds_prev_cam_lat = cam_lat;
    ds_prev_draw = g_stat_draw;
    ds_prev_cond_skip = ds_cond_skip; ds_prev_cond_draw = ds_cond_draw;
}
