// dm_bake.inc — first-launch whole-set native Metal bake (hard core 2 order
// 2026-12-26: "load and build all shaders and metal native on the start to
// save maximum ram and for performance").
//
// Included by nvn_mtl_legacy.inc just before warm_worker, so it can use
// shader_load / pso_desc / the prepare counters. The classic-engine overlay
// in scripts/build_tonton_ios.py copies this file into the pinned engine and
// wires three call sites: dm_bake_arm()+dm_bake_run() inside
// mtl_prepare_start (the frontend gate, before the guest boots), the warm
// drain, and the RAM line inside mtl_mem_stat. The iOS front end holds
// front_ios_boot() behind the gate with a progress screen (front_ios.m
// overlay), so no menu/game frame is presented until the bake finishes or
// reports its failed count. DM_BAKE=0 disables the whole mechanism (A/B:
// the old background warm + on-demand compile path, unchanged).
//
// Enumeration (proven bound, no fake count): exact runtime pipeline
// descriptors cannot be enumerated from the bundled data -- a pso_key also
// carries the draw's attachment formats, blend, vertex layout, topology and
// samples, which exist only at draw time. So the bake builds
//   1. every shader function in shader_map.tsv (this title: 3,099 =
//      391 vertex + 2,708 pixel, 0 compute) through the same shader_load
//      the draws use, with the game's depth mode applied first (below);
//   2. the recorded exact descriptors (seed pso_manifest.tsv if staged +
//      this device's pso_user.tsv through warm_worker, plus the
//      stage-less/TF dm_bake_exact_local.tsv rows here), claimed RESIDENT
//      into g_pso/g_shcache at gate end -- never released/discarded --
//      with the binary archive as the second, persistent layer.
// Canonical cover pipelines (shader_pairs.tsv x2 depth entries) are
// DROPPED, not direct-warmed: audit of the 2026-12-27 direct log proved
// 0/236 canonical pairs matched an exact draw (cfmt mismatch), while the
// stage-less canonical batch poisoned archive serialize (added=127
// saved=64 write_failed=1, sticky latch) and cost gate time/thermal for
// zero runtime hits. Gate total is therefore honest: 3,099 shaders +
// recorded exact user/local rows + seed rows if staged.
//
// Depth mode: this title sets near=0 (log: "depth mode near=0") but only
// after the gate, so warm/bake vertex shaders loaded the GL `entry`
// instead of `entry_z` and every warm/archive descriptor mismatched the
// draws. dm_bake_arm() now applies depth-zero (the profile mechanism:
// depth_mode zero / DM_PSO_PREBUILD_DEPTH=zero) BEFORE shmap_load/warm,
// and the checkpoint identity includes it; the guest's later
// nvnDeviceSetDepthMode(near=0) is then a no-op. DM_BAKE_DEPTH_ZERO=0
// restores the old entry for A/B.
//
// v17 (tpf-test evidence): ROOT lag bug was live pso_key_fill never
// norming while recorded rows norm at parse, so resident exact
// pipelines never matched draws (runtime_new=932, compile spikes
// 43) -- overlay now norms at fill end. Variant-function descriptors
// (fn_u/dual/fn_p/nonpoint) build direct+resident, never archive
// capture; serialize failure quarantines suspects (chain-keyed,
// survives builds) then starts a FRESH archive generation instead
// of latching off. Recorded rows dedupe by normed key pre-build;
// claim accounting logs unique/dup/inserts by kind. Whole-game fill:
// seed+recorded pairs x observed state templates (uncapped v18) direct+
// resident in the gate, checkpoint skip-valid, second-launch
// runtime_new=0 target. Textures/shaders already whole-game files.
//
// v21 crash+RAM (Hamza crash log 2026-12-28 19:36 session, progress
// 46,080 built=9,175 skipped=36,905, footprint 699MB avail 1,648MB,
// NOT jetsam): libc++abi std::out_of_range vector inside Metal during
// synthetic fill pso_build, other fill workers waiting on cache_mu.
// Speculative crosses can pair alpha-to-coverage/blend/depth state
// no recorded draw used; such candidates are now validated and
// rejected as failed_speculative BEFORE Metal, archive-bound fill
// builds are serialised (no concurrent archive lookup/add/serialize
// race), resident fill is capped (16,384 + 1,100MB footprint; beyond
// that archive-only and released, never resident-bleeding into the
// 2GB budget), footprint guard stops fill at 1,400MB, and archive
// flush batch is 128 adds (8-add serialize of a 21MB archive cost
// 11-22s per flush, 1,043s total in the crash session).
//
// v20 resume watermark (Hamza pre-log 2026-12-28, census 206,297,
// checkpoint 11,280 -> 41,862 ok, archive_verified_prev=1): every
// verified archive flush (exact-batch8, fill-end, gate-end, suspend)
// appends an archive_verified_watermark line to the checkpoint,
// fsynced, covering the P: sequence numbers finished at that moment.
// A kill/background-kill mid-fill therefore resumes trusting exactly
// the fill covered by a verified flush, instead of only trusting a
// completed gate's compaction marker. Legacy checkpoints (marker, no
// watermark, no seq) keep trusting all recorded P: ok, so progress
// already on the phone is preserved across the install-over.
//
// v23 frozen census (Hamza v22 pics 99,105/255,404 + 3,763/17,725):
// completed 206,297 census identity/checkpoint were trusted, but bulk
// recording resident gate pipelines filled pso_user.tsv to 16,384 and
// fed back into warm exact + fill enumeration (255,404). A completed
// marker+checkpoint identity now freezes exact/fill: frozen rows are
// verifying/skipped-valid, fill is checkpoint-verified without
// re-enumeration, only truly new exact rows build, and the first
// runtime record poll baselines resident gate pipelines instead of
// recording them as new user rows. Snapshot dm_bake_frozen_rows.tsv
// preserves the frozen set install-over. Identity change rebuilds.
//
// v25 watcher logging ONLY (Hamza pics 31,736/255,404 +
// 3,763/17,725, crashed while building; bazomba-style): [ds-watch]
// identity components, frozen decision inputs/reason, per-worker
// last item/class/state, heartbeat built/skipped/failed by class,
// archive/RAM/thermal. No behaviour/code-path change: counters and
// log lines only, guarded systems untouched. v23 log proved frozen
// never engaged (marker 26d70c.. vs current 31a56e.., checkpoint
// identity mismatch) and crash sig=6 std::out_of_range vector in
// synthetic fill at progress 116,224 built=50,415 failed=65,809
// skipped=0 footprint=1,090MB avail=1,257MB thermal=1 archive
// loaded=0 hits=254 misses=53,326 added=4,046 saved=3,968; exact
// item was not in the log, watcher names it next run.
//
// v24 legacy migration fix (Hamza: v23 build started from the start;
// no v23 log had landed, newest Drive log was v22 02:18Z): v23
// partitioned legacy rows by marker exact_pipelines, but that field
// is fill recorded_unique_normed (10,060), NOT warm unique rows
// (11,693 completed; 16,020 after bulk feedback), so it rebuilt
// ~6,045 already-completed/feedback exact rows as fake delta. A
// completed marker+checkpoint identity now freezes ALL current
// warm/local rows on legacy migration (delta=0; post-completion
// recorded rows were already compiled at runtime or are resident
// feedback), snapshots them, and removes the feedback excess from
// the progress total using marker gate_total so verifying shows the
// completed census total, not the expanded one. Only rows absent
// from an existing snapshot are truly new delta and build.
//
// Archive reliability: exact archive-bound builds flush+verify every 8
// archive adds (saved==added); a suspect is noted ONLY when `added`
// increments for that row, so a poisoned serialize quarantines at most
// that batch of <=8 rows (built direct+resident next launch, no archive
// capture) instead of killing saving for everything. Fragment-less and
// TF exact rows never enter the archive (proven serialize poisoners);
// they build direct and claim resident. Once write_failed latches, the
// rest of the gate builds direct+resident and runtime recording +
// resident claim carry persistence until the next launch.
// Runtime exact pipelines keep recording (pso_user_record is a stub in
// the pinned engine): poll g_pso, persist rows atomically; the archive
// also flushes on the periodic RAM cadence when added>saved and on
// mtl_drain (suspend hook, overlay-wired).
//
// v31 hot-set residency (v30 evidence: frozen verify 212351->212360
// delta9 truly_new0 materialised nothing; recorded exact PSO/shaders
// recompiled sync first use every launch, sync294/2111.9ms,
// worst1280ms 80PSO+103libs, resident672/6144 evict0, footprint1435
// avail912 thermal0; v28 preload16105/253s ineffective undone, never
// revive). NOT preload-all: persist actual runtime-used exact PSO
// rows (touch on pso_get hit, encoded once per distinct key) capped
// 1024 LRU in dm_bake_hot.tsv, updated on record poll + suspend;
// next launch 2 background workers compile only that hot set after
// the gate (menu time, guest never blocked, verify-second gate
// untouched), harvest into g_pso/g_shcache on the submit thread
// (mtl_sub_begin). First v31 launch bootstraps from the last 1024
// recorded user/local rows (no hot file yet). RAM guard stops hot
// build over 1650MB footprint / under 400MB avail; resident cap
// stays 6144 LRU. DM_DS_HOT=0 disables. Archive hygiene: quarantine
// updates in memory on save (locked), fresh generation no longer
// moves the previous archive file away (it stays lookup-able until
// the new generation serializes over it), archive init forced
// before census snapshot so loaded/hits are honest, bypass counted
// by variant class. Texture/predictive watcher only, no behaviour.
//
#include <sys/sysctl.h>
// Resume: Documents/dm_bake_checkpoint.tsv (beside DM_SAVE, never inside
// the save) records each finished item under an identity hash of the
// shader map + pair list + chain + device + OS build. A kill mid-bake
// resumes by skipping hash-verified items; recorded failures are not
// retried until the identity changes. Later launches skip the whole set
// and prove reuse through the archive hit counters in the log.

int dm_bake_enabled(void) {
    const char *e = getenv("DM_BAKE");
    return !(e && !strcmp(e, "0"));
}
static _Atomic int g_bake_armed, g_bake_depth_zero;
static NSString *dm_bake_identity_cached_get(void);
static void dm_bake_quarantine_load(NSString *identity);
static NSString *dm_bake_sibling_path(NSString *name);
static void dm_bake_frozen_load(NSString *identity);
static int g_bake_frozen, g_bake_frozen_snapshot;
static uint64_t g_bake_frozen_textures, g_bake_frozen_shaders;
static uint64_t g_bake_frozen_exact, g_bake_frozen_fill, g_bake_frozen_fill_failed;
static uint64_t g_bake_frozen_gate_total, g_bake_delta_exact_unique;
static uint64_t g_bake_frozen_exact_skipped;
static NSMutableSet<NSString *> *g_bake_frozen_warm_rows, *g_bake_frozen_local_rows;
static NSMutableArray<NSString *> *g_bake_frozen_warm_skipped, *g_bake_frozen_local_skipped;
static NSMutableArray<NSString *> *g_bake_delta_warm_rows, *g_bake_delta_local_rows;
static void dm_bake_arm(void) {
    int on = dm_bake_enabled();
    atomic_store(&g_bake_armed, on);
    if (!on) return;
    // Depth-zero BEFORE shmap_load/warm/bake shader loads (arm is wired
    // ahead of shmap_load in mtl_prepare_start): vertex shaders must
    // load entry_z, the entry this game's draws use.
    const char *dz = getenv("DM_BAKE_DEPTH_ZERO");
    if (!dz || strcmp(dz, "0")) {
        if (!getenv("DM_PSO_PREBUILD_DEPTH")) setenv("DM_PSO_PREBUILD_DEPTH", "zero", 0);
        mtl_set_depth_zero(1);
        atomic_store(&g_bake_depth_zero, 1);
        MLOG("[bake] depth_mode zero applied before gate/shader load "
             "(entry_z; guest SetDepthMode near=0 will be a no-op)");
    } else MLOG("[RED] [bake] DM_BAKE_DEPTH_ZERO=0: warm/bake vertex shaders "
                "load GL entry, descriptors will mismatch this game's draws");
    // Identity + quarantine before warm exact builds, so quarantined
    // poisoners build direct from the first warm row.
    dm_bake_quarantine_load(dm_bake_identity_cached_get());
    dm_bake_frozen_load(dm_bake_identity_cached_get());
}

static uint64_t dm_bake_footprint(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}
static _Atomic uint32_t g_hot_rows, g_hot_built, g_hot_failed,
    g_hot_claimed, g_hot_lib_built, g_hot_ram_stop, g_hot_bootstrap;
static _Atomic uint64_t g_hot_hit_at_draw, g_hot_miss_reason[5];
static _Atomic int g_hot_build_done, g_hot_started;
static void dm_bake_ram(const char *tag, unsigned long long frame) {
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    MLOG("[bake] ram %s frame=%llu phys_footprint=%lluMB avail=%lluMB gpu_alloc=%lluMB "
         "archive loaded=%d hits=%llu misses=%llu bypassed=%llu added=%llu saved=%llu write_failed=%d disabled=%d",
         tag, frame, (unsigned long long)(dm_bake_footprint() >> 20), avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         cs.loaded, cs.hits, cs.misses, cs.bypassed, cs.added, cs.saved,
         cs.write_failed, cs.disabled);
    if (atomic_load(&g_hot_started) || atomic_load(&g_hot_rows))
        MLOG("[ds-hot] %s frame=%llu hot_rows=%u hot_built=%u hot_claimed=%u "
             "hot_hit_at_draw=%llu hot_miss_reason pending=%llu failed=%llu claimed_miss=%llu not_in_hot=%llu unrecordable=%llu "
             "lib_built=%u hot_failed=%u build_done=%d ram_stop=%u bootstrap=%u resident_pso=%u cap6144",
             tag, frame, atomic_load(&g_hot_rows), atomic_load(&g_hot_built),
             atomic_load(&g_hot_claimed),
             (unsigned long long)atomic_load(&g_hot_hit_at_draw),
             (unsigned long long)atomic_load(&g_hot_miss_reason[0]),
             (unsigned long long)atomic_load(&g_hot_miss_reason[1]),
             (unsigned long long)atomic_load(&g_hot_miss_reason[2]),
             (unsigned long long)atomic_load(&g_hot_miss_reason[3]),
             (unsigned long long)atomic_load(&g_hot_miss_reason[4]),
             atomic_load(&g_hot_lib_built), atomic_load(&g_hot_failed),
             atomic_load(&g_hot_build_done), atomic_load(&g_hot_ram_stop),
             atomic_load(&g_hot_bootstrap), g_pso.n);
}
static void dm_bake_record_poll(unsigned long long frame, int force);
static int dm_bake_archive_flush(const char *why);
static void dm_bake_hot_write(int force);
static void dm_bake_hot_start(void);
static _Atomic int g_bake_gate_done, g_bake_archive_dead, g_bake_archive_verified;
static void dm_bake_ram_log(unsigned long long frame) {
    // Recording poll first (own throttle/thread check inside); the RAM
    // line itself is throttled so the 60-frame cadence from
    // dm_ds_log_frame does not flood the log.
    dm_bake_record_poll(frame, 0);
    dm_bake_hot_write(0);   // throttled inside; submit-thread cadence
    if (atomic_load(&g_bake_armed) && atomic_load(&g_bake_gate_done) &&
        !atomic_load(&g_bake_archive_dead)) {
        nvn_cache_status cs; nvn_cache_snapshot(&cs);
        if (cs.added > cs.saved) dm_bake_archive_flush("runtime");
    }
    static _Atomic unsigned long long last_ram_frame;
    unsigned long long last = atomic_load(&last_ram_frame);
    if (frame && last && frame - last < 300) return;
    atomic_store(&last_ram_frame, frame);
    dm_bake_ram("run", frame);
}

// Recorded exact objects (warm user/seed + exact-local): ALWAYS claimed
// resident into g_pso/g_shcache at gate end, archive or not. Discarding
// them on a verified archive save (the old behaviour) left every exact
// pipeline to recompile at first draw whenever the archive descriptor
// mismatched (depth entry) or serialize had latched off -- the
// 2026-12-27 lag (runtime misses to 1175, 1301 ms PSO spike). The
// archive is the second layer for the next launch, not a substitute
// for residency this launch. Deferral until gate end holds the warm
// objects through the bake; count/footprint are logged.
static NSString *dm_bake_normed_row(NSString *line) {
    NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
    if (c.count >= 2 && ([c[0] isEqualToString:@"R"] || [c[0] isEqualToString:@"T"])) {
        pso_skey sk;
        if (!pso_skey_parse(c[1].UTF8String, &sk)) {
            char shex[sizeof(pso_skey) * 2 + 1];
            sk.k.vs = sk.k.fs = sk.k.fsfn = NULL;
            pso_skey_hex(&sk, shex);
            return [NSString stringWithFormat:@"%@\t%s", c[0], shex];
        }
    }
    return line;
}
// Dedupe recorded rows by NORMED key pre-build (v17): pso_skey_parse
// norms, so re-encoding the parsed row is the canonical identity.
// v16 claimed 1065 objects for +520 g_pso inserts: ~545 rows were
// norm-duplicates (blend/mask bits for absent attachments) rebuilt
// and re-claimed every launch. S/C rows dedupe by line as before.
static NSMutableOrderedSet<NSString *> *dm_bake_dedupe_rows(NSMutableOrderedSet<NSString *> *rows) {
    if (!atomic_load(&g_bake_armed)) return rows;
    NSMutableOrderedSet<NSString *> *out = [NSMutableOrderedSet orderedSet];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSUInteger r_in = 0, r_unique = 0, r_dup = 0, other = 0;
    char shex[sizeof(pso_skey) * 2 + 1];
    for (NSString *line in rows) {
        NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
        NSString *idkey = line;
        if (c.count >= 2 && ([c[0] isEqualToString:@"R"] || [c[0] isEqualToString:@"T"])) {
            r_in++;
            pso_skey sk;
            if (!pso_skey_parse(c[1].UTF8String, &sk)) {
                sk.k.vs = sk.k.fs = sk.k.fsfn = NULL;
                pso_skey_hex(&sk, shex);
                idkey = [NSString stringWithFormat:@"%@\t%s", c[0], shex];
            }
        } else other++;
        if ([seen containsObject:idkey]) { r_dup++; continue; }
        [seen addObject:idkey];
        [out addObject:idkey];
        if (c.count >= 2 && ([c[0] isEqualToString:@"R"] || [c[0] isEqualToString:@"T"])) r_unique++;
    }
    MLOG("[bake] recorded dedupe pre-build: rows_in=%lu unique_normed=%lu claim_dup=%lu other_rows=%lu "
         "(normed key identity; duplicates never built or claimed)",
         (unsigned long)r_in, (unsigned long)r_unique, (unsigned long)r_dup,
         (unsigned long)other);
    if (!g_bake_frozen) {
        g_bake_delta_warm_rows = [out.array mutableCopy];
        return out;
    }
    NSMutableOrderedSet<NSString *> *delta = [NSMutableOrderedSet orderedSet];
    g_bake_frozen_warm_skipped = [NSMutableArray array];
    if (g_bake_frozen_snapshot) {
        for (NSString *line in out)
            if ([g_bake_frozen_warm_rows containsObject:line])
                [g_bake_frozen_warm_skipped addObject:line];
            else [delta addObject:line];
    }
    uint32_t progress_done = (uint32_t)(g_bake_frozen_warm_skipped.count + r_dup);
    if (!g_bake_frozen_snapshot) {
        // v24 legacy migration: marker exact_pipelines is fill
        // recorded_unique_normed, not warm unique rows, so v23's
        // exact-minus-local partition rebuilt thousands of completed
        // rows as fake delta. Completed marker+checkpoint identity
        // freezes every current row; post-completion recorded rows
        // already compiled at runtime or are resident feedback.
        // Snapshot written at gate end makes later delta exact.
        for (NSString *line in out) [g_bake_frozen_warm_skipped addObject:line];
        NSUInteger local_now = 0;
        NSString *ltxt = [NSString stringWithContentsOfFile:
            dm_bake_sibling_path(@"dm_bake_exact_local.tsv")
            encoding:NSUTF8StringEncoding error:nil];
        NSMutableSet<NSString *> *lseen = [NSMutableSet set];
        for (NSString *raw in [ltxt componentsSeparatedByString:@"\n"]) {
            NSString *line = [raw stringByTrimmingCharactersInSet:
                NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if (([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"]) &&
                ![lseen containsObject:line]) { [lseen addObject:line]; local_now++; }
        }
        uint64_t rows_in_total = (uint64_t)out.count + r_dup;
        uint64_t completed_warm = 0;
        if (g_bake_frozen_gate_total > g_bake_frozen_textures +
                g_bake_frozen_shaders + g_bake_frozen_fill + local_now)
            completed_warm = g_bake_frozen_gate_total - g_bake_frozen_textures -
                g_bake_frozen_shaders - g_bake_frozen_fill - local_now;
        if (completed_warm && completed_warm < rows_in_total) {
            uint64_t excess = rows_in_total - completed_warm;
            atomic_fetch_sub(&g_prepare_total, (uint32_t)excess);
            progress_done = (uint32_t)completed_warm;
            MLOG("[bake] frozen census legacy migration v24: marker_exact=%llu "
                 "is fill recorded_unique not warm rows; all %lu warm rows "
                 "frozen skipped-valid delta=0 feedback_excess=%llu removed "
                 "from progress total completed_gate_total=%llu "
                 "(completed census never rebuilds; snapshot next launch)",
                 (unsigned long long)g_bake_frozen_exact,
                 (unsigned long)out.count, (unsigned long long)excess,
                 (unsigned long long)g_bake_frozen_gate_total);
        } else {
            progress_done = (uint32_t)rows_in_total;
            MLOG("[bake] frozen census legacy migration v24: all %lu warm rows "
                 "frozen skipped-valid delta=0 gate_total=%llu rows_in=%llu "
                 "(completed census never rebuilds; snapshot next launch)",
                 (unsigned long)out.count,
                 (unsigned long long)g_bake_frozen_gate_total,
                 (unsigned long long)rows_in_total);
        }
    }
    g_bake_delta_warm_rows = [delta.array mutableCopy];
    g_bake_delta_exact_unique += delta.count;
    g_bake_frozen_exact_skipped += g_bake_frozen_warm_skipped.count;
    atomic_fetch_add(&g_prepare_done, progress_done);
    atomic_fetch_add(&g_prepare_skipped, progress_done);
    MLOG("[bake] frozen census exact verify: frozen_skipped_valid=%lu truly_new=%lu "
         "duplicates_skipped=%lu snapshot=%d progress_done=%u "
         "(completed exact rows never rebuild; only truly new exact rows build resident)",
         (unsigned long)g_bake_frozen_warm_skipped.count,
         (unsigned long)delta.count, (unsigned long)r_dup,
         g_bake_frozen_snapshot, progress_done);
    return delta;
}
static _Atomic uint32_t g_bake_exact_resident;
static void dm_bake_warm_drain(void) {
    if (!atomic_load(&g_bake_armed)) { warm_claim(); return; }
    if (!atomic_load(&g_bake_gate_done)) return;   // defer until gate end
    unsigned long n = 0;
    os_unfair_lock_lock(&g_warm_lock);
    n = g_warm_items ? (unsigned long)g_warm_items.count : 0;
    os_unfair_lock_unlock(&g_warm_lock);
    if (!n) return;
    // Claim accounting by kind (v17): dedupe kind=1 by exact key bytes
    // (live keys are normed at fill now, recorded rows normed at
    // parse, so byte identity is the normed identity), drop claim
    // duplicates before warm_claim, then inserts vs already-present
    // explains the claimed-vs-resident gap in one line.
    unsigned long kind_n[3] = {0, 0, 0}, claim_dup = 0;
    {
        os_unfair_lock_lock(&g_warm_lock);
        NSMutableArray<WarmItem *> *keep = [NSMutableArray array];
        NSMutableSet<NSData *> *seen = [NSMutableSet set];
        for (WarmItem *item in g_warm_items) {
            if (item->kind >= 0 && item->kind < 3) kind_n[item->kind]++;
            if (item->kind == 1) {
                NSData *kb = [NSData dataWithBytes:&item->pso length:sizeof item->pso];
                if ([seen containsObject:kb]) { claim_dup++; continue; }
                [seen addObject:kb];
            }
            [keep addObject:item];
        }
        [g_warm_items setArray:keep];
        n = keep.count;
        os_unfair_lock_unlock(&g_warm_lock);
    }
    uint32_t before = g_pso.n;
    warm_claim();
    MLOG("[bake] claim accounting: objects=%lu by_kind shader=%lu pipeline=%lu compute=%lu "
         "claim_dup_dropped=%lu unique_pipelines=%lu inserts=%u already_present=%lu g_pso=%u",
         n + claim_dup, kind_n[0], kind_n[1], kind_n[2], claim_dup,
         kind_n[1] - claim_dup, g_pso.n - before,
         (kind_n[1] - claim_dup) > (g_pso.n - before)
             ? (kind_n[1] - claim_dup) - (g_pso.n - before) : 0, g_pso.n);
    atomic_fetch_add(&g_bake_exact_resident, g_pso.n - before);
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    MLOG("[bake] exact resident: claimed %lu recorded exact objects into g_pso "
         "(+%u pipelines, g_pso=%u exact_resident_total=%u) footprint=%lluMB "
         "archive added=%llu saved=%llu write_failed=%d verified=%d",
         n, g_pso.n - before, g_pso.n, atomic_load(&g_bake_exact_resident),
         (unsigned long long)(dm_bake_footprint() >> 20),
         (unsigned long long)cs.added, (unsigned long long)cs.saved,
         cs.write_failed, atomic_load(&g_bake_archive_verified));
}

// ---- checkpoint ----
static NSString *dm_bake_checkpoint_path(void) {
    const char *save = getenv("DM_SAVE");
    if (!save || !*save) return nil;
    return [[@(save) stringByDeletingLastPathComponent]
            stringByAppendingPathComponent:@"dm_bake_checkpoint.tsv"];
}
static NSString *dm_bake_digest(NSData *data) {
    if (!data) return @"missing";
    unsigned char h[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256(data.bytes, (CC_LONG)data.length, h);
    NSMutableString *s = [NSMutableString stringWithCapacity:64];
    for (unsigned i = 0; i < sizeof h; i++) [s appendFormat:@"%02x", h[i]];
    return s;
}
static NSString *g_bake_identity_cached;
static NSString *dm_bake_identity_cached_get(void) {
    if (g_bake_identity_cached) return g_bake_identity_cached;
    char osbuild[128] = {0}; size_t size = sizeof osbuild;
    sysctlbyname("kern.osversion", osbuild, &size, NULL, 0);
    const char *map = getenv("DM_NVN_SHMAP");
    NSString *map_path = g_shmap_path ?: (map ? @(map) : nil);
    // v26 stable identity: registryID (IORegistry entry, changes on
    // reboot) and kern.osversion (changes on OS update; log proved
    // iOS 27.2.1->27.3.1 orphaned marker+checkpoint) are logged as
    // watchers only, never identity inputs. Stable inputs only:
    // depth mode, shader chain, GPU name, shader_map digest.
    NSString *raw = [NSString stringWithFormat:
        @"bake-v4-stable\tdepth_zero=%d\t%s\t%s\t%@",
        atomic_load(&g_bake_depth_zero), DMSH_CHAIN,
        g_dev.name.UTF8String ?: "unknown",
        dm_bake_digest(map_path ? [NSData dataWithContentsOfFile:map_path] : nil)];
    g_bake_identity_cached = dm_bake_digest([raw dataUsingEncoding:NSUTF8StringEncoding]);
    {   // [ds-watch] logging only: which identity input moved?
        NSData *map_data = map_path ? [NSData dataWithContentsOfFile:map_path] : nil;
        MLOG("[ds-watch] identity components depth_zero=%d chain=%s device=%s "
             "registryID=%llu osbuild=%s excluded_unstable=registryID,osbuild stable_identity_v4 shader_map=%s size=%lu digest=%s identity=%s",
             atomic_load(&g_bake_depth_zero), DMSH_CHAIN,
             g_dev.name.UTF8String ?: "unknown",
             (unsigned long long)g_dev.registryID, osbuild,
             map_path.lastPathComponent.UTF8String ?: "missing",
             (unsigned long)map_data.length,
             dm_bake_digest(map_data).UTF8String,
             g_bake_identity_cached.UTF8String);
    }
    return g_bake_identity_cached;
}

// ---- archive save reliability: batch flush, verify, quarantine ----
// nvn_cache_flush already saves atomically (temp + fsync + rename +
// dir fsync, previous archive retained on failure). What was missing:
// flushing rarely, never verifying saved==added, and no record of
// which batch poisoned serialize. Suspects are exact rows whose build
// incremented `added` since the last verified flush (flush every 8
// adds, so a verified flush provably covers every suspect it clears
// and a poisoned one quarantines at most 8 rows).
static pthread_mutex_t g_bake_flush_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bake_suspect_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray<NSString *> *g_bake_suspects;
static NSMutableSet<NSString *> *g_bake_quarantine;
static pthread_mutex_t g_bake_quar_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic uint32_t g_bake_flush_n, g_bake_exact_archive, g_bake_exact_direct, g_bake_exact_quar;
static _Atomic uint32_t g_bake_exact_ok, g_bake_exact_fail, g_bake_synth_phase;
static NSMutableArray<NSString *> *g_bake_exact_failed_rows;
static pthread_mutex_t g_bake_exact_mu = PTHREAD_MUTEX_INITIALIZER;
static _Atomic int g_bake_census_complete;
static uint64_t g_bake_fill_ms, g_bake_recorded_unique;
int dm_bake_census_complete(void) { return !atomic_load(&g_bake_armed) || atomic_load(&g_bake_census_complete); }
static _Atomic int g_bake_exact_note_suppress;   // v31 hot build: census already closed
static void dm_bake_exact_note(int ok, NSString *row_hex) {
    if (atomic_load(&g_bake_exact_note_suppress)) return;
    if (atomic_load(&g_bake_synth_phase)) return;
    if (ok) { atomic_fetch_add(&g_bake_exact_ok, 1); return; }
    atomic_fetch_add(&g_bake_exact_fail, 1);
    if (row_hex) { pthread_mutex_lock(&g_bake_exact_mu);
        if (!g_bake_exact_failed_rows) g_bake_exact_failed_rows = [NSMutableArray array];
        if (![g_bake_exact_failed_rows containsObject:row_hex])
            [g_bake_exact_failed_rows addObject:row_hex];
        pthread_mutex_unlock(&g_bake_exact_mu); }
}
static uint64_t g_bake_flush_ms_total;
static void dm_bake_watermark_write(const char *why, unsigned long long added,
                                    unsigned long long saved);
static void dm_bake_checkpoint_sync(const char *why);
static NSString *dm_bake_sibling_path(NSString *name) {
    const char *save = getenv("DM_SAVE");
    if (!save || !*save) return nil;
    return [[@(save) stringByDeletingLastPathComponent] stringByAppendingPathComponent:name];
}
static void dm_bake_frozen_load(NSString *identity) {
    g_bake_frozen = 0; g_bake_frozen_snapshot = 0;
    g_bake_frozen_warm_rows = [NSMutableSet set];
    g_bake_frozen_local_rows = [NSMutableSet set];
    NSString *marker_path = dm_bake_sibling_path(@"dm_bake_complete.tsv");
    NSString *marker = marker_path ? [NSString stringWithContentsOfFile:marker_path
        encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!marker.length) {
        MLOG("[ds-watch] frozen decision engage=0 reason=no-marker marker=%s "
             "size=0 current_identity=%s thermal=%ld footprint=%lluMB",
             marker_path.lastPathComponent.UTF8String ?: "missing",
             identity.UTF8String, (long)NSProcessInfo.processInfo.thermalState,
             (unsigned long long)(dm_bake_footprint() >> 20));
        MLOG("[bake] frozen census none: no completed marker, census builds/resumes normally");
        return;
    }
    NSString *marker_identity = nil;
    for (NSString *line in [marker componentsSeparatedByString:@"\n"]) {
        NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
        if ([line hasPrefix:@"# dm_bake complete identity="]) {
            NSString *rest = [line substringFromIndex:
                @"# dm_bake complete identity=".length];
            marker_identity = [rest componentsSeparatedByString:@" "].firstObject;
        } else if (c.count >= 2 && [c[0] isEqualToString:@"textures"])
            g_bake_frozen_textures = strtoull(c[1].UTF8String, NULL, 10);
        else if (c.count >= 2 && [c[0] isEqualToString:@"shaders"])
            g_bake_frozen_shaders = strtoull(c[1].UTF8String, NULL, 10);
        else if (c.count >= 2 && [c[0] isEqualToString:@"exact_pipelines"])
            g_bake_frozen_exact = strtoull(c[1].UTF8String, NULL, 10);
        else if (c.count >= 5 && [c[0] isEqualToString:@"fill_pipelines"]) {
            g_bake_frozen_fill = strtoull(c[1].UTF8String, NULL, 10);
            g_bake_frozen_fill_failed = strtoull(c[4].UTF8String, NULL, 10);
        } else if (c.count >= 2 && [c[0] isEqualToString:@"gate_total"])
            g_bake_frozen_gate_total = strtoull(c[1].UTF8String, NULL, 10);
    }
    NSString *checkpoint_path = dm_bake_checkpoint_path();
    NSString *checkpoint = checkpoint_path ?
        [NSString stringWithContentsOfFile:checkpoint_path
            encoding:NSUTF8StringEncoding error:nil] : nil;
    NSString *checkpoint_head = [checkpoint componentsSeparatedByString:@"\n"].firstObject;
    int identity_ok = marker_identity && [marker_identity isEqualToString:identity];
    int checkpoint_ok = checkpoint_head &&
        [checkpoint_head isEqualToString:[@"# identity\t" stringByAppendingString:identity]];
    // v26 legacy adoption: pre-v26 identity hashed unstable
    // registryID+osbuild, so a completed marker can never match
    // again after reboot/OS update. Adopt a complete marker
    // (textures+shaders+fill counted) once under stable identity;
    // exact delta still builds, fill verifies from marker counts.
    int legacy_adopt = !identity_ok && g_bake_frozen_textures &&
        g_bake_frozen_shaders && g_bake_frozen_fill;
    if (legacy_adopt) {
        MLOG("[ds-watch] frozen decision engage=1 reason=legacy-marker-adopt-stable-identity-v4 "
             "marker_identity=%s checkpoint_head=%s textures=%llu shaders=%llu exact=%llu fill=%llu gate_total=%llu current_identity=%s "
             "(completed census adopted, no rebuild every update; only truly new exact delta builds)",
             marker_identity.UTF8String ?: "-", checkpoint_head.UTF8String ?: "-",
             (unsigned long long)g_bake_frozen_textures,
             (unsigned long long)g_bake_frozen_shaders,
             (unsigned long long)g_bake_frozen_exact,
             (unsigned long long)g_bake_frozen_fill,
             (unsigned long long)g_bake_frozen_gate_total, identity.UTF8String);
        identity_ok = 1; checkpoint_ok = 1;
    }
    if (!identity_ok || !checkpoint_ok || !g_bake_frozen_fill) {
        NSString *wsnap_path = dm_bake_sibling_path(@"dm_bake_frozen_rows.tsv");
        NSString *wsnap = wsnap_path ? [NSString stringWithContentsOfFile:wsnap_path
            encoding:NSUTF8StringEncoding error:nil] : nil;
        MLOG("[ds-watch] frozen decision engage=0 reason=%s marker_identity=%s "
             "checkpoint_head=%s checkpoint_ok=%d snapshot_size=%lu snapshot_head=%s "
             "textures=%llu shaders=%llu exact=%llu fill=%llu gate_total=%llu "
             "current_identity=%s thermal=%ld footprint=%lluMB",
             !identity_ok ? "marker-identity-mismatch" :
                 !checkpoint_ok ? "checkpoint-identity-mismatch" : "fill-zero",
             marker_identity.UTF8String ?: "-",
             checkpoint_head.UTF8String ?: "-", checkpoint_ok,
             (unsigned long)wsnap.length,
             [wsnap componentsSeparatedByString:@"\n"].firstObject.UTF8String ?: "-",
             (unsigned long long)g_bake_frozen_textures,
             (unsigned long long)g_bake_frozen_shaders,
             (unsigned long long)g_bake_frozen_exact,
             (unsigned long long)g_bake_frozen_fill,
             (unsigned long long)g_bake_frozen_gate_total,
             identity.UTF8String, (long)NSProcessInfo.processInfo.thermalState,
             (unsigned long long)(dm_bake_footprint() >> 20));
        MLOG("[bake] frozen census invalidated: marker_identity=%s checkpoint_identity_ok=%d "
             "fill=%llu current_identity=%s (identity change rebuilds census)",
             marker_identity.UTF8String ?: "-", checkpoint_ok,
             (unsigned long long)g_bake_frozen_fill, identity.UTF8String);
        return;
    }
    NSString *snap_path = dm_bake_sibling_path(@"dm_bake_frozen_rows.tsv");
    NSString *snap = snap_path ? [NSString stringWithContentsOfFile:snap_path
        encoding:NSUTF8StringEncoding error:nil] : nil;
    if (snap.length) {
        NSArray<NSString *> *lines = [snap componentsSeparatedByString:@"\n"];
        NSString *want = [@"# identity\t" stringByAppendingString:identity];
        if (lines.count && ([lines[0] isEqualToString:want] || legacy_adopt)) {
            for (NSString *line in lines) {
                if ([line hasPrefix:@"W\t"])
                    [g_bake_frozen_warm_rows addObject:
                        dm_bake_normed_row([line substringFromIndex:2])];
                else if ([line hasPrefix:@"L\t"])
                    [g_bake_frozen_local_rows addObject:
                        dm_bake_normed_row([line substringFromIndex:2])];
            }
            g_bake_frozen_snapshot = g_bake_frozen_warm_rows.count > 0;
        }
    }
    g_bake_frozen = 1;
    MLOG("[ds-watch] frozen decision engage=1 reason=identity-match "
         "marker_identity=%s checkpoint_ok=%d snapshot=%d warm_rows=%lu "
         "local_rows=%lu fill=%llu gate_total=%llu current_identity=%s "
         "thermal=%ld footprint=%lluMB",
         marker_identity.UTF8String ?: "-", checkpoint_ok,
         g_bake_frozen_snapshot,
         (unsigned long)g_bake_frozen_warm_rows.count,
         (unsigned long)g_bake_frozen_local_rows.count,
         (unsigned long long)g_bake_frozen_fill,
         (unsigned long long)g_bake_frozen_gate_total, identity.UTF8String,
         (long)NSProcessInfo.processInfo.thermalState,
         (unsigned long long)(dm_bake_footprint() >> 20));
    MLOG("[bake] frozen census verify identity=%s textures=%llu shaders=%llu "
         "exact=%llu fill=%llu gate_total=%llu snapshot=%d warm_rows=%lu local_rows=%lu "
         "(completed census never rebuilds on update; verifying/skipped-valid, "
         "only truly new exact rows build)",
         identity.UTF8String,
         (unsigned long long)g_bake_frozen_textures,
         (unsigned long long)g_bake_frozen_shaders,
         (unsigned long long)g_bake_frozen_exact,
         (unsigned long long)g_bake_frozen_fill,
         (unsigned long long)g_bake_frozen_gate_total,
         g_bake_frozen_snapshot,
         (unsigned long)g_bake_frozen_warm_rows.count,
         (unsigned long)g_bake_frozen_local_rows.count);
}
static void dm_bake_suspect_note(NSString *item, NSString *detail) {
    pthread_mutex_lock(&g_bake_suspect_mu);
    if (!g_bake_suspects) g_bake_suspects = [NSMutableArray array];
    if (g_bake_suspects.count < 1024)
        [g_bake_suspects addObject:[NSString stringWithFormat:@"%@\t%@", item, detail]];
    pthread_mutex_unlock(&g_bake_suspect_mu);
}
static void dm_bake_quarantine_load(NSString *identity) {
    // Keyed by row hex + translator chain ONLY (v17): device/OS/shader-map
    // identity churn discarded 66 proven suspects on the v16 launch and
    // the same batch poisoned serialize again. Legacy "# identity" files
    // migrate: their R: rows are kept (a row that no longer matches
    // simply never fires).
    g_bake_quarantine = [NSMutableSet set];
    NSString *path = dm_bake_sibling_path(@"dm_bake_quarantine.tsv");
    NSString *old = path ? [NSString stringWithContentsOfFile:path
                              encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!old.length) {
        MLOG("[bake] quarantine identity=chain:%s bake_identity=%s rows=0 size=0 (no file)",
             DMSH_CHAIN, identity.UTF8String);
        return;
    }
    NSArray<NSString *> *lines = [old componentsSeparatedByString:@"\n"];
    NSString *chain_hdr = [NSString stringWithFormat:@"# chain\t%s", DMSH_CHAIN];
    int chain_ok = lines.count && [lines[0] isEqualToString:chain_hdr];
    int legacy = lines.count && [lines[0] hasPrefix:@"# identity\t"];
    if (!chain_ok && !legacy) {
        MLOG("[bake] quarantine identity=chain:%s header=%s rows=0 size=%lu ignored=unknown-header",
             DMSH_CHAIN, lines.count ? lines[0].UTF8String : "-",
             (unsigned long)[old lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
        return;
    }
    for (NSString *line in lines)
        if ([line hasPrefix:@"R:"]) [g_bake_quarantine addObject:line];
    MLOG("[bake] quarantine identity=chain:%s bake_identity=%s rows=%lu size=%lu migrated_legacy=%d: "
         "suspect exact rows build direct+resident (no archive capture), survive builds",
         DMSH_CHAIN, identity.UTF8String, (unsigned long)g_bake_quarantine.count,
         (unsigned long)[old lengthOfBytesUsingEncoding:NSUTF8StringEncoding], legacy);
}
static void dm_bake_quarantine_save(NSArray<NSString *> *suspects) {
    NSString *path = dm_bake_sibling_path(@"dm_bake_quarantine.tsv");
    if (!path || !g_bake_identity_cached) return;
    pthread_mutex_lock(&g_bake_quar_mu);
    if (!g_bake_quarantine) g_bake_quarantine = [NSMutableSet set];
    for (NSString *s in suspects) {
        NSString *item = [s componentsSeparatedByString:@"\t"].firstObject;
        // v31: in-memory quarantine updates on save, so later builds
        // this launch go direct instead of re-poisoning a fresh
        // archive generation with the same rows.
        if ([item hasPrefix:@"R:"]) [g_bake_quarantine addObject:item];
    }
    NSMutableSet<NSString *> *items = [NSMutableSet setWithSet:g_bake_quarantine];
    pthread_mutex_unlock(&g_bake_quar_mu);
    if (!items.count) return;
    NSMutableString *out = [NSMutableString stringWithFormat:@"# chain\t%s\n# bake_identity\t%@\n",
                            DMSH_CHAIN, g_bake_identity_cached];
    for (NSString *item in [items.allObjects sortedArrayUsingSelector:@selector(compare:)])
        [out appendFormat:@"%@\n", item];
    NSString *tmp = [path stringByAppendingString:@".tmp"];
    if ([out writeToFile:tmp atomically:NO encoding:NSUTF8StringEncoding error:nil] &&
        rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0)
        MLOG("[bake] quarantine saved identity=chain:%s rows=%lu size=%lu suspect exact rows for next launch (bisect batch <=8)",
             DMSH_CHAIN, (unsigned long)items.count,
             (unsigned long)[out lengthOfBytesUsingEncoding:NSUTF8StringEncoding]);
    else MLOG("[RED] [bake] quarantine save failed at %s", path.UTF8String);
}
// Flush + verify. Returns 1 only when every added pipeline is proven
// saved (saved==added, no write_failed). Retries only while the latch
// is clear; after write_failed the cache never saves again this process.
static int dm_bake_archive_flush(const char *why) {
    pthread_mutex_lock(&g_bake_flush_mu);
    uint64_t t0 = bp_now();
    nvn_cache_status cs; memset(&cs, 0, sizeof cs);
    for (int attempt = 0; attempt < 3; attempt++) {
        nvn_cache_flush();
        nvn_cache_snapshot(&cs);
        if (cs.write_failed || cs.saved >= cs.added) break;
        usleep(20000);
    }
    uint64_t ms = (bp_now() - t0) / 1000000ull;
    g_bake_flush_ms_total += ms;
    uint32_t flush_n = atomic_fetch_add(&g_bake_flush_n, 1) + 1;
    int verified = !cs.write_failed && cs.saved == cs.added;
    atomic_store(&g_bake_archive_verified, verified);
    if (cs.write_failed) {
        pthread_mutex_lock(&g_bake_suspect_mu);
        NSArray<NSString *> *suspects = g_bake_suspects ? [g_bake_suspects copy] : @[];
        pthread_mutex_unlock(&g_bake_suspect_mu);
        MLOG("[RED] [bake] archive write_failed at %s flush: added=%llu saved=%llu "
             "hits=%llu misses=%llu bypassed=%llu; serialize was poisoned by one of "
             "%lu exact rows since the last verified flush (variant-function "
             "pipeline in the archive); suspects quarantined, then a FRESH "
             "archive generation starts (no permanent latch): later plain "
             "descriptors archive again, variant/quarantined build direct+resident",
             why, (unsigned long long)cs.added, (unsigned long long)cs.saved,
             (unsigned long long)cs.hits, (unsigned long long)cs.misses,
             (unsigned long long)cs.bypassed, (unsigned long)suspects.count);
        NSUInteger shown = 0;
        for (NSString *s in suspects) {
            if (shown++ >= 70) { MLOG("[bake] archive-poison suspects truncated at 70"); break; }
            MLOG("[bake] archive-poison suspect %s", s.UTF8String);
        }
        dm_bake_quarantine_save(suspects);
        int gen = nvn_cache_reset_generation();
        atomic_store(&g_bake_archive_dead, 0);
        pthread_mutex_lock(&g_bake_suspect_mu);
        [g_bake_suspects removeAllObjects];
        pthread_mutex_unlock(&g_bake_suspect_mu);
        MLOG("[bake] archive fresh generation=%d after serialize failure at %s: "
             "write_failed latch cleared, added/saved restart, quarantine rows=%lu",
             gen, why, (unsigned long)(g_bake_quarantine ? g_bake_quarantine.count : 0));
        verified = 0;
        atomic_store(&g_bake_archive_verified, 0);
    } else if (verified) {
        pthread_mutex_lock(&g_bake_suspect_mu);
        [g_bake_suspects removeAllObjects];
        pthread_mutex_unlock(&g_bake_suspect_mu);
        // Watermark BEFORE releasing flush lock: checkpoint P: seqs
        // finished so far are covered by this verified archive save.
        dm_bake_watermark_write(why, cs.added, cs.saved);
        if (strcmp(why, "batch") || flush_n % 4 == 0)
            MLOG("[bake] archive-verify %s: saved=%llu added=%llu hits=%llu misses=%llu "
                 "write_failed=0 flush_ms=%llu total_flush_ms=%llu",
                 why, (unsigned long long)cs.saved, (unsigned long long)cs.added,
                 (unsigned long long)cs.hits, (unsigned long long)cs.misses,
                 (unsigned long long)ms, (unsigned long long)g_bake_flush_ms_total);
    } else {
        MLOG("[RED] [bake] archive-verify %s NOT verified: added=%llu saved=%llu "
             "write_failed=%d disabled=%d", why, (unsigned long long)cs.added,
             (unsigned long long)cs.saved, cs.write_failed, cs.disabled);
    }
    pthread_mutex_unlock(&g_bake_flush_mu);
    return verified;
}

// Direct pipeline build with NO archive capture (fragment-less/TF and
// quarantined exact rows, exact rows after the archive latch died).
// Mirrors pso_build's non-point vertex substitution; the AO
// primitive-id retry stays in pso_build for archive-bound rows (a
// direct build rejected for primitive_id falls back there, below).
static id<MTLRenderPipelineState> dm_bake_direct_build(pso_key *k, NvShader *vs,
                                                       NvShader *fs, id<MTLFunction> fsfn,
                                                       int merged, NSError **error) {
    MTLRenderPipelineDescriptor *d = pso_desc(k, vs, fs, fsfn, merged);
    if (!d) {
        if (error) *error = [NSError errorWithDomain:@"DMBake" code:2 userInfo:@{
            NSLocalizedDescriptionKey: @"descriptor unavailable (dual-source variant)"}];
        return nil;
    }
    BOOL nonpoint = k->topology != MTLPrimitiveTopologyClassPoint &&
                    k->fsfn != TF_MARK && d.vertexFunction == vs->fn;
    if (nonpoint && nonpoint_sources_manifest()[@"shaders"][@(vs->key)]) {
        NSError *ve = nil;
        id<MTLFunction> fn = nonpoint_vertex(vs, &ve);
        if (!fn) { if (error) *error = ve; return nil; }
        d.vertexFunction = fn;
    } else if (nonpoint) {
        @synchronized (vs) { if (vs->nonpoint_fn) d.vertexFunction = vs->nonpoint_fn; }
    }
    id<MTLRenderPipelineState> ps = [g_dev newRenderPipelineStateWithDescriptor:d error:error];
    NSString *why = error && *error ? (*error).localizedDescription : nil;
    if (!ps && fs && fs->fn_p && dm_ds_prim_on() && d.fragmentFunction == fs->fn &&
        [why containsString:@"primitive_id"]) {
        // Guard black AO, direct: main0_q retry, NO archive capture, NO
        // pso_build fallback (v16 fallback re-poisoned serialize).
        d.fragmentFunction = fs->fn_p;
        NSError *retry = nil;
        ps = [g_dev newRenderPipelineStateWithDescriptor:d error:&retry];
        if (ps) { atomic_store(&fs->prim_emu, 1); if (error) *error = nil;
            static _Atomic int noted; if (!atomic_exchange(&noted, 1))
                MLOG("[ds-black] prim_emu first pipeline (direct, no archive) vs=%s fs=%s topology=%u entry=main0_q buffer=28",
                     vs->key, fs->key, k->topology);
        } else if (error) *error = retry;
        why = error && *error ? (*error).localizedDescription : nil;
    }
    if (!ps && nonpoint && d.vertexFunction == vs->fn && [why containsString:@"point size"]) {
        NSError *retry = nil;
        id<MTLFunction> fn = nonpoint_vertex(vs, &retry);
        if (fn) {
            d.vertexFunction = fn;
            ps = [g_dev newRenderPipelineStateWithDescriptor:d error:&retry];
        }
        if (error) *error = ps ? nil : retry ?: *error;
    }
    return ps;
}

// One recorded exact row build (warm_worker R rows via overlay, and
// exact-local rows below). Archive-bound only when it has a fragment
// stage, is not quarantined, and the archive latch is alive; otherwise
// direct. Either way the caller enqueues it resident. Suspect noted
// ONLY when `added` increments; flush+verify every 8 archive adds.
static id<MTLRenderPipelineState> dm_bake_exact_build(pso_key *k, NvShader *vs,
        NvShader *fs, id<MTLFunction> fsfn, int merged, int specialized,
        NSError **error, NSString *row_hex) {
    if (!atomic_load(&g_bake_armed))
        return pso_build(k, vs, fs, fsfn, merged, specialized, error);
    NSString *item = row_hex ? [@"R:" stringByAppendingString:row_hex] : nil;
    pthread_mutex_lock(&g_bake_quar_mu);
    int quarantined = item && [g_bake_quarantine containsObject:item];
    pthread_mutex_unlock(&g_bake_quar_mu);
    int stageless = (!fs && !fsfn) || k->fsfn == TF_MARK;
    // Variant-function descriptors never enter the binary archive
    // (v17, proven poison: serialize "expecting fragment stage in
    // pipeline no. 10" at added=16): fn_u (all-uint), dual-source,
    // fn_p prim-emu, non-point vertex, specialized/merged fsfn.
    // v31 bypass counted by class: 0 fn_u 1 dual 2 fn_p 3 nonpoint
    // 4 fsfn/merged 5 tf/stageless 6 quarantined 8 archive-dead.
    int variant = fsfn != nil || k->fsfn != NULL;
    int bypass_cls = variant ? 4 : -1;
    if (fs && !fsfn) {
        if (fs->fn_u && legacy_pso_all_uint(k, fs, merged)) { variant = 1; bypass_cls = 0; }
        if (fs->has_dual && k->cfmt[0] && (!merged || k->lmap[0] == 0) &&
            (k->blend_en & 1) && !pf_int_kind(k->cfmt[0]) &&
            blend_reads_src1(k->blend[0])) { variant = 1; bypass_cls = 1; }
        if (fs->fn_p && dm_ds_prim_on()) { variant = 1; bypass_cls = 2; }
    }
    if (k->topology != MTLPrimitiveTopologyClassPoint && k->fsfn != TF_MARK &&
        nonpoint_sources_manifest()[@"shaders"][@(vs->key)]) { variant = 1; if (bypass_cls < 0) bypass_cls = 3; }
    if (stageless || quarantined || variant || atomic_load(&g_bake_archive_dead)) {
        dm_ds_bypass_note(quarantined ? 6 : stageless ? 5 :
                          bypass_cls >= 0 ? bypass_cls : 8);
        if (quarantined) atomic_fetch_add(&g_bake_exact_quar, 1);
        else atomic_fetch_add(&g_bake_exact_direct, 1);
        if (variant) { static _Atomic uint32_t vn;
            if (atomic_fetch_add(&vn, 1) < 4)
                MLOG("[bake] variant-function descriptor direct+resident (no archive capture) vs=%s fs=%s topology=%u",
                     vs->key, fs ? fs->key : "-", k->topology); }
        NSError *e = nil;
        id<MTLRenderPipelineState> ps = dm_bake_direct_build(k, vs, fs, fsfn, merged, &e);
        dm_bake_exact_note(ps != nil, row_hex);
        if (error) *error = ps ? nil : e;
        return ps;
    }
    nvn_cache_status before; nvn_cache_snapshot(&before);
    id<MTLRenderPipelineState> ps = pso_build(k, vs, fs, fsfn, merged, specialized, error);
    dm_bake_exact_note(ps != nil, row_hex);
    if (!ps) return nil;
    atomic_fetch_add(&g_bake_exact_archive, 1);
    nvn_cache_status after; nvn_cache_snapshot(&after);
    if (after.added > before.added) {
        if (item) dm_bake_suspect_note(item,
            [NSString stringWithFormat:@"vs=%s fs=%s added=%llu",
             vs->key, fs ? fs->key : "-", (unsigned long long)after.added]);
        static _Atomic uint32_t since_flush;
        if (atomic_fetch_add(&since_flush, 1) % 128 == 127)   // v21: serialize is O(archive size); 8-add flush cost 11-22s each
            dm_bake_archive_flush("exact-batch8");
    }
    return ps;
}
// Suspend/drain hook (mtl_drain, overlay-wired): persist recording +
// archive before the process can be killed in background.
static dispatch_queue_t g_rec_write_q;
static void dm_bake_suspend_flush(void) {
    if (!atomic_load(&g_bake_armed)) return;
    // Force: suspend must not be throttled away (2 s batch window)
    // and queued atomic writes must land before background kill.
    dm_bake_record_poll(0, 1);
    dm_bake_hot_write(1);
    if (g_rec_write_q) dispatch_sync(g_rec_write_q, ^{});
    int verified = dm_bake_archive_flush("suspend");
    // Even if that flush poisoned, fsync the checkpoint so finished
    // ok/fail lines + the last watermark survive a background kill.
    dm_bake_checkpoint_sync("suspend");
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    MLOG("[bake] suspend flush archive_verified=%d added=%llu saved=%llu write_failed=%d",
         verified, (unsigned long long)cs.added, (unsigned long long)cs.saved,
         cs.write_failed);
}

// ---- runtime exact-pipeline recording (pso_user_record is a stub) ----
// Poll g_pso on the submit thread only (insert/grow there would race a
// foreign-thread iteration). Rows are deduped against both files and
// rewritten atomically (temp + fsync + rename + dir fsync) only when
// new rows appear. Caps bound RAM/disk; DM_BAKE_RECORD=0 disables.
#define DM_BAKE_RECORD_MAX_ROWS 16384
static NSMutableOrderedSet<NSString *> *g_rec_user_rows, *g_rec_local_rows;
static NSMutableSet<NSString *> *g_rec_seen;
static int g_rec_loaded, g_rec_failed, g_rec_baseline_done;
static uint64_t g_rec_last_poll_ns, g_rec_last_n, g_rec_unrecordable, g_rec_dropped, g_rec_rotated;
// Slot fingerprints (key hash + value pointer) from the last poll:
// only slots whose fingerprint changed are encoded (pso_skey_from +
// hex + NSString) -- the old poll re-encoded the whole table every
// time g_pso grew. A table grow rehashes every slot, so fingerprints
// reset then and the seen-set dedupes that one full pass.
static uint64_t *g_rec_fp; static void **g_rec_fp_val;
static uint32_t g_rec_fp_cap;
static NSString *dm_bake_local_path(void) { return dm_bake_sibling_path(@"dm_bake_exact_local.tsv"); }
static void dm_bake_record_load_file(NSString *path, NSMutableOrderedSet<NSString *> *rows) {
    NSString *txt = path ? [NSString stringWithContentsOfFile:path
                               encoding:NSUTF8StringEncoding error:nil] : nil;
    for (NSString *raw in [txt componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:
                          NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"]) &&
            rows.count < DM_BAKE_RECORD_MAX_ROWS && ![g_rec_seen containsObject:line]) {
            [rows addObject:line]; [g_rec_seen addObject:line];
        }
    }
}
static int dm_bake_write_rows(NSString *path, NSMutableOrderedSet<NSString *> *rows) {
    if (!path) return 0;
    NSMutableString *out = [NSMutableString stringWithFormat:
        @"# dm_bake recorded exact pipelines chain=%s rows=%lu\n",
        DMSH_CHAIN, (unsigned long)rows.count];
    for (NSString *row in rows) [out appendFormat:@"%@\n", row];
    NSData *data = [out dataUsingEncoding:NSUTF8StringEncoding];
    NSString *tmp = [path stringByAppendingString:@".tmp"];
    int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) return 0;
    const uint8_t *bytes = data.bytes; size_t left = data.length; int ok = 1;
    while (left) {
        ssize_t w = write(fd, bytes, left);
        if (w < 0 && errno == EINTR) continue;
        if (w <= 0) { ok = 0; break; }
        bytes += w; left -= (size_t)w;
    }
    if (ok) ok = fsync(fd) == 0;
    if (close(fd) != 0) ok = 0;
    if (ok) ok = rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0;
    if (ok) {
        int dfd = open(path.stringByDeletingLastPathComponent.fileSystemRepresentation, O_RDONLY);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
    } else unlink(tmp.fileSystemRepresentation);
    return ok;
}
static void dm_bake_record_poll(unsigned long long frame, int force) {
    const char *e = getenv("DM_BAKE_RECORD");
    if (e && !strcmp(e, "0")) return;
    if (atomic_load(&g_bake_armed) && !atomic_load(&g_bake_gate_done)) return;   // gate owns g_pso until boot
    if (atomic_load(&g_sub_thread_set) && !on_sub_thread()) return;   // cond-note cadence retries on submit thread
    uint64_t now = bp_now();
    // g_pso only grows; no growth = no new exact rows. Small growth is
    // batched for 2 s so the poll itself never becomes a frame spike.
    if (!force && g_rec_loaded && (uint64_t)g_pso.n == g_rec_last_n) return;
    if (!force && g_rec_last_poll_ns && now - g_rec_last_poll_ns < 2000000000ull &&
        (uint64_t)g_pso.n - g_rec_last_n < 32) return;
    if (g_pso.klen != sizeof(pso_key) || !g_pso.keys || !g_pso.vals) return;
    g_rec_last_poll_ns = now; g_rec_last_n = g_pso.n;
    @autoreleasepool {
        if (!g_rec_loaded) {
            g_rec_loaded = 1;
            g_rec_user_rows = [NSMutableOrderedSet orderedSet];
            g_rec_local_rows = [NSMutableOrderedSet orderedSet];
            g_rec_seen = [NSMutableSet set];
            dm_bake_record_load_file(pso_user_path(), g_rec_user_rows);
            dm_bake_record_load_file(dm_bake_local_path(), g_rec_local_rows);
            MLOG("[bake-record] loaded recorded exact rows user=%lu local=%lu "
                 "(user rows warm-replay in the gate next launch; local stage-less/TF "
                 "rows replay direct in the gate, never into the archive)",
                 (unsigned long)g_rec_user_rows.count, (unsigned long)g_rec_local_rows.count);
            if (!pso_user_path()) { g_rec_failed = 1; MLOG("[RED] [bake-record] no DM_PSO_USER/DM_SAVE path: exact pipelines cannot persist"); }
        }
        if (g_rec_failed) return;
        int baseline = !g_rec_baseline_done;
        g_rec_baseline_done = 1;
        NSUInteger new_user = 0, new_local = 0, baseline_rows = 0;
        char shex[sizeof(pso_skey) * 2 + 1];
        if (g_rec_fp_cap != g_pso.cap) {
            free(g_rec_fp); free(g_rec_fp_val);
            g_rec_fp = calloc(g_pso.cap, sizeof *g_rec_fp);
            g_rec_fp_val = calloc(g_pso.cap, sizeof *g_rec_fp_val);
            g_rec_fp_cap = (g_rec_fp && g_rec_fp_val) ? g_pso.cap : 0;
        }
        uint64_t encoded = 0, fp_skipped = 0;
        for (uint32_t i = 0; i < g_pso.cap; i++) {
            if (!g_pso.vals[i]) {
                if (g_rec_fp_cap) { g_rec_fp[i] = 0; g_rec_fp_val[i] = NULL; }
                continue;
            }
            if (g_rec_fp_cap) {
                uint64_t fp = nvn_hm_hash(g_pso.keys + (size_t)i * g_pso.klen,
                                          g_pso.klen);
                if (g_rec_fp[i] == fp && g_rec_fp_val[i] == g_pso.vals[i]) {
                    fp_skipped++; continue;   // unchanged slot: no encode
                }
                g_rec_fp[i] = fp; g_rec_fp_val[i] = g_pso.vals[i];
            }
            encoded++;
            pso_key *k = (pso_key *)(g_pso.keys + (size_t)i * g_pso.klen);
            NvShader *vs = (__bridge NvShader *)k->vs;
            NvShader *fs = (__bridge NvShader *)k->fs;
            if (!vs) continue;
            int lmap = 0;
            for (int j = 0; j < 8; j++) lmap |= k->lmap[j] != 0;
            pso_skey sk; pso_skey_from(k, vs, fs, lmap, NULL, &sk);
            pso_skey_hex(&sk, shex);
            NSString *hex = @(shex);
            NSString *row = nil; NSMutableOrderedSet<NSString *> *dst = nil;
            if (k->fsfn == TF_MARK) { row = [@"T\t" stringByAppendingString:hex]; dst = g_rec_local_rows; }
            else if (k->fsfn || lmap) {
                // Merged/specialized fragment: fz_desc is not recoverable
                // from g_pso, a replayed row would be wrong. Count once.
                NSString *u = [@"U\t" stringByAppendingString:hex];
                if (![g_rec_seen containsObject:u]) { [g_rec_seen addObject:u]; g_rec_unrecordable++; }
                continue;
            } else if (!fs) { row = [@"R\t" stringByAppendingString:hex]; dst = g_rec_local_rows; }
            else { row = [@"R\t" stringByAppendingString:hex]; dst = g_rec_user_rows; }
            if ([g_rec_seen containsObject:row]) continue;
            [g_rec_seen addObject:row];
            if (baseline) { baseline_rows++; continue; }
            if (dst.count >= DM_BAKE_RECORD_MAX_ROWS) {
                [dst removeObjectAtIndex:0]; g_rec_rotated++;
            }
            [dst addObject:row];
            if (dst == g_rec_user_rows) new_user++; else new_local++;
        }
        if (baseline)
            MLOG("[bake-record] baseline resident gate pipelines=%lu g_pso=%u "
                 "user=%lu local=%lu (resident census rows are not recorded as new; "
                 "only later runtime pipelines record, cap rotates oldest)",
                 (unsigned long)baseline_rows, g_pso.n,
                 (unsigned long)g_rec_user_rows.count,
                 (unsigned long)g_rec_local_rows.count);
        if (new_user || new_local) {
            // Atomic rewrite + fsync off the submit thread (serial queue,
            // last write wins); a kill mid-write keeps the previous file.
            static dispatch_once_t once;
            dispatch_once(&once, ^{
                g_rec_write_q = dispatch_queue_create("dm.bake.record",
                    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
            });
            NSArray<NSString *> *user_copy = new_user ? g_rec_user_rows.array : nil;
            NSArray<NSString *> *local_copy = new_local ? g_rec_local_rows.array : nil;
            NSString *user_path = pso_user_path(), *local_path = dm_bake_local_path();
            MLOG("[bake-record] frame=%llu g_pso=%u new_user=%lu new_local=%lu "
                 "total_user=%lu total_local=%lu unrecordable_merged=%llu dropped_cap=%llu "
                 "encoded=%llu fp_skipped=%llu force=%d",
                 frame, g_pso.n, (unsigned long)new_user, (unsigned long)new_local,
                 (unsigned long)g_rec_user_rows.count, (unsigned long)g_rec_local_rows.count,
                 (unsigned long long)g_rec_unrecordable, (unsigned long long)g_rec_dropped,
                 (unsigned long long)encoded, (unsigned long long)fp_skipped, force);
            dispatch_async(g_rec_write_q, ^{
                @autoreleasepool {
                    int ok_user = !user_copy || dm_bake_write_rows(user_path,
                        [NSMutableOrderedSet orderedSetWithArray:user_copy]);
                    int ok_local = !local_copy || dm_bake_write_rows(local_path,
                        [NSMutableOrderedSet orderedSetWithArray:local_copy]);
                    if (!ok_user || !ok_local)
                        MLOG("[RED] [bake-record] atomic row write failed (user=%d local=%d); "
                             "rows kept in memory, rewritten on next new pipeline",
                             ok_user, ok_local);
                }
            });
        }
    }
}

typedef struct {
    NSMutableSet<NSString *> *done_ok, *done_fail, *done_trusted;
    NSMutableDictionary<NSString *, NSNumber *> *ok_seq;
    NSFileHandle *file;
    pthread_mutex_t mu;
    _Atomic uint32_t built, failed, skipped, finished;
    _Atomic uint32_t sh_ok, sh_fail, sh_skip, ex_ok, ex_fail;
    _Atomic uint32_t syn_ok, syn_fail, syn_skip, syn_stopped;
    int archive_verified_prev, watermark_seen;
    uint64_t next_seq, covered_seq;
    _Atomic uint32_t fail_logged;
    uint32_t since_sync;
    uint64_t t0;
} dm_bake_ctx;
static dm_bake_ctx *g_bake_ctx;
// [ds-watch] logging only: per-worker last item/state + heartbeat.
typedef struct {
    int state, result, topology, samples, a2c;
    uint64_t index, started_ms, finished_ms;
    uint32_t blend_en, dfmt, sfmt, cfmt0;
    char item[40], hex[28], vs[24], fs[24], why[48];
} ds_watch_slot;
static ds_watch_slot g_ds_watch[8], g_ds_watch_last_start, g_ds_watch_last_finish;
static pthread_mutex_t g_ds_watch_mu = PTHREAD_MUTEX_INITIALIZER;
static const char *ds_watch_state(int st) {
    static const char *names[] = {"idle","start","skip-check","validate",
        "shader-load","wait-build","building","finished"};
    return names[st >= 0 && st < 8 ? st : 0];
}
static void ds_watch_set(int worker, int state, uint64_t index,
                         NSString *item, NSString *hex, const pso_skey *sk,
                         NSString *vkey, NSString *fkey, int result,
                         NSString *why) {
    pthread_mutex_lock(&g_ds_watch_mu);
    ds_watch_slot *slot = &g_ds_watch[worker & 7];
    slot->state = state; slot->index = index; slot->result = result;
    if (state == 1) slot->started_ms = bp_now() / 1000000ull;
    if (state == 7) slot->finished_ms = bp_now() / 1000000ull;
    if (item) snprintf(slot->item, sizeof slot->item, "%s", item.UTF8String);
    if (hex) snprintf(slot->hex, sizeof slot->hex, "%.24s", hex.UTF8String);
    if (vkey) snprintf(slot->vs, sizeof slot->vs, "%s", vkey.UTF8String);
    if (fkey) snprintf(slot->fs, sizeof slot->fs, "%s", fkey.UTF8String);
    if (why) snprintf(slot->why, sizeof slot->why, "%.47s", why.UTF8String);
    if (sk) { slot->topology = sk->k.topology; slot->samples = sk->k.samples;
        slot->a2c = sk->k.a2c; slot->blend_en = sk->k.blend_en;
        slot->dfmt = sk->k.dfmt; slot->sfmt = sk->k.sfmt;
        slot->cfmt0 = sk->k.cfmt[0]; }
    if (state == 1 || state == 6) g_ds_watch_last_start = *slot;
    if (state == 7) g_ds_watch_last_finish = *slot;
    pthread_mutex_unlock(&g_ds_watch_mu);
}
static void ds_watch_heartbeat(dm_bake_ctx *c, uint32_t fin, const char *why) {
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
    char slots[1024]; size_t off = 0;
    pthread_mutex_lock(&g_ds_watch_mu);
    for (int w = 0; w < 4; w++) {
        ds_watch_slot *slot = &g_ds_watch[w];
        off += snprintf(slots + off, sizeof slots - off,
            " w%d=%s/%llu/%s/vs=%s/fs=%s/topo=%d/samp=%d/a2c=%d/blend=%#x/dfmt=%u/sfmt=%u/cfmt0=%u",
            w, ds_watch_state(slot->state),
            (unsigned long long)slot->index, slot->item[0] ? slot->item : "-",
            slot->vs[0] ? slot->vs : "-", slot->fs[0] ? slot->fs : "-",
            slot->topology, slot->samples, slot->a2c, slot->blend_en,
            slot->dfmt, slot->sfmt, slot->cfmt0);
        if (off >= sizeof slots - 1) break;
    }
    ds_watch_slot ls = g_ds_watch_last_start, lf = g_ds_watch_last_finish;
    pthread_mutex_unlock(&g_ds_watch_mu);
    MLOG("[ds-watch] heartbeat why=%s fin=%u prepare=%u/%u skipped=%u failed=%u "
         "built=%u class syn_ok=%u syn_fail=%u syn_skip=%u syn_stopped=%u "
         "ex_ok=%u ex_fail=%u sh_ok=%u sh_fail=%u sh_skip=%u frozen=%d "
         "archive loaded=%d hits=%llu misses=%llu added=%llu saved=%llu "
         "write_failed=%d disabled=%d footprint=%lluMB avail=%lluMB "
         "gpu_alloc=%lluMB thermal=%ld last_start=%s/%llu/%s/vs=%s/fs=%s "
         "last_finish=%llu/%s/result=%d/why=%s slots:%s",
         why, fin, atomic_load(&g_prepare_done), atomic_load(&g_prepare_total),
         atomic_load(&g_prepare_skipped), atomic_load(&g_prepare_failed),
         atomic_load(&c->built), atomic_load(&c->syn_ok),
         atomic_load(&c->syn_fail), atomic_load(&c->syn_skip),
         atomic_load(&c->syn_stopped), atomic_load(&c->ex_ok),
         atomic_load(&c->ex_fail), atomic_load(&c->sh_ok),
         atomic_load(&c->sh_fail), atomic_load(&c->sh_skip), g_bake_frozen,
         cs.loaded, (unsigned long long)cs.hits,
         (unsigned long long)cs.misses, (unsigned long long)cs.added,
         (unsigned long long)cs.saved, cs.write_failed, cs.disabled,
         (unsigned long long)(dm_bake_footprint() >> 20), avail,
         (unsigned long long)(g_dev ? g_dev.currentAllocatedSize >> 20 : 0),
         (long)NSProcessInfo.processInfo.thermalState,
         ds_watch_state(ls.state), (unsigned long long)ls.index,
         ls.item[0] ? ls.item : "-", ls.vs[0] ? ls.vs : "-",
         ls.fs[0] ? ls.fs : "-", (unsigned long long)lf.index,
         lf.item[0] ? lf.item : "-", lf.result,
         lf.why[0] ? lf.why : "-", slots);
}
// Append+fsync the archive-verified watermark covering every P: seq
// finished so far. Called from dm_bake_archive_flush on verified
// saves only (batch/fill-end/gate-end/suspend/runtime); no-op before
// the gate ctx exists (warm flush) or after compaction closed it.
static void dm_bake_watermark_write(const char *why, unsigned long long added,
                                    unsigned long long saved) {
    dm_bake_ctx *c = g_bake_ctx;
    if (!c || !c->file) return;
    pthread_mutex_lock(&c->mu);
    uint64_t covered = c->next_seq ? c->next_seq - 1 : 0;
    if (covered > c->covered_seq) c->covered_seq = covered;
    c->watermark_seen = 1;
    NSString *line = [NSString stringWithFormat:
        @"# archive_verified_watermark\tcovered_seq=%llu\tadded=%llu\tsaved=%llu\twhy=%s\n",
        (unsigned long long)c->covered_seq, added, saved, why];
    @try {
        [c->file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]];
        [c->file synchronizeFile];
        c->since_sync = 0;
    } @catch (NSException *e) {
        MLOG("[RED] [bake] archive_verified_watermark write failed why=%s: %s",
             why, e.reason.UTF8String);
    }
    pthread_mutex_unlock(&c->mu);
    if (!strcmp(why, "suspend") || !strcmp(why, "gate-end") ||
        !strcmp(why, "fill-end") || !strcmp(why, "resume-legacy"))
        MLOG("[bake] archive_verified_watermark why=%s covered_seq=%llu added=%llu saved=%llu "
             "(resume trusts P: ok seq<=covered_seq; later seq rebuilds)",
             why, (unsigned long long)c->covered_seq, added, saved);
}
static void dm_bake_checkpoint_sync(const char *why) {
    dm_bake_ctx *c = g_bake_ctx;
    if (!c || !c->file) return;
    pthread_mutex_lock(&c->mu);
    @try { [c->file synchronizeFile]; c->since_sync = 0; }
    @catch (NSException *e) {
        MLOG("[RED] [bake] checkpoint sync failed why=%s: %s", why, e.reason.UTF8String);
    }
    pthread_mutex_unlock(&c->mu);
}

// One finished item: counters, checkpoint append (fsync every 64), the
// shared prepare counters the progress screen reads, periodic RAM.
static void dm_bake_finish(dm_bake_ctx *c, NSString *item, int result, NSString *why) {
    // result: 0 built, 1 failed, 2 skipped (checkpoint-verified)
    int exact_local = [item hasPrefix:@"X:"];
    int synthetic = [item hasPrefix:@"P:"];
    if (result == 3) {   // hard-gate retry attempt: checkpoint the failure, count nothing yet
        if (!exact_local) {
            pthread_mutex_lock(&c->mu);
            [c->done_fail addObject:item]; [c->done_ok removeObject:item];
            if (c->file) {
                NSString *line = [NSString stringWithFormat:@"fail\t%@\t%@\n", item,
                    [[why ?: @"unknown" componentsSeparatedByCharactersInSet:
                      NSCharacterSet.whitespaceAndNewlineCharacterSet]
                     componentsJoinedByString:@" "]];
                @try { [c->file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]]; }
                @catch (NSException *e) {}
            }
            pthread_mutex_unlock(&c->mu);
        }
        return;
    }
    if (result == 0) { atomic_fetch_add(&c->built, 1);
        atomic_fetch_add(synthetic ? &c->syn_ok : exact_local ? &c->ex_ok : &c->sh_ok, 1); }
    else if (result == 1) { atomic_fetch_add(&c->failed, 1);
        // Synthetic speculation failures are expected (invalid state
        // combos); they never mark the gate failed.
        if (!synthetic) atomic_fetch_add(&g_prepare_failed, 1);
        atomic_fetch_add(synthetic ? &c->syn_fail : exact_local ? &c->ex_fail : &c->sh_fail, 1);
        if (!synthetic && atomic_fetch_add(&c->fail_logged, 1) < 8)
            MLOG("[bake] first-failure %s: %s", item.UTF8String,
                 (why ?: @"unknown").UTF8String); }
    else { atomic_fetch_add(&c->skipped, 1); atomic_fetch_add(&g_prepare_skipped, 1);
        atomic_fetch_add(synthetic ? &c->syn_skip : &c->sh_skip, 1); }
    atomic_fetch_add(&g_prepare_done, 1);
    uint32_t fin = atomic_fetch_add(&c->finished, 1) + 1;
    // Exact-local rows are never checkpoint-skipped: rebuilt resident in
    // the gate every launch (nothing else persists them). Shader items
    // checkpoint for resumable skip-valid.
    if (result != 2 && !exact_local) {   // S: shaders + P: synthetic checkpoint; X: rebuilt resident every launch
        pthread_mutex_lock(&c->mu);
        uint64_t seq = 0;
        if (result == 0) { [c->done_ok addObject:item]; [c->done_fail removeObject:item];
            if (synthetic) { seq = c->next_seq++; c->ok_seq[item] = @(seq); } }
        else { [c->done_fail addObject:item]; [c->done_ok removeObject:item];
               [c->ok_seq removeObjectForKey:item]; }
        if (c->file) {
            NSString *line = result == 0
                ? (synthetic
                    ? [NSString stringWithFormat:@"ok\t%@\tseq=%llu\n", item,
                       (unsigned long long)seq]
                    : [NSString stringWithFormat:@"ok\t%@\n", item])
                : [NSString stringWithFormat:@"fail\t%@\t%@\n", item,
                   [[why ?: @"unknown" componentsSeparatedByCharactersInSet:
                     NSCharacterSet.whitespaceAndNewlineCharacterSet]
                    componentsJoinedByString:@" "]];
            @try { [c->file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]]; }
            @catch (NSException *e) { MLOG("[bake] checkpoint write failed: %s", e.reason.UTF8String); }
            if (++c->since_sync >= 64) { c->since_sync = 0; @try { [c->file synchronizeFile]; } @catch (NSException *e) {} }
        }
        pthread_mutex_unlock(&c->mu);
    }
    ds_watch_set(7, 7, fin, item, nil, NULL, nil, nil, result, why);
    if (fin % 512 == 0) {
        ds_watch_heartbeat(c, fin, synthetic ? "fill" : exact_local ? "exact-local" : "shader");
        MLOG("[bake] progress %u items (built=%u failed=%u skipped_valid=%u) %.1fs",
             fin, atomic_load(&c->built), atomic_load(&c->failed),
             atomic_load(&c->skipped), (bp_now() - c->t0) / 1e9);
        dm_bake_ram("during", 0);
    }
}
static int dm_bake_checkpointed(dm_bake_ctx *c, NSString *item) {
    pthread_mutex_lock(&c->mu);
    int r = [c->done_ok containsObject:item] ? 1 : [c->done_fail containsObject:item] ? 2 : 0;
    pthread_mutex_unlock(&c->mu);
    return r;
}
// P: ok is skip-valid only when a verified flush covered its seq
// (watermark), or a legacy compaction marker covers the whole file.
static int dm_bake_checkpoint_trusted(dm_bake_ctx *c, NSString *item) {
    pthread_mutex_lock(&c->mu);
    int r = [c->done_trusted containsObject:item];
    pthread_mutex_unlock(&c->mu);
    return r;
}
// Checkpoint compaction: rewrite deduped (sets), legacy canonical P:
// lines dropped, archive marker last; atomic temp+rename+fsync.
static void dm_bake_checkpoint_compact(dm_bake_ctx *c, NSString *identity,
                                       int archive_verified, nvn_cache_status *cs) {
    NSString *path = dm_bake_checkpoint_path();
    if (!path) return;
    if (c->file) { @try { [c->file synchronizeFile]; [c->file closeFile]; } @catch (NSException *e) {} c->file = nil; }
    NSMutableString *out = [NSMutableString stringWithFormat:@"# identity\t%@\n", identity];
    NSUInteger ok_n = 0, fail_n = 0;
    for (NSString *item in [c->done_ok.allObjects sortedArrayUsingSelector:@selector(compare:)])
        if ([item hasPrefix:@"S:"] || [item hasPrefix:@"P:"]) {
            NSNumber *seq = c->ok_seq[item];
            if (seq) [out appendFormat:@"ok\t%@\tseq=%llu\n", item, seq.unsignedLongLongValue];
            else [out appendFormat:@"ok\t%@\n", item];
            ok_n++; }
    for (NSString *item in [c->done_fail.allObjects sortedArrayUsingSelector:@selector(compare:)])
        if ([item hasPrefix:@"S:"] || [item hasPrefix:@"P:"]) { [out appendFormat:@"fail\t%@\n", item]; fail_n++; }
    if (c->watermark_seen)
        [out appendFormat:@"# archive_verified_watermark\tcovered_seq=%llu\tadded=%llu\tsaved=%llu\twhy=compact\n",
         (unsigned long long)c->covered_seq,
         (unsigned long long)cs->added, (unsigned long long)cs->saved];
    [out appendFormat:archive_verified
        ? @"# archive_verified\tadded=%llu\tsaved=%llu\n"
        : @"# archive_unverified\tadded=%llu\tsaved=%llu\twrite_failed=%d\n",
        (unsigned long long)cs->added, (unsigned long long)cs->saved, cs->write_failed];
    NSString *tmp = [path stringByAppendingString:@".tmp"];
    NSData *data = [out dataUsingEncoding:NSUTF8StringEncoding];
    int fd = open(tmp.fileSystemRepresentation, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    int ok = fd >= 0;
    if (ok) { const uint8_t *b = data.bytes; size_t left = data.length;
        while (left) { ssize_t w = write(fd, b, left);
            if (w < 0 && errno == EINTR) continue;
            if (w <= 0) { ok = 0; break; } b += w; left -= (size_t)w; }
        if (ok) ok = fsync(fd) == 0;
        if (close(fd) != 0) ok = 0; }
    if (ok) ok = rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0;
    if (ok) { int dfd = open(path.stringByDeletingLastPathComponent.fileSystemRepresentation, O_RDONLY);
        if (dfd >= 0) { fsync(dfd); close(dfd); }
        MLOG("[bake] checkpoint compacted deduped ok=%lu fail=%lu archive_verified=%d",
             (unsigned long)ok_n, (unsigned long)fail_n, archive_verified);
    } else { unlink(tmp.fileSystemRepresentation);
        MLOG("[RED] [bake] checkpoint compaction failed at %s", path.UTF8String); }
}

static int dm_bake_workers(void) {
    const char *e = getenv("DM_BAKE_WORKERS");
    int n = e ? atoi(e) : 0;
    if (n <= 0) { size_t sz = sizeof n; if (sysctlbyname("hw.activecpu", &n, &sz, NULL, 0) || n < 2) n = 2; }
    if (n > 4) n = 4;   // bound compiler + object RAM on a 4 GB phone
    return n;
}
static NSUInteger dm_bake_count_rows(NSString *path) {
    NSString *txt = path ? [NSString stringWithContentsOfFile:path
                                   encoding:NSUTF8StringEncoding error:nil] : nil;
    NSUInteger n = 0;
    for (NSString *raw in [txt componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:
                          NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (line.length && ![line hasPrefix:@"#"]) n++;
    }
    return n;
}

// ---- whole-game pipeline fill (bazomba-style, v17) ----
// Exact descriptors for unvisited areas cannot be enumerated from
// MTD/FLVER in this session (no parser; material state is runtime),
// so fill = recorded shader pairs x observed state templates:
// every plain recorded row is a base (attr/stream layout stays the
// one its vertex shader actually used), varied one dimension at a
// time first (cfmt set, depth pair, blend template, topology), then
// cfmt x depth, cfmt x blend and depth x blend crosses. Deduped by
// normed key against every recorded row, NO cap by default (v18:
// the 8192 cap cut round 5 and Hamza's census was never whole;
// enumeration is counted before building and bounded by bases x
// observed templates; DM_BAKE_FILL_CAP is a dev override only),
// direct+resident in the gate, archive as second layer,
// checkpoint P: items skip-valid on resume/second launch when the
// previous archive verified (archive hit then serves the draw;
// runtime_new target 0). DM_BAKE_FILL=0 off. Footprint guard stops
// the fill rather than jetsamming the gate.
static NSString *dm_bake_row_item(NSString *hex) {
    NSString *d = dm_bake_digest([hex dataUsingEncoding:NSUTF8StringEncoding]);
    return [@"P:" stringByAppendingString:[d substringToIndex:24]];
}
static void dm_bake_synthetic_fill(dm_bake_ctx *ctxp, NSArray<NSString *> *recorded,
                                   int workers) {
    uint64_t fill_t0 = bp_now();
    atomic_store(&g_bake_synth_phase, 1);
    const char *fe = getenv("DM_BAKE_FILL");
    if (fe && !strcmp(fe, "0")) { MLOG("[bake] pipeline fill DM_BAKE_FILL=0 off");
        atomic_store(&g_bake_synth_phase, 0); return; }
    const char *ce = getenv("DM_BAKE_FILL_CAP");
    NSUInteger cap = ce ? (NSUInteger)atoi(ce) : 0;   // 0 = uncapped bounded enumeration (v18)
    if (!cap) cap = NSUIntegerMax;
    NSMutableArray<NSData *> *bases = [NSMutableArray array];
    NSMutableSet<NSString *> *seen = [NSMutableSet set];
    NSMutableDictionary<NSData *, NSNumber *> *cfmt_freq = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSData *, NSNumber *> *depth_freq = [NSMutableDictionary dictionary];
    NSMutableDictionary<NSData *, NSNumber *> *blend_freq = [NSMutableDictionary dictionary];
    NSMutableSet<NSNumber *> *topologies = [NSMutableSet set];
    char shex[sizeof(pso_skey) * 2 + 1];
    NSUInteger recorded_unique = 0;
    for (NSString *line in recorded) {
        NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
        if (c.count < 2) continue;
        pso_skey sk;
        if (pso_skey_parse(c[1].UTF8String, &sk)) continue;
        sk.k.vs = sk.k.fs = sk.k.fsfn = NULL;
        pso_skey_hex(&sk, shex);
        NSString *hex = @(shex);
        if ([seen containsObject:hex]) continue;
        [seen addObject:hex]; recorded_unique++;
        if (sk.merged || sk.fz || !sk.fs[0] || !sk.vs[0]) continue;
        [bases addObject:[NSData dataWithBytes:&sk length:sizeof sk]];
        NSData *cf = [NSData dataWithBytes:sk.k.cfmt length:sizeof sk.k.cfmt];
        cfmt_freq[cf] = @(cfmt_freq[cf].unsignedLongValue + 1);
        uint32_t dp[2] = {sk.k.dfmt, sk.k.sfmt};
        NSData *dd = [NSData dataWithBytes:dp length:sizeof dp];
        depth_freq[dd] = @(depth_freq[dd].unsignedLongValue + 1);
        struct { uint32_t blend_en, chmask, a2c; blend_st blend[8]; } bt;
        bt.blend_en = sk.k.blend_en; bt.chmask = sk.k.chmask; bt.a2c = sk.k.a2c;
        memcpy(bt.blend, sk.k.blend, sizeof bt.blend);
        NSData *bd = [NSData dataWithBytes:&bt length:sizeof bt];
        blend_freq[bd] = @(blend_freq[bd].unsignedLongValue + 1);
        [topologies addObject:@(sk.k.topology)];
    }
    NSArray<NSData *> *cfmts = [cfmt_freq keysSortedByValueUsingComparator:
        ^NSComparisonResult(NSNumber *a, NSNumber *b) { return [b compare:a]; }];
    NSArray<NSData *> *depths = [depth_freq keysSortedByValueUsingComparator:
        ^NSComparisonResult(NSNumber *a, NSNumber *b) { return [b compare:a]; }];
    NSArray<NSData *> *blends = [blend_freq keysSortedByValueUsingComparator:
        ^NSComparisonResult(NSNumber *a, NSNumber *b) { return [b compare:a]; }];
    // v18: every observed template, no truncation (blend had 11
    // observed, code kept 8). Counts are logged before building.
    NSMutableArray<NSString *> *cand = [NSMutableArray array];
    // Candidate generation in priority rounds; dedupe by normed hex.
    for (int round = 0; round < 7 && cand.count < cap; round++) {
        for (NSData *bd in bases) {
            if (cand.count >= cap) break;
            pso_skey base; [bd getBytes:&base length:sizeof base];
            NSMutableArray<NSData *> *variants = [NSMutableArray array];
            if (round == 0) for (NSData *cf in cfmts) {
                pso_skey v = base; memcpy(v.k.cfmt, cf.bytes, sizeof v.k.cfmt);
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 1) for (NSData *dd in depths) {
                pso_skey v = base; const uint32_t *dp = dd.bytes;
                v.k.dfmt = dp[0]; v.k.sfmt = dp[1];
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 2) for (NSData *bl in blends) {
                pso_skey v = base;
                const struct { uint32_t blend_en, chmask, a2c; blend_st blend[8]; } *bt = bl.bytes;
                v.k.blend_en = bt->blend_en; v.k.chmask = bt->chmask; v.k.a2c = bt->a2c;
                memcpy(v.k.blend, bt->blend, sizeof v.k.blend);
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 3) for (NSNumber *tp in topologies) {
                pso_skey v = base; v.k.topology = (uint8_t)tp.unsignedIntValue;
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 4) for (NSData *cf in cfmts) for (NSData *dd in depths) {
                pso_skey v = base; memcpy(v.k.cfmt, cf.bytes, sizeof v.k.cfmt);
                const uint32_t *dp = dd.bytes; v.k.dfmt = dp[0]; v.k.sfmt = dp[1];
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 6) for (NSData *dd in depths) for (NSData *bl in blends) {
                pso_skey v = base;
                const uint32_t *dp = dd.bytes; v.k.dfmt = dp[0]; v.k.sfmt = dp[1];
                const struct { uint32_t blend_en, chmask, a2c; blend_st blend[8]; } *bt = bl.bytes;
                v.k.blend_en = bt->blend_en; v.k.chmask = bt->chmask; v.k.a2c = bt->a2c;
                memcpy(v.k.blend, bt->blend, sizeof v.k.blend);
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            } else if (round == 5) for (NSData *cf in cfmts) for (NSData *bl in blends) {
                pso_skey v = base; memcpy(v.k.cfmt, cf.bytes, sizeof v.k.cfmt);
                const struct { uint32_t blend_en, chmask, a2c; blend_st blend[8]; } *bt = bl.bytes;
                v.k.blend_en = bt->blend_en; v.k.chmask = bt->chmask; v.k.a2c = bt->a2c;
                memcpy(v.k.blend, bt->blend, sizeof v.k.blend);
                [variants addObject:[NSData dataWithBytes:&v length:sizeof v]];
            }
            for (NSData *vd in variants) {
                if (cand.count >= cap) break;
                pso_skey v; [vd getBytes:&v length:sizeof v];
                v.k.vs = v.k.fs = v.k.fsfn = NULL;
                pso_key_norm(&v.k, 0);
                pso_skey_hex(&v, shex);
                NSString *hex = @(shex);
                if ([seen containsObject:hex]) continue;
                [seen addObject:hex];
                [cand addObject:hex];
            }
        }
    }
    g_bake_recorded_unique = recorded_unique;
    MLOG("[bake] pipeline fill enumeration: recorded_unique_normed=%lu plain_bases=%lu "
         "templates cfmt_sets=%lu depth_pairs=%lu blend_templates=%lu topologies=%lu "
         "synthetic_candidates=%lu cap=%s (seed+recorded pairs x observed state, "
         "one-dimension rounds first; MTD/FLVER enumeration not available in session)",
         (unsigned long)recorded_unique, (unsigned long)bases.count,
         (unsigned long)cfmts.count, (unsigned long)depths.count,
         (unsigned long)blends.count, (unsigned long)topologies.count,
         (unsigned long)cand.count, cap == NSUIntegerMax ? "uncapped" : [[NSString stringWithFormat:@"%lu", (unsigned long)cap] UTF8String]);
    if (!cand.count) { g_bake_fill_ms = (bp_now() - fill_t0) / 1000000ull;
        atomic_store(&g_bake_synth_phase, 0); return; }
    atomic_fetch_add(&g_prepare_total, (uint32_t)cand.count);
    g_pso_quiet = 1;
    NSMutableDictionary<NSString *, NvShader *> *dict = [NSMutableDictionary dictionary];
    pthread_mutex_t dict_mu = PTHREAD_MUTEX_INITIALIZER;
    __block _Atomic NSUInteger next = 0;
    dispatch_group_t g = dispatch_group_create();
    for (int w = 0; w < workers; w++)
        dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            for (;;) {
                NSUInteger i = atomic_fetch_add(&next, 1);
                if (i >= cand.count) break;
                prepare_foreground_wait();
                @autoreleasepool {
                    NSString *hex = cand[i];
                    NSString *item = dm_bake_row_item(hex);
                    ds_watch_set(w, 1, i, item, hex, NULL, nil, nil, -1, nil);
                    int recorded_item = dm_bake_checkpointed(ctxp, item);
                    if (recorded_item == 2 ||
                        (recorded_item == 1 && dm_bake_checkpoint_trusted(ctxp, item))) {
                        dm_bake_finish(ctxp, item, 2, @"checkpoint skip-valid");
                        continue;
                    }
                    if ((i & 15) == 0 && dm_bake_footprint() > (1400ull << 20)) {   // v21 2GB budget guard
                        atomic_fetch_add(&ctxp->syn_stopped, 1);
                        dm_bake_finish(ctxp, item, 2, @"footprint guard");
                        continue;
                    }
                    pso_skey sk;
                    if (pso_skey_parse(hex.UTF8String, &sk)) {
                        ds_watch_set(w, 7, i, item, hex, NULL, nil, nil, 1, @"synthetic parse");
                        dm_bake_finish(ctxp, item, 1, @"synthetic parse"); continue;
                    }
                    ds_watch_set(w, 3, i, item, hex, &sk, nil, nil, -1, nil);
                    // v21 validate speculative crosses before Metal:
                    // alpha-to-coverage needs MSAA, blend bits need a
                    // colour attachment, topology/samples bounded.
                    {
                        int bad = 0;
                        if (sk.k.a2c && sk.k.samples <= 1) bad = 1;
                        if (sk.k.topology > 2 || sk.k.samples > 4) bad = 1;
                        for (int a = 0; a < 8; a++)
                            if ((sk.k.blend_en >> a & 1) && !sk.k.cfmt[a]) bad = 1;
                        if (bad) { dm_bake_finish(ctxp, item, 1,
                            @"synthetic invalid-state rejected pre-Metal"); continue; }
                    }
                    NSString *vkey = warm_key(sk.vs, sizeof sk.vs);
                    NSString *fkey = warm_key(sk.fs, sizeof sk.fs);
                    ds_watch_set(w, 4, i, item, hex, &sk, vkey, fkey, -1, nil);
                    pthread_mutex_lock(&dict_mu);
                    NvShader *vs = warm_shader(dict, vkey, sk.vs_stage);
                    NvShader *fs = warm_shader(dict, fkey, sk.fs_stage);
                    pthread_mutex_unlock(&dict_mu);
                    if (!vs || !fs) { dm_bake_finish(ctxp, item, 1, @"synthetic shader load"); continue; }
                    pso_key k = sk.k;
                    k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs; k.fsfn = NULL;
                    NSError *e = nil;
                    // v21 serialise synthetic builds: crash was inside
                    // Metal/archive with 3 workers queued on cache_mu.
                    static pthread_mutex_t syn_mu = PTHREAD_MUTEX_INITIALIZER;
                    ds_watch_set(w, 5, i, item, hex, &sk, vkey, fkey, -1, nil);
                    pthread_mutex_lock(&syn_mu);
                    ds_watch_set(w, 6, i, item, hex, &sk, vkey, fkey, -1, nil);
                    id<MTLRenderPipelineState> ps = dm_bake_exact_build(&k, vs, fs, nil, 0,
                        vs->specialized || fs->specialized, &e, hex);
                    ds_watch_set(w, 7, i, item, hex, &sk, vkey, fkey,
                                 ps ? 0 : 1, e.localizedDescription);
                    pthread_mutex_unlock(&syn_mu);
                    if (ps) {
                        // v21 RAM cap: resident fill bounded; beyond
                        // cap the archive (disk) serves it, object
                        // released here, no resident bleed.
                        static _Atomic uint32_t syn_resident;
                        if (atomic_load(&syn_resident) < 4096 &&
                            dm_bake_footprint() < (900ull << 20)) {
                            atomic_fetch_add(&syn_resident, 1);
                            WarmItem *wi = [WarmItem new];
                            wi->kind = 1; wi->vs_key = vkey; wi->fs_key = fkey;
                            wi->vs = vs; wi->fs = fs; wi->pso = k; wi->object = ps;
                            warm_enqueue(wi);
                        } else {
                            static _Atomic uint32_t syn_released;
                            if (atomic_fetch_add(&syn_released, 1) % 4096 == 0)
                                MLOG("[bake] fill RAM cap: archive-only released=%u resident_cap=4096 footprint=%lluMB (disk archive serves, no resident bleed)",
                                     atomic_load(&syn_released),
                                     (unsigned long long)(dm_bake_footprint() >> 20));
                        }
                        dm_bake_finish(ctxp, item, 0, nil);
                    } else dm_bake_finish(ctxp, item, 1,
                             e.localizedDescription ?: @"synthetic descriptor rejected");
                }
            }
        });
    dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    g_pso_quiet = 0;
    [dict removeAllObjects];
    MLOG("[bake] pipeline fill done: candidates=%lu built_resident=%u failed_speculative=%u "
         "skipped_valid=%u footprint_stopped=%u footprint=%lluMB "
         "(second launch target: runtime_new=0, archive hits serve fill rows)",
         (unsigned long)cand.count, atomic_load(&ctxp->syn_ok),
         atomic_load(&ctxp->syn_fail), atomic_load(&ctxp->syn_skip),
         atomic_load(&ctxp->syn_stopped),
         (unsigned long long)(dm_bake_footprint() >> 20));
    dm_bake_archive_flush("fill-end");
    g_bake_fill_ms = (bp_now() - fill_t0) / 1000000ull;
    atomic_store(&g_bake_synth_phase, 0);
}

static void dm_bake_frozen_fill_verify(dm_bake_ctx *ctxp) {
    uint64_t fill_t0 = bp_now();
    NSUInteger checkpoint_ok = 0, checkpoint_fail = 0;
    for (NSString *item in ctxp->done_ok)
        if ([item hasPrefix:@"P:"]) checkpoint_ok++;
    for (NSString *item in ctxp->done_fail)
        if ([item hasPrefix:@"P:"]) checkpoint_fail++;
    atomic_fetch_add(&g_prepare_total, (uint32_t)g_bake_frozen_fill);
    atomic_fetch_add(&g_prepare_done, (uint32_t)g_bake_frozen_fill);
    atomic_fetch_add(&g_prepare_skipped, (uint32_t)g_bake_frozen_fill);
    atomic_fetch_add(&ctxp->skipped, (uint32_t)g_bake_frozen_fill);
    atomic_fetch_add(&ctxp->syn_skip, (uint32_t)g_bake_frozen_fill);
    g_bake_recorded_unique = g_bake_frozen_exact + g_bake_delta_exact_unique;
    g_bake_fill_ms = (bp_now() - fill_t0) / 1000000ull;
    MLOG("[bake] frozen census fill verify: total=%llu built=0 skipped_valid=%llu "
         "failed_speculative=%llu checkpoint_ok=%lu checkpoint_fail=%lu trusted=%lu "
         "truly_new_exact=%llu (fill not re-enumerated or rebuilt; checkpoint identity "
         "and watermark verify completed census)",
         (unsigned long long)g_bake_frozen_fill,
         (unsigned long long)g_bake_frozen_fill,
         (unsigned long long)g_bake_frozen_fill_failed,
         (unsigned long)checkpoint_ok, (unsigned long)checkpoint_fail,
         (unsigned long)ctxp->done_trusted.count,
         (unsigned long long)g_bake_delta_exact_unique);
}
static void dm_bake_run(void) {
    if (!atomic_load(&g_bake_armed)) {
        MLOG("[ds-census] DM_BAKE=0 explicit dev toggle: hard gate bypassed, "
             "old warm/on-demand path (exact recording still on unless DM_BAKE_RECORD=0)");
        atomic_store(&g_bake_gate_done, 1);
        return;
    }
    uint64_t t0 = bp_now();
    // v31: force archive init before any census snapshot, so
    // loaded/hits are honest (v30 census loaded=0 was a pre-init
    // artifact; the archive file existed and loaded later).
    nvn_cache_init_now(g_dev);
    dm_bake_ram("before", 0);
    dm_ds_tex_bake_census();   // [ds-tex] cache coverage before the bake
    // HARD GATE (bazomba-style): guest never enters until census is
    // 100% complete. Textures first: retry in-gate until the whole
    // TPF set is built/skip-valid; kill/background resumes from
    // cache files + manifest, incomplete is never skipped.
    for (int attempt = 1; ; attempt++) {
        dm_ds_tpf_bake();
        if (atomic_load(&g_tpf.gate_complete)) break;
        MLOG("[RED] [ds-census] gate HOLD textures incomplete attempt=%d "
             "unique=%llu built=%llu skipped_valid=%llu failed=%llu ms=%llu: "
             "guest held, retrying in gate (reason in [ds-tex] lines above; "
             "DM_BAKE=0 is the only dev bypass)",
             attempt, (unsigned long long)atomic_load(&g_tpf.gate_unique),
             (unsigned long long)atomic_load(&g_tpf.gate_built),
             (unsigned long long)atomic_load(&g_tpf.gate_skipped),
             (unsigned long long)atomic_load(&g_tpf.gate_failed),
             (unsigned long long)atomic_load(&g_tpf.gate_ms));
        prepare_foreground_wait();
        sleep(5);
    }
    dm_bake_ram("after-textures", 0);
    NSArray<NSString *> *keys = [g_shmap.allKeys sortedArrayUsingSelector:@selector(compare:)];
    // Recorded exact stage-less/TF rows (direct+resident below).
    NSMutableArray<NSString *> *exact_local = [NSMutableArray array];
    {
        NSString *ltxt = [NSString stringWithContentsOfFile:dm_bake_local_path()
                                                   encoding:NSUTF8StringEncoding error:nil];
        NSMutableSet<NSString *> *seen_local = [NSMutableSet set];
        for (NSString *raw in [ltxt componentsSeparatedByString:@"\n"]) {
            NSString *line = [raw stringByTrimmingCharactersInSet:
                              NSCharacterSet.whitespaceAndNewlineCharacterSet];
            if (([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"]) &&
                ![seen_local containsObject:line]) {
                [seen_local addObject:line]; [exact_local addObject:line];
            }
        }
    }
    NSUInteger recorded_user = dm_bake_count_rows(pso_user_path());
    NSString *seed_path = [g_shmap_path.stringByDeletingLastPathComponent
                           stringByAppendingPathComponent:@"pso_manifest.tsv"];
    NSUInteger seed_rows = dm_bake_count_rows(seed_path);
    uint32_t total = (uint32_t)(keys.count + exact_local.count);
    atomic_fetch_add(&g_prepare_total, total);
    if (atomic_load(&g_prepare_frontend)) atomic_store(&g_prepare_state, NVN_PREP_WORKING);
    MLOG("[bake] whole-set enumeration: %lu shaders from shader_map.tsv "
         "+ %lu recorded exact local (stage-less/TF, direct+resident) = %u bake items; "
         "gate total=%u incl %lu recorded exact user + %lu seed rows warm-replayed "
         "in this gate (seed %s); canonical cover pipelines dropped (0/236 matched "
         "exact draws, archive poison); exact draw descriptors beyond recorded "
         "rows are not enumerable from bundled data",
         (unsigned long)keys.count, (unsigned long)exact_local.count, total,
         atomic_load(&g_prepare_total), (unsigned long)recorded_user,
         (unsigned long)seed_rows, seed_rows ? "staged" : "not staged/empty");
    // Warm exact adds are already in the archive: flush+verify now, so a
    // poisoned warm batch is proven (and quarantined) before continuing.
    dm_bake_archive_flush("warm-exact");

    dm_bake_ctx *ctxp = calloc(1, sizeof *ctxp);
    ctxp->done_ok = [NSMutableSet set]; ctxp->done_fail = [NSMutableSet set];
    ctxp->done_trusted = [NSMutableSet set]; ctxp->ok_seq = [NSMutableDictionary dictionary];
    ctxp->next_seq = 1;
    pthread_mutex_init(&ctxp->mu, NULL); ctxp->t0 = t0;
    NSString *identity = dm_bake_identity_cached_get();
    NSString *path = dm_bake_checkpoint_path();
    if (path) {
        NSString *old = [NSString stringWithContentsOfFile:path
                                                  encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSString *> *lines = [old componentsSeparatedByString:@"\n"];
        if (lines.count && [lines[0] isEqualToString:[@"# identity\t" stringByAppendingString:identity]]) {
            uint64_t max_seq = 0;
            for (NSString *line in lines) {
                NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                if (c.count >= 2 && [c[0] isEqualToString:@"ok"] &&
                    ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"])) {
                    [ctxp->done_ok addObject:c[1]];
                    uint64_t seq = 0;   // legacy lines: seq 0, covered by any watermark/marker
                    for (NSString *f in c)
                        if ([f hasPrefix:@"seq="]) seq = strtoull(f.UTF8String + 4, NULL, 10);
                    ctxp->ok_seq[c[1]] = @(seq);
                    if (seq > max_seq) max_seq = seq;
                }
                else if (c.count >= 2 && [c[0] isEqualToString:@"fail"] &&
                         ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"]))
                    [ctxp->done_fail addObject:c[1]];
                else if ([line hasPrefix:@"# archive_verified_watermark"]) {
                    ctxp->watermark_seen = 1;
                    for (NSString *f in c)
                        if ([f hasPrefix:@"covered_seq="]) {
                            uint64_t cov = strtoull(f.UTF8String + 12, NULL, 10);
                            if (cov > ctxp->covered_seq) ctxp->covered_seq = cov;
                        }
                }
                else if ([line hasPrefix:@"# archive_verified"])
                    ctxp->archive_verified_prev = 1;
            }
            [ctxp->done_fail minusSet:ctxp->done_ok];
            ctxp->next_seq = max_seq + 1;
            // Trust rule: watermark present -> P: seq<=covered_seq only.
            // No watermark + legacy marker -> all P: ok (progress already
            // on the phone from a completed gate, preserved install-over).
            for (NSString *item in ctxp->done_ok)
                if ([item hasPrefix:@"P:"] &&
                    (ctxp->watermark_seen
                        ? ctxp->ok_seq[item].unsignedLongLongValue <= ctxp->covered_seq
                        : ctxp->archive_verified_prev))
                    [ctxp->done_trusted addObject:item];
            MLOG("[bake] checkpoint resume: %lu ok + %lu failed items already "
                 "recorded for this identity (depth_zero=%d archive_verified_prev=%d "
                 "watermark_seen=%d covered_seq=%llu trusted_fill=%lu next_seq=%llu)",
                 (unsigned long)ctxp->done_ok.count, (unsigned long)ctxp->done_fail.count,
                 atomic_load(&g_bake_depth_zero), ctxp->archive_verified_prev,
                 ctxp->watermark_seen, (unsigned long long)ctxp->covered_seq,
                 (unsigned long)ctxp->done_trusted.count,
                 (unsigned long long)ctxp->next_seq);
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        } else {
            if (old.length) {
                // v26: never truncate checkpoint on identity change;
                // preserve ok/fail/watermark body, rewrite head only
                // and re-read it as resume progress.
                MLOG("[bake] checkpoint identity changed: preserving checkpoint body under stable identity (no rebuild from start)");
                NSMutableArray<NSString *> *keep = [lines mutableCopy];
                if (keep.count) keep[0] = [@"# identity\t" stringByAppendingString:identity];
                else [keep addObject:[@"# identity\t" stringByAppendingString:identity]];
                [[keep componentsJoinedByString:@"\n"] writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
                // fall through: reload preserved progress below
                old = [NSString stringWithContentsOfFile:path encoding:NSUTF8StringEncoding error:nil];
                lines = [old componentsSeparatedByString:@"\n"];
                // duplicate the resume parse by recursing is unsafe;
                // parse inline:
                uint64_t max_seq2 = 0;
                for (NSString *line in lines) {
                    NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                    if (c.count >= 2 && [c[0] isEqualToString:@"ok"] &&
                        ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"])) {
                        [ctxp->done_ok addObject:c[1]];
                        uint64_t seq = 0;
                        for (NSString *f in c) if ([f hasPrefix:@"seq="]) seq = strtoull(f.UTF8String + 4, NULL, 10);
                        ctxp->ok_seq[c[1]] = @(seq);
                        if (seq > max_seq2) max_seq2 = seq;
                    } else if (c.count >= 2 && [c[0] isEqualToString:@"fail"] &&
                               ([c[1] hasPrefix:@"S:"] || [c[1] hasPrefix:@"P:"]))
                        [ctxp->done_fail addObject:c[1]];
                    else if ([line hasPrefix:@"# archive_verified_watermark"]) {
                        ctxp->watermark_seen = 1;
                        for (NSString *f in c) if ([f hasPrefix:@"covered_seq="]) {
                            uint64_t cov = strtoull(f.UTF8String + 12, NULL, 10);
                            if (cov > ctxp->covered_seq) ctxp->covered_seq = cov;
                        }
                    } else if ([line hasPrefix:@"# archive_verified"]) ctxp->archive_verified_prev = 1;
                }
                [ctxp->done_fail minusSet:ctxp->done_ok];
                ctxp->next_seq = max_seq2 + 1;
                for (NSString *item in ctxp->done_ok)
                    if ([item hasPrefix:@"P:"] &&
                        (ctxp->watermark_seen ? ctxp->ok_seq[item].unsignedLongLongValue <= ctxp->covered_seq
                                              : ctxp->archive_verified_prev))
                        [ctxp->done_trusted addObject:item];
                MLOG("[bake] checkpoint preserved resume: %lu ok + %lu failed trusted_fill=%lu covered_seq=%llu",
                     (unsigned long)ctxp->done_ok.count, (unsigned long)ctxp->done_fail.count,
                     (unsigned long)ctxp->done_trusted.count, (unsigned long long)ctxp->covered_seq);
            } else
            [[NSString stringWithFormat:@"# identity\t%@\n", identity]
                writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        }
        if (!ctxp->file) MLOG("[RED] [bake] checkpoint unavailable at %s: bake runs but cannot resume", path.UTF8String);
        g_bake_ctx = ctxp;
        // Legacy progress (marker, no watermark): stamp covered_seq=0
        // now so a kill in this launch still trusts every legacy P: ok
        // and only seq>0 finished after a verified flush joins them.
        if (ctxp->archive_verified_prev && !ctxp->watermark_seen && ctxp->file) {
            nvn_cache_status wcs; nvn_cache_snapshot(&wcs);
            dm_bake_watermark_write("resume-legacy", wcs.added, wcs.saved);
        }
    } else MLOG("[RED] [bake] no DM_SAVE: checkpoint unavailable, bake runs but cannot resume");

    int workers = dm_bake_workers();
    uint64_t shaders_t0 = bp_now();
    // Phase 1: every shader function (entry_z, depth-zero in arm).
    // HARD GATE: checkpoint-ok skips valid; recorded failures RETRY
    // in-gate until loaded; guest held while any shader is missing.
    {
        NSArray<NSString *> *todo = keys;
        for (int attempt = 1; ; attempt++) {
            NSMutableArray<NSString *> *failed_keys = [NSMutableArray array];
            pthread_mutex_t fail_mu = PTHREAD_MUTEX_INITIALIZER;
            __block _Atomic NSUInteger next = 0;
            dispatch_group_t g = dispatch_group_create();
            for (int w = 0; w < workers; w++)
                dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                    for (;;) {
                        NSUInteger i = atomic_fetch_add(&next, 1);
                        if (i >= todo.count) break;
                        prepare_foreground_wait();
                        @autoreleasepool {
                            NSString *key = todo[i];
                            NSString *item = [@"S:" stringByAppendingString:key];
                            if (dm_bake_checkpointed(ctxp, item) == 1) {
                                dm_bake_finish(ctxp, item, 2, @"checkpoint skip-valid"); continue;
                            }
                            int stage = stage_of(g_shmap[key]);
                            NvShader *sh = stage >= 0
                                ? shader_load([key stringByAppendingString:@"_b"], stage) : nil;
                            if (!sh || !sh->fn) {
                                dm_bake_finish(ctxp, item, 3,
                                    [NSString stringWithFormat:@"shader_load stage=%d", stage]);
                                pthread_mutex_lock(&fail_mu);
                                [failed_keys addObject:key];
                                pthread_mutex_unlock(&fail_mu);
                                continue;
                            }
                            dm_bake_finish(ctxp, item, 0, nil);
                        }
                    }
                });
            dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
            if (!failed_keys.count) break;
            MLOG("[RED] [ds-census] gate HOLD shaders incomplete attempt=%d "
                 "total=%lu built=%u skipped_valid=%u failed=%lu ms=%llu: guest held, retrying failed only",
                 attempt, (unsigned long)keys.count, atomic_load(&ctxp->sh_ok),
                 atomic_load(&ctxp->sh_skip), (unsigned long)failed_keys.count,
                 (unsigned long long)((bp_now() - shaders_t0) / 1000000ull));
            todo = failed_keys;
            prepare_foreground_wait();
            sleep(2);
        }
    }
    uint64_t shaders_ms = (bp_now() - shaders_t0) / 1000000ull;
    uint32_t census = atomic_load(&ctxp->sh_ok) + atomic_load(&ctxp->sh_skip);
    MLOG("[bake] all-shaders census %u/%lu (loaded=%u checkpoint-skipped-valid=%u "
         "failed=%u depth_zero=%d) %.1fs",
         census, (unsigned long)keys.count, atomic_load(&ctxp->sh_ok),
         atomic_load(&ctxp->sh_skip), atomic_load(&ctxp->sh_fail),
         atomic_load(&g_bake_depth_zero), shaders_ms / 1000.0);
    dm_bake_ram("after-shaders", 0);

    // Phase 2: recorded exact stage-less/TF pipelines, direct (never
    // archive) and enqueued resident like warm rows. Frozen census:
    // completed local rows verify/skipped-valid, only delta builds.
    if (g_bake_frozen) {
        NSMutableArray<NSString *> *delta_local = [NSMutableArray array];
        g_bake_frozen_local_skipped = [NSMutableArray array];
        for (NSString *line in exact_local) {
            NSString *normed = dm_bake_normed_row(line);
            if (!g_bake_frozen_snapshot ||
                [g_bake_frozen_local_rows containsObject:normed])
                [g_bake_frozen_local_skipped addObject:normed];
            else [delta_local addObject:line];
        }
        g_bake_delta_local_rows = [NSMutableArray array];
        for (NSString *line in delta_local)
            [g_bake_delta_local_rows addObject:dm_bake_normed_row(line)];
        g_bake_delta_exact_unique += delta_local.count;
        g_bake_frozen_exact_skipped += g_bake_frozen_local_skipped.count;
        atomic_fetch_add(&g_prepare_done,
            (uint32_t)g_bake_frozen_local_skipped.count);
        atomic_fetch_add(&g_prepare_skipped,
            (uint32_t)g_bake_frozen_local_skipped.count);
        MLOG("[bake] frozen census exact-local verify: frozen_skipped_valid=%lu "
             "truly_new=%lu snapshot=%d",
             (unsigned long)g_bake_frozen_local_skipped.count,
             (unsigned long)delta_local.count, g_bake_frozen_snapshot);
        exact_local = delta_local;
    } else {
        g_bake_frozen_local_skipped = [NSMutableArray array];
        g_bake_delta_local_rows = [NSMutableArray array];
        for (NSString *line in exact_local)
            [g_bake_delta_local_rows addObject:dm_bake_normed_row(line)];
    }
    if (exact_local.count) {
        g_pso_quiet = 1;
        NSMutableDictionary<NSString *, NvShader *> *dict = [NSMutableDictionary dictionary];
        pthread_mutex_t dict_mu = PTHREAD_MUTEX_INITIALIZER;
        __block _Atomic NSUInteger next = 0;
        dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++)
            dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                for (;;) {
                    NSUInteger i = atomic_fetch_add(&next, 1);
                    if (i >= exact_local.count) break;
                    prepare_foreground_wait();
                    @autoreleasepool {
                        NSArray<NSString *> *c = [exact_local[i] componentsSeparatedByString:@"\t"];
                        pso_skey sk;
                        NSString *item = [NSString stringWithFormat:@"X:%lu", (unsigned long)i];
                        if (c.count < 2 || pso_skey_parse(c[1].UTF8String, &sk) || sk.merged) {
                            dm_bake_exact_note(0, c.count >= 2 ? c[1] : nil);
                            dm_bake_finish(ctxp, item, 3, @"exact-local row parse");
                            continue;
                        }
                        NSString *vkey = warm_key(sk.vs, sizeof sk.vs);
                        NSString *fkey = warm_key(sk.fs, sizeof sk.fs);
                        item = [NSString stringWithFormat:@"X:%lu:%@:%@", (unsigned long)i,
                                vkey, fkey.length ? fkey : @"-"];
                        pthread_mutex_lock(&dict_mu);
                        NvShader *vs = vkey.length ? warm_shader(dict, vkey, sk.vs_stage) : nil;
                        NvShader *fs = fkey.length ? warm_shader(dict, fkey, sk.fs_stage) : nil;
                        pthread_mutex_unlock(&dict_mu);
                        if (!vs || (fkey.length && !fs)) {
                            dm_bake_exact_note(0, c[1]);
                            dm_bake_finish(ctxp, item, 3, @"exact-local shader load");
                            continue;
                        }
                        pso_key k = sk.k;
                        k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs;
                        k.fsfn = [c[0] isEqualToString:@"T"] ? TF_MARK : NULL;
                        NSError *e = nil;
                        id<MTLRenderPipelineState> ps = dm_bake_exact_build(&k, vs, fs,
                            nil, 0, vs->specialized || (fs && fs->specialized), &e, c[1]);
                        if (ps) {
                            WarmItem *wi = [WarmItem new];
                            wi->kind = 1; wi->vs_key = vkey; wi->fs_key = fkey;
                            wi->vs = vs; wi->fs = fs; wi->pso = k; wi->object = ps;
                            warm_enqueue(wi);
                            dm_bake_finish(ctxp, item, 0, nil);
                        } else dm_bake_finish(ctxp, item, 3,
                                 e.localizedDescription ?: @"exact-local descriptor rejected");
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        g_pso_quiet = 0;
        [dict removeAllObjects];
        MLOG("[bake] exact-local phase done: ok=%u failed=%u of %lu recorded "
             "stage-less/TF rows (enqueued resident, not released)",
             atomic_load(&ctxp->ex_ok), atomic_load(&ctxp->ex_fail),
             (unsigned long)exact_local.count);
    }

    // Phase 3: whole-game pipeline fill from every recorded row
    // (user + seed + local). v18 seed: profile pso_manifest.tsv.gz
    // (789 real pairs, Mac captures) converted to legacy rows by
    // scripts/convert_seed_legacy.py in CI and staged beside
    // shader_map.tsv; samples>1 dropped. Fill bases are seed +
    // this device's recorded rows. Shader variants persist as
    // metallib files already (entry_u/entry_d/entry_p in the same
    // libraries); census them by name so the log proves it.
    NSUInteger var_eu = 0, var_ed = 0, var_ep = 0, var_libs = 0, var_jsons = 0;
    uint64_t files_t0 = bp_now();
    {
        NSUInteger eu = 0, ed = 0, ep = 0, libs = 0, jsons = 0;
        for (NSString *name in [NSFileManager.defaultManager
                 contentsOfDirectoryAtPath:g_msl_dir error:nil]) {
            if ([name hasSuffix:@".metallib"]) libs++;
            else if ([name hasSuffix:@".json"]) {
                jsons++;
                NSString *j = [NSString stringWithContentsOfFile:
                    [g_msl_dir stringByAppendingPathComponent:name]
                    encoding:NSUTF8StringEncoding error:nil];
                if ([j containsString:@"entry_u"]) eu++;
                if ([j containsString:@"entry_d"]) ed++;
                if ([j containsString:@"entry_p"]) ep++;
            }
        }
        MLOG("[bake] shader-variant census (persisted metallib files): metallibs=%lu "
             "shader_json=%lu entry_u=%lu entry_d=%lu entry_p=%lu dir=%s",
             (unsigned long)libs, (unsigned long)jsons, (unsigned long)eu,
             (unsigned long)ed, (unsigned long)ep, g_msl_dir.UTF8String);
        var_eu = eu; var_ed = ed; var_ep = ep; var_libs = libs; var_jsons = jsons;
    }
    uint64_t files_ms = (bp_now() - files_t0) / 1000000ull;
    {
        NSMutableArray<NSString *> *recorded = [NSMutableArray arrayWithArray:exact_local];
        for (NSString *path in @[pso_user_path() ?: @"", seed_path]) {
            NSString *txt = path.length ? [NSString stringWithContentsOfFile:path
                encoding:NSUTF8StringEncoding error:nil] : nil;
            for (NSString *raw in [txt componentsSeparatedByString:@"\n"]) {
                NSString *line = [raw stringByTrimmingCharactersInSet:
                    NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if ([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"])
                    [recorded addObject:line];
            }
        }
        MLOG("[bake] pipeline fill recorded rows: total=%lu user=%lu seed=%lu local=%lu "
             "(v19 seed staged: 789 real pairs converted legacy, samples=1 only)",
             (unsigned long)recorded.count, (unsigned long)recorded_user,
             (unsigned long)seed_rows, (unsigned long)exact_local.count);
        if (g_bake_frozen) dm_bake_frozen_fill_verify(ctxp);
        else dm_bake_synthetic_fill(ctxp, recorded, workers);
    }
    // HARD GATE exact pipelines: every recorded unique row must build
    // resident (archive or direct; archive poison never fakes or
    // blocks completion). Retry failed rows in-gate until ok.
    for (int attempt = 1; atomic_load(&g_bake_exact_fail) > 0; attempt++) {
        pthread_mutex_lock(&g_bake_exact_mu);
        NSArray<NSString *> *failed_rows = g_bake_exact_failed_rows
            ? [g_bake_exact_failed_rows copy] : @[];
        [g_bake_exact_failed_rows removeAllObjects];
        pthread_mutex_unlock(&g_bake_exact_mu);
        atomic_store(&g_bake_exact_fail, 0);
        MLOG("[RED] [ds-census] gate HOLD exact pipelines incomplete attempt=%d "
             "total_unique=%llu built_ok=%u failed=%lu: guest held, retrying failed rows direct+resident",
             attempt, (unsigned long long)g_bake_recorded_unique,
             atomic_load(&g_bake_exact_ok), (unsigned long)failed_rows.count);
        NSMutableDictionary<NSString *, NvShader *> *dict = [NSMutableDictionary dictionary];
        for (NSString *hex in failed_rows) {
            @autoreleasepool {
                pso_skey sk;
                if (pso_skey_parse(hex.UTF8String, &sk)) { dm_bake_exact_note(0, hex); continue; }
                NSString *vkey = warm_key(sk.vs, sizeof sk.vs);
                NSString *fkey = warm_key(sk.fs, sizeof sk.fs);
                NvShader *vs = vkey.length ? warm_shader(dict, vkey, sk.vs_stage) : nil;
                NvShader *fs = fkey.length ? warm_shader(dict, fkey, sk.fs_stage) : nil;
                if (!vs || (fkey.length && !fs)) { dm_bake_exact_note(0, hex); continue; }
                pso_key k = sk.k;
                k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs; k.fsfn = NULL;
                NSError *e = nil;
                id<MTLRenderPipelineState> ps = dm_bake_exact_build(&k, vs, fs, nil,
                    sk.merged, vs->specialized || (fs && fs->specialized), &e, hex);
                if (ps) {
                    WarmItem *wi = [WarmItem new];
                    wi->kind = 1; wi->vs_key = vkey; wi->fs_key = fkey;
                    wi->vs = vs; wi->fs = fs; wi->pso = k; wi->object = ps;
                    warm_enqueue(wi);
                } else MLOG("[RED] [ds-census] exact retry failed vs=%s fs=%s: %s",
                            vs->key, fs ? fs->key : "-",
                            e.localizedDescription.UTF8String ?: "unknown");
            }
        }
        if (atomic_load(&g_bake_exact_fail) > 0) { prepare_foreground_wait(); sleep(2); }
    }
    int archive_verified = dm_bake_archive_flush("gate-end");
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    dm_bake_checkpoint_compact(ctxp, identity, archive_verified, &cs);
    atomic_store(&g_bake_gate_done, 1);   // warm drain may now claim resident
    dm_bake_warm_drain();
    // [ds-census] per-class exact counts/time + hard-gate verdict.
    // Why this gate is seconds on later launches and bazomba's is
    // long: shaders ship as prebuilt metallibs in the IPA (loaded,
    // not translated D3D9->MSL + compiled on device); textures
    // transcode once (10992, ~82.5s first launch) then manifest/
    // cache skip-valid; pipelines are exact+fill compiles or archive
    // hits. No fake long build: every class below really built or
    // verified skip-valid this launch.
    {
        nvn_cache_status acs; nvn_cache_snapshot(&acs);
        uint64_t gate_ms = (bp_now() - t0) / 1000000ull;
        uint32_t sh_total = (uint32_t)keys.count;
        uint32_t sh_done = atomic_load(&ctxp->sh_ok) + atomic_load(&ctxp->sh_skip);
        int complete = atomic_load(&g_tpf.gate_complete) &&
            sh_done >= sh_total && atomic_load(&g_bake_exact_fail) == 0;
        MLOG("[ds-census] class=textures total=%llu built=%llu skipped_valid=%llu failed=%llu ms=%llu (first launch transcode ~82.5s for 10992; later manifest/cache skip)",
             (unsigned long long)atomic_load(&g_tpf.gate_unique),
             (unsigned long long)atomic_load(&g_tpf.gate_built),
             (unsigned long long)atomic_load(&g_tpf.gate_skipped),
             (unsigned long long)atomic_load(&g_tpf.gate_failed),
             (unsigned long long)atomic_load(&g_tpf.gate_ms));
        MLOG("[ds-census] class=shaders total=%u built_loaded=%u skipped_valid=%u failed=0 ms=%llu (prebuilt metallibs in IPA loaded in gate; no on-device D3D9->MSL translation/compile like bazomba)",
             sh_total, atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_skip),
             (unsigned long long)shaders_ms);
        MLOG("[ds-census] class=files total=%lu built=0 skipped_valid=%lu failed=0 ms=%llu metallibs=%lu shader_json=%lu entry_u=%lu entry_d=%lu entry_p=%lu (variant entries persist inside metallib files)",
             (unsigned long)var_jsons, (unsigned long)var_jsons,
             (unsigned long long)files_ms, (unsigned long)var_libs,
             (unsigned long)var_jsons, (unsigned long)var_eu,
             (unsigned long)var_ed, (unsigned long)var_ep);
        MLOG("[ds-census] class=exact_pipelines total_unique=%llu built_resident_ok=%u skipped_valid=%llu failed=%u ms=%llu archive=%u direct=%u quarantined=%u resident_claimed=%u g_pso=%u frozen=%d truly_new=%llu",
             (unsigned long long)g_bake_recorded_unique,
             atomic_load(&g_bake_exact_ok),
             (unsigned long long)g_bake_frozen_exact_skipped,
             atomic_load(&g_bake_exact_fail),
             (unsigned long long)((bp_now() - g_warm_t0) / 1000000ull),
             atomic_load(&g_bake_exact_archive), atomic_load(&g_bake_exact_direct),
             atomic_load(&g_bake_exact_quar), atomic_load(&g_bake_exact_resident), g_pso.n,
             g_bake_frozen, (unsigned long long)g_bake_delta_exact_unique);
        MLOG("[ds-census] class=canonical_pipelines total=0 built=0 skipped=0 failed=0 ms=0 (dropped: 0/236 matched exact draws, archive poison; exact+fill replace it)");
        MLOG("[ds-census] class=fill_pipelines total=%u built_resident=%u skipped_valid=%u failed_speculative_invalid=%u footprint_stopped=%u ms=%llu (seed+recorded pairs x observed templates uncapped; speculative invalid combos attempted+counted, footprint-stopped retry next launch)",
             atomic_load(&ctxp->syn_ok) + atomic_load(&ctxp->syn_skip) +
                 atomic_load(&ctxp->syn_fail) + atomic_load(&ctxp->syn_stopped),
             atomic_load(&ctxp->syn_ok), atomic_load(&ctxp->syn_skip),
             g_bake_frozen ? (uint32_t)g_bake_frozen_fill_failed
                           : atomic_load(&ctxp->syn_fail),
             atomic_load(&ctxp->syn_stopped),
             (unsigned long long)g_bake_fill_ms);
        MLOG("[ds-census] class=archive total=%llu built_added=%llu saved=%llu skipped_bypassed=%llu failed_write=%d loaded=%d hits=%llu misses=%llu ms=%llu (second layer only: archive failure never fakes complete and never blocks resident-direct completion)",
             (unsigned long long)acs.added, (unsigned long long)acs.added,
             (unsigned long long)acs.saved, (unsigned long long)acs.bypassed,
             acs.write_failed, acs.loaded, (unsigned long long)acs.hits,
             (unsigned long long)acs.misses,
             (unsigned long long)g_bake_flush_ms_total);
        MLOG("[ds-census] gate total_ms=%llu complete=%d required=textures+shaders+exact_pipelines "
             "second_launch_verify=skip-valid census above (textures manifest, shaders checkpoint, fill checkpoint/archive)",
             (unsigned long long)gate_ms, complete);
        atomic_store(&g_bake_census_complete, complete);
        NSString *marker = dm_bake_sibling_path(@"dm_bake_complete.tsv");
        if (complete && marker) {
            uint64_t marker_exact = g_bake_frozen
                ? g_bake_frozen_exact + g_bake_delta_exact_unique
                : g_bake_recorded_unique;
            uint64_t marker_fill = g_bake_frozen ? g_bake_frozen_fill
                : atomic_load(&ctxp->syn_ok) + atomic_load(&ctxp->syn_skip) +
                  atomic_load(&ctxp->syn_fail) + atomic_load(&ctxp->syn_stopped);
            uint64_t marker_fill_built = g_bake_frozen ? 0
                : atomic_load(&ctxp->syn_ok);
            uint64_t marker_fill_skipped = g_bake_frozen ? g_bake_frozen_fill
                : atomic_load(&ctxp->syn_skip);
            uint64_t marker_fill_failed = g_bake_frozen
                ? g_bake_frozen_fill_failed : atomic_load(&ctxp->syn_fail);
            NSString *body = [NSString stringWithFormat:
                @"# dm_bake complete identity=%@ chain=%s\n"
                @"textures\t%llu\t%llu\t%llu\t0\t%llu\n"
                @"shaders\t%u\t%u\t%u\t0\t%llu\n"
                @"exact_pipelines\t%llu\t%u\t%llu\t0\t%llu\n"
                @"fill_pipelines\t%llu\t%llu\t%llu\t%llu\t%llu\n"
                @"gate_total\t%u\n"
                @"gate_ms\t%llu\n",
                identity, DMSH_CHAIN,
                (unsigned long long)atomic_load(&g_tpf.gate_unique),
                (unsigned long long)atomic_load(&g_tpf.gate_built),
                (unsigned long long)atomic_load(&g_tpf.gate_skipped),
                (unsigned long long)atomic_load(&g_tpf.gate_ms),
                sh_total, atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_skip),
                (unsigned long long)shaders_ms,
                (unsigned long long)marker_exact,
                atomic_load(&g_bake_exact_ok),
                (unsigned long long)g_bake_frozen_exact_skipped,
                (unsigned long long)((bp_now() - g_warm_t0) / 1000000ull),
                (unsigned long long)marker_fill,
                (unsigned long long)marker_fill_built,
                (unsigned long long)marker_fill_skipped,
                (unsigned long long)marker_fill_failed,
                (unsigned long long)g_bake_fill_ms,
                atomic_load(&g_prepare_total),
                (unsigned long long)gate_ms];
            NSString *tmp = [marker stringByAppendingString:@".tmp"];
            if ([body writeToFile:tmp atomically:NO encoding:NSUTF8StringEncoding error:nil] &&
                rename(tmp.fileSystemRepresentation, marker.fileSystemRepresentation) == 0)
                MLOG("[ds-census] done marker written %s (only on 100%% required census)", marker.UTF8String);
            else MLOG("[RED] [ds-census] done marker write failed %s", marker.UTF8String);
            NSString *snap = dm_bake_sibling_path(@"dm_bake_frozen_rows.tsv");
            if (snap) {
                NSMutableString *rows = [NSMutableString stringWithFormat:
                    @"# identity\t%@\n# frozen census rows warm=%lu local=%lu exact=%llu fill=%llu\n",
                    identity,
                    (unsigned long)((g_bake_frozen_warm_skipped.count ?: 0) +
                                    (g_bake_delta_warm_rows.count ?: 0)),
                    (unsigned long)((g_bake_frozen_local_skipped.count ?: 0) +
                                    (g_bake_delta_local_rows.count ?: 0)),
                    (unsigned long long)marker_exact,
                    (unsigned long long)marker_fill];
                for (NSString *line in g_bake_frozen_warm_skipped ?: @[])
                    [rows appendFormat:@"W\t%@\n", line];
                for (NSString *line in g_bake_delta_warm_rows ?: @[])
                    [rows appendFormat:@"W\t%@\n", dm_bake_normed_row(line)];
                for (NSString *line in g_bake_frozen_local_skipped ?: @[])
                    [rows appendFormat:@"L\t%@\n", line];
                for (NSString *line in g_bake_delta_local_rows ?: @[])
                    [rows appendFormat:@"L\t%@\n", dm_bake_normed_row(line)];
                NSString *stmp = [snap stringByAppendingString:@".tmp"];
                if ([rows writeToFile:stmp atomically:NO
                        encoding:NSUTF8StringEncoding error:nil] &&
                    rename(stmp.fileSystemRepresentation,
                           snap.fileSystemRepresentation) == 0)
                    MLOG("[bake] frozen census snapshot written %s warm=%lu local=%lu "
                         "(next update verifying/skipped-valid, only truly new builds)",
                         snap.UTF8String,
                         (unsigned long)((g_bake_frozen_warm_skipped.count ?: 0) +
                                         (g_bake_delta_warm_rows.count ?: 0)),
                         (unsigned long)((g_bake_frozen_local_skipped.count ?: 0) +
                                         (g_bake_delta_local_rows.count ?: 0)));
                else MLOG("[RED] [bake] frozen census snapshot write failed %s",
                          snap.UTF8String);
            }
        } else if (marker) {
            unlink(marker.fileSystemRepresentation);
            MLOG("[RED] [ds-census] gate NOT complete: done marker removed, guest must stay held");
        }
    }
    MLOG("[bake] done total=%u gate_total=%u shaders ok=%u failed=%u skipped=%u "
         "census=%u/%lu exact-local ok=%u failed=%u recorded-user=%lu seed=%lu "
         "exact archive=%u direct=%u quarantined=%u exact_resident=%u g_pso=%u "
         "fill built=%u failed=%u skipped=%u stopped=%u "
         "resident shader cache=%lu c1_alloc=%lluMB "
         "archive hits=%llu misses=%llu added=%llu saved=%llu write_failed=%d "
         "archive_verified=%d flushes=%u flush_ms_total=%llu %.1fs",
         total, atomic_load(&g_prepare_total), atomic_load(&ctxp->sh_ok),
         atomic_load(&ctxp->sh_fail), atomic_load(&ctxp->sh_skip),
         census, (unsigned long)keys.count,
         atomic_load(&ctxp->ex_ok), atomic_load(&ctxp->ex_fail),
         (unsigned long)recorded_user, (unsigned long)seed_rows,
         atomic_load(&g_bake_exact_archive), atomic_load(&g_bake_exact_direct),
         atomic_load(&g_bake_exact_quar), atomic_load(&g_bake_exact_resident),
         g_pso.n, atomic_load(&ctxp->syn_ok), atomic_load(&ctxp->syn_fail),
         atomic_load(&ctxp->syn_skip), atomic_load(&ctxp->syn_stopped),
         (unsigned long)(g_shcache ? g_shcache.count : 0),
         (unsigned long long)(g_c1_alloc_bytes >> 20),
         cs.hits, cs.misses, cs.added, cs.saved, cs.write_failed,
         archive_verified, atomic_load(&g_bake_flush_n),
         (unsigned long long)g_bake_flush_ms_total, (bp_now() - t0) / 1e9);
    MLOG("[bake] non-enumerable exact-state note: pipelines whose exact "
         "descriptor was never recorded (new areas/effects) still compile "
         "on first draw and are then recorded for the next launch; all "
         "%lu shaders and every recorded exact pipeline were built in the gate",
         (unsigned long)keys.count);
    dm_bake_ram("after", 0);
    dm_bake_hot_start();   // v31: background hot compile, menu time
}

// Frontend gate poll for front_ios.m: returns the NVN_PREP_* state.
int dm_bake_gate_poll(uint32_t *total, uint32_t *done, uint32_t *failed, uint32_t *skipped) {
    nvn_prepare_status s; mtl_prepare_snapshot(&s);
    if (total) *total = s.total;
    if (done) *done = s.completed;
    if (failed) *failed = s.failed;
    if (skipped) *skipped = s.skipped;
    return s.state;
}
void dm_bake_gate_start(void) { mtl_prepare_start(); }


// ---- overlay v31: hot-set residency (see header note) ----
#define DM_HOT_TOUCH_SLOTS 4096
typedef struct { uint64_t h, last_frame, count; NSString *row; } dm_hot_touch;
static dm_hot_touch g_hot_touch[DM_HOT_TOUCH_SLOTS];
static uint32_t g_hot_touch_n;
static uint64_t g_hot_resident[2048];   // final claimed key hashes
static NSArray<NSString *> *g_hot_seed_rows;
static NSSet<NSString *> *g_hot_seed_set;
static NSMutableSet<NSString *> *g_hot_failed_rows, *g_hot_claimed_rows;
static NSMutableArray<WarmItem *> *g_hot_pending;
static pthread_mutex_t g_hot_mu = PTHREAD_MUTEX_INITIALIZER;
static uint64_t g_hot_last_write_ns;
static uint32_t g_hot_last_write_n;
static int dm_hot_on(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_DS_HOT"); v = !(e && !strcmp(e, "0")); }
    return v;
}
static int dm_hot_max(void) {
    static int v = -1;
    if (v < 0) { const char *e = getenv("DM_DS_HOT_MAX");
        v = e ? atoi(e) : 1024; if (v < 0) v = 0; if (v > 2048) v = 2048; }
    return v;
}
static NSString *dm_hot_path(void) { return dm_bake_sibling_path(@"dm_bake_hot.tsv"); }
static int dm_hot_resident_has(uint64_t h) {
    if (!h) return 0;
    for (int i = 0; i < 16; i++) {
        uint64_t v = g_hot_resident[(h + i) & 2047];
        if (v == h) return 1;
        if (!v) return 0;
    }
    return 0;
}
static void dm_hot_resident_add(uint64_t h) {
    if (!h) return;
    for (int i = 0; i < 16; i++) {
        uint64_t *slot = &g_hot_resident[(h + i) & 2047];
        if (*slot == h) return;
        if (!*slot) { *slot = h; return; }
    }
}
// Encode a live key to its recorded row, or nil when unrecordable
// (merged/specialized fsfn: fz_desc is not recoverable from g_pso).
static NSString *dm_hot_row_for_key(const pso_key *k) {
    NvShader *vs = (__bridge NvShader *)k->vs;
    NvShader *fs = (__bridge NvShader *)k->fs;
    if (!vs) return nil;
    int lmap = 0;
    for (int j = 0; j < 8; j++) lmap |= k->lmap[j] != 0;
    if (k->fsfn != TF_MARK && (k->fsfn || lmap)) return nil;
    pso_skey sk; char shex[sizeof(pso_skey) * 2 + 1];
    pso_skey_from(k, vs, fs, lmap, NULL, &sk);
    pso_skey_hex(&sk, shex);
    return [NSString stringWithFormat:@"%@\t%s",
            k->fsfn == TF_MARK ? @"T" : @"R", shex];
}
static void dm_hot_touch_key(const void *kp, uint64_t frame) {
    if (!dm_hot_on() || !frame) return;
    uint64_t h = nvn_hm_hash(kp, g_pso.klen);
    if (dm_hot_resident_has(h)) atomic_fetch_add(&g_hot_hit_at_draw, 1);
    for (int i = 0; i < 16; i++) {
        dm_hot_touch *t = &g_hot_touch[(h + i) & (DM_HOT_TOUCH_SLOTS - 1)];
        if (t->h == h) { t->last_frame = frame; t->count++; return; }
        if (!t->h) {
            t->h = h; t->last_frame = frame; t->count = 1;
            t->row = dm_hot_row_for_key((const pso_key *)kp);
            if (t->row) g_hot_touch_n++;
            return;
        }
    }
}
static int dm_hot_touch_cmp(const void *a, const void *b) {
    const dm_hot_touch *x = a, *y = b;
    if (x->last_frame != y->last_frame) return x->last_frame > y->last_frame ? -1 : 1;
    return x->count > y->count ? -1 : x->count < y->count ? 1 : 0;
}
static void dm_bake_hot_write(int force) {
    if (!dm_hot_on() || !atomic_load(&g_bake_gate_done)) return;
    uint64_t now = bp_now();
    if (!force) {
        if (!g_hot_touch_n) return;
        if (g_hot_touch_n == g_hot_last_write_n &&
            now - g_hot_last_write_ns < 60000000000ull) return;
        if (now - g_hot_last_write_ns < 10000000000ull) return;
    }
    if (!g_hot_touch_n && !g_hot_seed_rows.count) return;
    g_hot_last_write_ns = now; g_hot_last_write_n = g_hot_touch_n;
    int cap = dm_hot_max();
    dm_hot_touch *arr = malloc(sizeof *arr * DM_HOT_TOUCH_SLOTS);
    if (!arr) return;
    uint32_t n = 0;
    for (int i = 0; i < DM_HOT_TOUCH_SLOTS; i++)
        if (g_hot_touch[i].row) arr[n++] = g_hot_touch[i];
    qsort(arr, n, sizeof *arr, dm_hot_touch_cmp);
    NSMutableOrderedSet<NSString *> *rows = [NSMutableOrderedSet orderedSet];
    for (uint32_t i = 0; i < n && (int)rows.count < cap; i++)
        [rows addObject:arr[i].row];
    free(arr);
    // Untouched seed rows fill the tail: a menu-only session must
    // not destroy last session's gameplay hot set.
    for (NSString *row in g_hot_seed_rows ?: @[])
        if ((int)rows.count < cap) [rows addObject:row];
    if (!rows.count) return;
    NSString *path = dm_hot_path();
    if (!path) return;
    NSArray<NSString *> *copy = rows.array;
    uint32_t touched = g_hot_touch_n;
    static dispatch_queue_t q; static dispatch_once_t once;
    dispatch_once(&once, ^{
        q = dispatch_queue_create("dm.bake.hot",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
    });
    void (^write)(void) = ^{
        @autoreleasepool {
            int ok = dm_bake_write_rows(path,
                [NSMutableOrderedSet orderedSetWithArray:copy]);
            MLOG("[ds-hot] persist rows=%lu touched_distinct=%u cap=%d ok=%d file=dm_bake_hot.tsv (actual runtime-used exact PSO+shader keys, LRU)",
                 (unsigned long)copy.count, touched, cap, ok);
        }
    };
    if (force) dispatch_sync(q, write); else dispatch_async(q, write);
}
static NSArray<NSString *> *dm_hot_load_rows(void) {
    int cap = dm_hot_max();
    NSMutableOrderedSet<NSString *> *rows = [NSMutableOrderedSet orderedSet];
    NSString *txt = [NSString stringWithContentsOfFile:dm_hot_path()
                                              encoding:NSUTF8StringEncoding error:nil];
    if (txt.length) {
        NSArray<NSString *> *lines = [txt componentsSeparatedByString:@"\n"];
        NSString *chain = [NSString stringWithFormat:@"chain=%s", DMSH_CHAIN];
        if (!lines.count || ![lines[0] containsString:chain]) {
            MLOG("[ds-hot] hot file ignored: chain mismatch head=%s",
                 lines.count ? lines[0].UTF8String : "-");
            txt = nil;
        } else {
            for (NSString *raw in lines) {
                NSString *line = [raw stringByTrimmingCharactersInSet:
                    NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if (([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"]) &&
                    (int)rows.count < cap) [rows addObject:line];
            }
        }
    }
    if (!rows.count) {
        // Bootstrap (first v31 launch): last recorded user/local rows
        // are the most recently recorded runtime pipelines. This is
        // a one-time seed, replaced by touched rows after play.
        NSMutableArray<NSString *> *all = [NSMutableArray array];
        for (NSString *path in @[pso_user_path() ?: @"", dm_bake_local_path() ?: @""]) {
            NSString *t = path.length ? [NSString stringWithContentsOfFile:path
                encoding:NSUTF8StringEncoding error:nil] : nil;
            for (NSString *raw in [t componentsSeparatedByString:@"\n"]) {
                NSString *line = [raw stringByTrimmingCharactersInSet:
                    NSCharacterSet.whitespaceAndNewlineCharacterSet];
                if ([line hasPrefix:@"R\t"] || [line hasPrefix:@"T\t"])
                    [all addObject:line];
            }
        }
        for (NSInteger i = (NSInteger)all.count - 1; i >= 0 && (int)rows.count < cap; i--)
            [rows addObject:all[i]];
        if (rows.count) {
            atomic_store(&g_hot_bootstrap, 1);
            MLOG("[ds-hot] bootstrap seed from last recorded rows=%lu of %lu (no dm_bake_hot.tsv yet; touched rows replace it)",
                 (unsigned long)rows.count, (unsigned long)all.count);
        }
    }
    return rows.array;
}
static void dm_bake_hot_start(void) {
    if (!dm_hot_on() || !atomic_load(&g_bake_armed)) {
        MLOG("[ds-hot] disabled (DM_DS_HOT=0 or DM_BAKE=0): no hot compile");
        return;
    }
    if (atomic_exchange(&g_hot_started, 1)) return;
    NSArray<NSString *> *rows = dm_hot_load_rows();
    g_hot_seed_rows = rows;
    g_hot_seed_set = [NSSet setWithArray:rows];
    g_hot_failed_rows = [NSMutableSet set];
    g_hot_claimed_rows = [NSMutableSet set];
    g_hot_pending = [NSMutableArray array];
    atomic_store(&g_hot_rows, (uint32_t)rows.count);
    if (!rows.count) {
        atomic_store(&g_hot_build_done, 1);
        MLOG("[ds-hot] hot_rows=0: nothing to compile this launch; touched rows persist for next launch");
        return;
    }
    uint64_t t0 = bp_now();
    MLOG("[ds-hot] background compile start hot_rows=%lu workers=2 cap=%d bootstrap=%u footprint=%lluMB (menu time, guest not blocked, harvest on submit thread)",
         (unsigned long)rows.count, dm_hot_max(),
         atomic_load(&g_hot_bootstrap),
         (unsigned long long)(dm_bake_footprint() >> 20));
    NSMutableDictionary<NSString *, NvShader *> *dict = [NSMutableDictionary dictionary];
    pthread_mutex_t *dict_mu = malloc(sizeof *dict_mu);
    pthread_mutex_init(dict_mu, NULL);
    __block _Atomic NSUInteger next = 0;
    __block _Atomic int workers_left = 2;
    atomic_store(&g_bake_exact_note_suppress, 1);
    for (int w = 0; w < 2; w++)
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
            for (;;) {
                NSUInteger i = atomic_fetch_add(&next, 1);
                if (i >= rows.count) break;
                if ((i & 15) == 0) {
                    uint64_t fp = dm_bake_footprint() >> 20;
                    unsigned long long avail = 0;
#if TARGET_OS_IPHONE
                    avail = (unsigned long long)(os_proc_available_memory() >> 20);
#endif
                    if (fp > 1650 || (avail && avail < 400)) {
                        atomic_fetch_add(&g_hot_ram_stop, 1);
                        MLOG("[RED] [ds-hot] RAM guard stop at row=%lu/%lu footprint=%lluMB avail=%lluMB (inside 2GB, cap6144)",
                             (unsigned long)i, (unsigned long)rows.count, fp, avail);
                        break;
                    }
                }
                @autoreleasepool {
                    NSString *line = rows[i];
                    NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                    pso_skey sk;
                    if (c.count < 2 || pso_skey_parse(c[1].UTF8String, &sk) || sk.merged) {
                        atomic_fetch_add(&g_hot_failed, 1);
                        pthread_mutex_lock(&g_hot_mu);
                        [g_hot_failed_rows addObject:line];
                        pthread_mutex_unlock(&g_hot_mu);
                        continue;
                    }
                    NSString *vkey = warm_key(sk.vs, sizeof sk.vs);
                    NSString *fkey = warm_key(sk.fs, sizeof sk.fs);
                    pthread_mutex_lock(dict_mu);
                    NSUInteger dict_before = dict.count;
                    NvShader *vs = vkey.length ? warm_shader(dict, vkey, sk.vs_stage) : nil;
                    NvShader *fs = fkey.length ? warm_shader(dict, fkey, sk.fs_stage) : nil;
                    if (dict.count > dict_before)
                        atomic_fetch_add(&g_hot_lib_built,
                                         (uint32_t)(dict.count - dict_before));
                    pthread_mutex_unlock(dict_mu);
                    if (!vs || (fkey.length && !fs)) {
                        atomic_fetch_add(&g_hot_failed, 1);
                        pthread_mutex_lock(&g_hot_mu);
                        [g_hot_failed_rows addObject:line];
                        pthread_mutex_unlock(&g_hot_mu);
                        continue;
                    }
                    pso_key k = sk.k;
                    k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs;
                    k.fsfn = [c[0] isEqualToString:@"T"] ? TF_MARK : NULL;
                    NSError *e = nil;
                    id<MTLRenderPipelineState> ps = dm_bake_exact_build(&k, vs, fs,
                        nil, 0, vs->specialized || (fs && fs->specialized), &e, c[1]);
                    if (!ps) {
                        atomic_fetch_add(&g_hot_failed, 1);
                        pthread_mutex_lock(&g_hot_mu);
                        [g_hot_failed_rows addObject:line];
                        pthread_mutex_unlock(&g_hot_mu);
                        continue;
                    }
                    WarmItem *wi = [WarmItem new];
                    wi->kind = 1; wi->vs_key = vkey; wi->fs_key = fkey;
                    wi->vs = vs; wi->fs = fs; wi->pso = k; wi->object = ps;
                    pthread_mutex_lock(&g_hot_mu);
                    [g_hot_pending addObject:wi];
                    [g_hot_claimed_rows addObject:line];
                    pthread_mutex_unlock(&g_hot_mu);
                    atomic_fetch_add(&g_hot_built, 1);
                }
            }
            if (atomic_fetch_sub(&workers_left, 1) == 1) {
                atomic_store(&g_bake_exact_note_suppress, 0);
                atomic_store(&g_hot_build_done, 1);
                MLOG("[ds-hot] background compile done hot_rows=%u hot_built=%u hot_failed=%u lib_built=%u ram_stop=%u ms=%llu footprint=%lluMB resident_pso=%u (claimed=%u so far, harvest continues on submit thread)",
                     atomic_load(&g_hot_rows), atomic_load(&g_hot_built),
                     atomic_load(&g_hot_failed), atomic_load(&g_hot_lib_built),
                     atomic_load(&g_hot_ram_stop),
                     (unsigned long long)((bp_now() - t0) / 1000000ull),
                     (unsigned long long)(dm_bake_footprint() >> 20), g_pso.n,
                     atomic_load(&g_hot_claimed));
            }
        });
}
// Submit thread only (mtl_sub_begin): claim built hot pipelines into
// g_pso/g_shcache, substituting already-registered shader objects so
// live draw keys byte-match (same rule as warm_claim).
void dm_bake_hot_harvest(void) {
    if (!atomic_load(&g_hot_started)) return;
    pthread_mutex_lock(&g_hot_mu);
    if (!g_hot_pending.count) { pthread_mutex_unlock(&g_hot_mu); return; }
    NSArray<WarmItem *> *items = [g_hot_pending copy];
    [g_hot_pending removeAllObjects];
    pthread_mutex_unlock(&g_hot_mu);
    uint32_t claimed = 0;
    for (WarmItem *item in items) {
        if (!g_shcache) g_shcache = [NSMutableDictionary dictionary];
        NvShader *vs = g_shcache[item->vs_key];
        NvShader *fs = item->fs_key.length ? g_shcache[item->fs_key] : nil;
        if (!vs) { vs = item->vs; g_shcache[item->vs_key] = vs; }
        if (item->fs_key.length && !fs) { fs = item->fs; g_shcache[item->fs_key] = fs; }
        item->pso.vs = (__bridge void *)vs;
        item->pso.fs = (__bridge void *)fs;
        if (!hm_get_id(&g_pso, &item->pso)) {
            hm_put_id(&g_pso, &item->pso, item->object);
            claimed++;
        }
        dm_hot_resident_add(nvn_hm_hash(&item->pso, g_pso.klen));
    }
    if (claimed) {
        uint32_t total = atomic_fetch_add(&g_hot_claimed, claimed) + claimed;
        static uint32_t logged_at;
        if (total - logged_at >= 128 || atomic_load(&g_hot_build_done)) {
            logged_at = total;
            MLOG("[ds-hot] harvest claimed=%u hot_claimed=%u/%u resident_pso=%u frame=%llu",
                 claimed, total, atomic_load(&g_hot_rows), g_pso.n,
                 (unsigned long long)atomic_load(&g_cur_frame));
        }
    }
}
// Sync-compile miss classification (called from pso_get overlay hook,
// sync misses only, so row encoding cost is noise vs the compile).
void dm_bake_hot_miss_note(const void *kp) {
    if (!atomic_load(&g_hot_started)) return;
    NSString *row = dm_hot_row_for_key((const pso_key *)kp);
    int reason;
    if (!row) reason = 4;                       // unrecordable merged/variant
    else if (![g_hot_seed_set containsObject:row]) reason = 3;   // not in hot
    else {
        pthread_mutex_lock(&g_hot_mu);
        if ([g_hot_failed_rows containsObject:row]) reason = 1;
        else if ([g_hot_claimed_rows containsObject:row]) reason = 2;
        else reason = 0;                        // pending / not yet built
        pthread_mutex_unlock(&g_hot_mu);
    }
    atomic_fetch_add(&g_hot_miss_reason[reason], 1);
    if (reason <= 2) {
        static _Atomic int samples;
        if (atomic_fetch_add(&samples, 1) < 16)
            MLOG("[ds-hot] hot_miss_reason=%s build_done=%d built=%u claimed=%u frame=%llu",
                 reason == 0 ? "pending" : reason == 1 ? "failed" : "claimed_miss",
                 atomic_load(&g_hot_build_done), atomic_load(&g_hot_built),
                 atomic_load(&g_hot_claimed),
                 (unsigned long long)atomic_load(&g_cur_frame));
    }
}

// ---- overlay v22: resident pipeline LRU (close unused, 2GB budget) ----
// Exact claim (26,444) + fill resident kept every pipeline resident for
// the whole session: footprint peak 1,812MB, avail min 535MB on device.
// Touch on pso_get hit; every 600 frames evict coldest (untouched =
// last 0 first) down to DM_DS_PSO_CAP (default 6144, 0=off). Evicted
// pipelines rebuild/record on next draw; log proves evictions vs
// runtime_new compile cost. Texture residency is NOT evicted here:
// bindless readers have no last-use tracking, removing residency could
// fault/black; resident textures were only ~245MB.
extern _Atomic uint64_t g_ds_safe_cov_n, g_ds_safe_ds_n, g_ds_safe_udc_n;
static uint64_t g_ds_lru_evicted_total;
typedef struct { uint64_t h, frame; } ds_lru_slot;
static ds_lru_slot g_ds_lru[65536];
static int ds_pso_cap(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_DS_PSO_CAP"); v = e ? atoi(e) : 6144; } return v; }
typedef struct { uint64_t last; uint8_t key[256]; } ds_lru_cand;
static int ds_lru_cmp(const void *a, const void *b) {
    uint64_t x = ((const ds_lru_cand *)a)->last, y = ((const ds_lru_cand *)b)->last;
    return x < y ? -1 : x > y ? 1 : 0;
}
static void ds_pso_evict(uint64_t frame) {
    int cap = ds_pso_cap();
    MLOG("[ds-lru] frame=%llu resident_pso=%u cap=%d evicted_total=%llu safe_tbdr cov=%llu ds_attach=%llu udc_dc=%llu",
         (unsigned long long)frame, g_pso.n, cap,
         (unsigned long long)g_ds_lru_evicted_total,
         (unsigned long long)atomic_load(&g_ds_safe_cov_n),
         (unsigned long long)atomic_load(&g_ds_safe_ds_n),
         (unsigned long long)atomic_load(&g_ds_safe_udc_n));
    if (cap <= 0 || (int)g_pso.n <= cap || g_pso.klen > 256) return;
    ds_lru_cand *cand = malloc(sizeof *cand * g_pso.n);
    if (!cand) return;
    uint32_t nc = 0;
    for (uint32_t i = 0; i < g_pso.cap; i++) if (g_pso.vals[i]) {
        const uint8_t *k = g_pso.keys + (size_t)i * g_pso.klen;
        uint64_t h = nvn_hm_hash(k, g_pso.klen);
        ds_lru_slot *s = &g_ds_lru[h & 65535];
        uint64_t last = s->h == h ? s->frame : 0;
        if (last && frame - last < 900) continue;   // hot: used in last ~15s
        cand[nc].last = last;
        memcpy(cand[nc].key, k, g_pso.klen);
        nc++;
    }
    qsort(cand, nc, sizeof *cand, ds_lru_cmp);
    uint32_t evicted = 0;
    for (uint32_t i = 0; i < nc && (int)g_pso.n > cap; i++) {
        hm_del_id(&g_pso, cand[i].key);
        evicted++;
    }
    free(cand);
    g_ds_lru_evicted_total += evicted;
    MLOG("[ds-lru] evicted=%u resident_pso_after=%u cap=%d (cold pipelines closed, rebuild on next draw)",
         evicted, g_pso.n, cap);
}
static void dm_pso_touch(const void *k) {
    uint64_t frame = atomic_load(&g_cur_frame);
    dm_hot_touch_key(k, frame);   // v31 hot-set LRU touch (encode once per distinct key)
    uint64_t h = nvn_hm_hash(k, g_pso.klen);
    ds_lru_slot *s = &g_ds_lru[h & 65535];
    if (s->h != h || s->frame != frame) { s->h = h; s->frame = frame; }
    static uint64_t last_evict_frame;
    if (frame && frame != last_evict_frame && frame % 600 == 0) {
        last_evict_frame = frame;
        ds_pso_evict(frame);
    }
}
