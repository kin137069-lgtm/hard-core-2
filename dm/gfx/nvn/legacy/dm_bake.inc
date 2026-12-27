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
// descriptors cannot be enumerated from the bundled data — a pso_key also
// carries the draw's attachment formats, blend, vertex layout, topology and
// samples, which exist only at draw time, and shader_pairs.tsv for this
// title is cover/padding pairs (every vertex shader against two cover pixel
// shaders), not the game's real program combinations. So the bake builds
//   1. every shader function in shader_map.tsv (this title: 3,099 =
//      391 vertex + 2,708 pixel, 0 compute), loaded and validated through
//      the same shader_load the draws use (fn, plus fn_d/fn_u/tf_fn where
//      the reflection carries them), then released; and
//   2. every derivable pipeline descriptor: each shader_pairs.tsv pair
//      (782) in both vertex depth entries (entry and entry_z, because the
//      game's depth mode is only known after it starts) with one canonical
//      base state (RGBA16F colour — this title's main target —
//      Depth32Float_Stencil8, 1 sample, triangle, no blend), compiled
//      through nvn_cached_render_specialized so the binary archive
//      (nvn_pipeline_cache.m) captures it, then released; and
//   3. the recorded exact descriptors (seed pso_manifest.tsv + this
//      device's pso_user.tsv) through the existing warm_worker, whose
//      objects are discarded instead of claimed resident when the bake is
//      armed — the archive holds them, a later draw is an archive hit.
// A canonical base whose state differs from a later draw is an archive
// miss at that draw and compiles on demand exactly as before; the bake
// never changes a descriptor a draw asks for.
//
// RAM: bake objects are NOT kept resident. Shader/pipeline objects live in
// bake-local dictionaries cleared at the end of the run; only the on-disk
// MTLBinaryArchive (keyed by device/OS/chain/module identity in
// nvn_pipeline_cache.m) and the checkpoint below persist. phys_footprint is
// logged before/during/after the bake and in the periodic memory line.
// Exception: recorded exact warm objects are claimed resident (old warm
// behaviour) when the archive save is NOT verified, because discarding
// them on a failed save is exactly the runtime-recompile lag below.
//
// Proven causes of the 2026-12-27 cambao lag (log.txt, overlay 13):
//  1. Archive serialize is poisoned by stage-less pipelines:
//     "[pipeline-cache] persistence failed ... missing 'vertex' stage in
//     pipeline no. '500'" during the canonical bake (saved stuck at 376
//     of added=936, then 1734 by frame 7200), and "expecting 'fragment'
//     stage" in runtime-only sessions (fragment-less depth pipelines;
//     48 of the 2478 seed rows are fragment-less). write_failed is a
//     sticky latch in nvn_pipeline_cache.m: once set, flush and the
//     scheduled save never run again that process. So: flush+verify in
//     small batches, quarantine the suspect batch for the next launch
//     (built direct, no archive capture), and never feed fragment-less
//     exact rows to the archive-bound warm list.
//  2. Runtime exact pipelines were recorded NOWHERE: the pinned classic
//     engine's pso_user_record is a no-op stub, so pso_user.tsv never
//     existed ("user list not yet" + warm known=0 every session; the
//     seed manifest ships as .gz, which warm_worker does not read).
//     Exact descriptors therefore recompiled at runtime every launch
//     (misses to 2517). Fix below: poll g_pso on the submit thread,
//     persist exact rows atomically to pso_user.tsv (warm replays them
//     in the gate next launch, counted in gate progress) and
//     stage-less/TF rows to dm_bake_exact_local.tsv (replayed direct
//     in the gate, counted in bake progress, no archive poison).
//  3. Checkpoint/archive inconsistency: checkpoint said 4663 ok while
//     the archive held 376, so a same-identity launch skipped the bake
//     and still missed at runtime. Canonical checkpoint skips are now
//     trusted only with an archive-verified marker from the last run.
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
static _Atomic int g_bake_armed;
static void dm_bake_arm(void) { atomic_store(&g_bake_armed, dm_bake_enabled()); }

static uint64_t dm_bake_footprint(void) {
    task_vm_info_data_t info; mach_msg_type_number_t n = TASK_VM_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return info.phys_footprint;
}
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
}
static void dm_bake_record_poll(unsigned long long frame);
static int dm_bake_archive_flush(const char *why);
static _Atomic int g_bake_gate_done, g_bake_archive_dead, g_bake_archive_verified;
static void dm_bake_ram_log(unsigned long long frame) {
    // Recording poll first (own throttle/thread check inside); the RAM
    // line itself is throttled so the 60-frame cadence from
    // dm_ds_log_frame does not flood the log.
    dm_bake_record_poll(frame);
    static _Atomic unsigned long long last_ram_frame;
    unsigned long long last = atomic_load(&last_ram_frame);
    if (frame && last && frame - last < 300) return;
    atomic_store(&last_ram_frame, frame);
    dm_bake_ram("run", frame);
}

// Recorded warm objects: claimed resident on the old path. With the bake
// armed the decision is deferred until the gate ends and the archive
// save is verified: verified -> discard (archive holds them, RAM saved);
// not verified -> claim resident into g_pso/g_shcache so runtime draws
// hit them instead of recompiling (the 2026-12-27 defect). Deferral
// holds the warm objects through the bake; count/footprint are logged.
static void dm_bake_warm_drain(void) {
    if (!atomic_load(&g_bake_armed)) { warm_claim(); return; }
    if (!atomic_load(&g_bake_gate_done)) return;   // defer: save not verified yet
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    if (atomic_load(&g_bake_archive_verified) && cs.added > 0 && cs.saved == cs.added && !cs.write_failed) {
        if (!atomic_exchange_explicit(&g_warm_ready, 0, memory_order_acq_rel)) return;
        os_unfair_lock_lock(&g_warm_lock);
        unsigned long n = (unsigned long)g_warm_items.count;
        [g_warm_items removeAllObjects];
        os_unfair_lock_unlock(&g_warm_lock);
        if (n) MLOG("[bake] discarded %lu recorded warm objects instead of keeping them resident "
                    "(archive save verified saved=%llu)", n, (unsigned long long)cs.saved);
        return;
    }
    unsigned long n = 0;
    os_unfair_lock_lock(&g_warm_lock);
    n = g_warm_items ? (unsigned long)g_warm_items.count : 0;
    os_unfair_lock_unlock(&g_warm_lock);
    if (n) MLOG("[bake] archive save NOT verified (added=%llu saved=%llu write_failed=%d): "
                "claiming %lu recorded warm objects resident instead of discarding them "
                "footprint=%lluMB", (unsigned long long)cs.added, (unsigned long long)cs.saved,
                cs.write_failed, n, (unsigned long long)(dm_bake_footprint() >> 20));
    warm_claim();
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
static NSString *dm_bake_identity(NSString *pairs_path) {
    char osbuild[128] = {0}; size_t size = sizeof osbuild;
    sysctlbyname("kern.osversion", osbuild, &size, NULL, 0);
    NSString *raw = [NSString stringWithFormat:@"bake-v2\t%s\t%s\t%llu\t%s\t%@\t%@",
        DMSH_CHAIN, g_dev.name.UTF8String ?: "unknown",
        (unsigned long long)g_dev.registryID, osbuild,
        dm_bake_digest([NSData dataWithContentsOfFile:g_shmap_path]),
        dm_bake_digest([NSData dataWithContentsOfFile:pairs_path])];
    return dm_bake_digest([raw dataUsingEncoding:NSUTF8StringEncoding]);
}

// ---- archive save reliability: batch flush, verify, quarantine ----
// nvn_cache_flush already saves atomically (temp + fsync + rename +
// dir fsync, previous archive retained on failure). What was missing:
// flushing only every 512 items, never verifying saved==added, and no
// record of which batch poisoned serialize. Suspects are canonical
// items built since the last verified flush (pushed after their archive
// add, so a verified flush provably covers every suspect it clears).
static pthread_mutex_t g_bake_flush_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t g_bake_suspect_mu = PTHREAD_MUTEX_INITIALIZER;
static NSMutableArray<NSString *> *g_bake_suspects;
static NSMutableSet<NSString *> *g_bake_quarantine;
static NSString *g_bake_identity_cached;
static _Atomic uint32_t g_bake_can_done, g_bake_flush_n;
static uint64_t g_bake_flush_ms_total;
static NSString *dm_bake_sibling_path(NSString *name) {
    const char *save = getenv("DM_SAVE");
    if (!save || !*save) return nil;
    return [[@(save) stringByDeletingLastPathComponent] stringByAppendingPathComponent:name];
}
static void dm_bake_suspect_note(NSString *item, NSString *detail) {
    pthread_mutex_lock(&g_bake_suspect_mu);
    if (!g_bake_suspects) g_bake_suspects = [NSMutableArray array];
    if (g_bake_suspects.count < 1024)
        [g_bake_suspects addObject:[NSString stringWithFormat:@"%@\t%@", item, detail]];
    pthread_mutex_unlock(&g_bake_suspect_mu);
}
static void dm_bake_quarantine_load(NSString *identity) {
    g_bake_quarantine = [NSMutableSet set];
    NSString *path = dm_bake_sibling_path(@"dm_bake_quarantine.tsv");
    NSString *old = path ? [NSString stringWithContentsOfFile:path
                              encoding:NSUTF8StringEncoding error:nil] : nil;
    if (!old.length) return;
    NSArray<NSString *> *lines = [old componentsSeparatedByString:@"\n"];
    if (!lines.count || ![lines[0] isEqualToString:[@"# identity\t" stringByAppendingString:identity]]) {
        MLOG("[bake] quarantine identity changed: ignoring %lu old suspect items",
             (unsigned long)lines.count);
        return;
    }
    for (NSString *line in lines)
        if ([line hasPrefix:@"P:"]) [g_bake_quarantine addObject:line];
    if (g_bake_quarantine.count)
        MLOG("[bake] quarantine: %lu canonical items from the batch that poisoned "
             "archive serialize will build direct (no archive capture)",
             (unsigned long)g_bake_quarantine.count);
}
static void dm_bake_quarantine_save(NSArray<NSString *> *suspects) {
    NSString *path = dm_bake_sibling_path(@"dm_bake_quarantine.tsv");
    if (!path || !g_bake_identity_cached) return;
    NSMutableSet<NSString *> *items = [NSMutableSet setWithSet:g_bake_quarantine ?: [NSSet set]];
    for (NSString *s in suspects) {
        NSString *item = [s componentsSeparatedByString:@"\t"].firstObject;
        if ([item hasPrefix:@"P:"]) [items addObject:item];
    }
    if (!items.count) return;
    NSMutableString *out = [NSMutableString stringWithFormat:@"# identity\t%@\n", g_bake_identity_cached];
    for (NSString *item in [items.allObjects sortedArrayUsingSelector:@selector(compare:)])
        [out appendFormat:@"%@\n", item];
    NSString *tmp = [path stringByAppendingString:@".tmp"];
    if ([out writeToFile:tmp atomically:NO encoding:NSUTF8StringEncoding error:nil] &&
        rename(tmp.fileSystemRepresentation, path.fileSystemRepresentation) == 0)
        MLOG("[bake] quarantine saved: %lu suspect canonical items for next launch",
             (unsigned long)items.count);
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
    if (cs.write_failed && !atomic_exchange(&g_bake_archive_dead, 1)) {
        pthread_mutex_lock(&g_bake_suspect_mu);
        NSArray<NSString *> *suspects = g_bake_suspects ? [g_bake_suspects copy] : @[];
        pthread_mutex_unlock(&g_bake_suspect_mu);
        MLOG("[RED] [bake] archive write_failed at %s flush: added=%llu saved=%llu "
             "hits=%llu misses=%llu bypassed=%llu; serialize was poisoned by one of "
             "%lu canonical items since the last verified flush (stage-less "
             "pipeline in the archive); later saves are latched off this process, "
             "recorded exact rows + resident claim carry persistence",
             why, (unsigned long long)cs.added, (unsigned long long)cs.saved,
             (unsigned long long)cs.hits, (unsigned long long)cs.misses,
             (unsigned long long)cs.bypassed, (unsigned long)suspects.count);
        NSUInteger shown = 0;
        for (NSString *s in suspects) {
            if (shown++ >= 70) { MLOG("[bake] archive-poison suspects truncated at 70"); break; }
            MLOG("[bake] archive-poison suspect %s", s.UTF8String);
        }
        dm_bake_quarantine_save(suspects);
    } else if (verified) {
        pthread_mutex_lock(&g_bake_suspect_mu);
        [g_bake_suspects removeAllObjects];
        pthread_mutex_unlock(&g_bake_suspect_mu);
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

// Direct pipeline build with NO archive capture (quarantined canonical
// items, stage-less/TF exact rows, canonical items after the archive
// latch died). Mirrors pso_build's non-point vertex substitution; the
// AO primitive-id retry stays in pso_build for archive-bound rows.
static id<MTLRenderPipelineState> dm_bake_direct_build(pso_key *k, NvShader *vs,
                                                       NvShader *fs, NSError **error) {
    MTLRenderPipelineDescriptor *d = pso_desc(k, vs, fs, nil, 0);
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

// ---- runtime exact-pipeline recording (pso_user_record is a stub) ----
// Poll g_pso on the submit thread only (insert/grow there would race a
// foreign-thread iteration). Rows are deduped against both files and
// rewritten atomically (temp + fsync + rename + dir fsync) only when
// new rows appear. Caps bound RAM/disk; DM_BAKE_RECORD=0 disables.
#define DM_BAKE_RECORD_MAX_ROWS 16384
static NSMutableOrderedSet<NSString *> *g_rec_user_rows, *g_rec_local_rows;
static NSMutableSet<NSString *> *g_rec_seen;
static int g_rec_loaded, g_rec_failed;
static uint64_t g_rec_last_poll_ns, g_rec_last_n, g_rec_unrecordable, g_rec_dropped;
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
static void dm_bake_record_poll(unsigned long long frame) {
    const char *e = getenv("DM_BAKE_RECORD");
    if (e && !strcmp(e, "0")) return;
    if (atomic_load(&g_bake_armed) && !atomic_load(&g_bake_gate_done)) return;   // gate owns g_pso until boot
    if (atomic_load(&g_sub_thread_set) && !on_sub_thread()) return;   // cond-note cadence retries on submit thread
    uint64_t now = bp_now();
    // g_pso only grows; no growth = no new exact rows. Small growth is
    // batched for 2 s so the poll itself never becomes a frame spike.
    if (g_rec_loaded && (uint64_t)g_pso.n == g_rec_last_n) return;
    if (g_rec_last_poll_ns && now - g_rec_last_poll_ns < 2000000000ull &&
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
        NSUInteger new_user = 0, new_local = 0;
        char shex[sizeof(pso_skey) * 2 + 1];
        for (uint32_t i = 0; i < g_pso.cap; i++) {
            if (!g_pso.vals[i]) continue;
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
            if (dst.count >= DM_BAKE_RECORD_MAX_ROWS) { g_rec_dropped++; continue; }
            [dst addObject:row];
            if (dst == g_rec_user_rows) new_user++; else new_local++;
        }
        if (new_user || new_local) {
            // Atomic rewrite + fsync off the submit thread (serial queue,
            // last write wins); a kill mid-write keeps the previous file.
            static dispatch_queue_t write_q;
            static dispatch_once_t once;
            dispatch_once(&once, ^{
                write_q = dispatch_queue_create("dm.bake.record",
                    dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
            });
            NSArray<NSString *> *user_copy = new_user ? g_rec_user_rows.array : nil;
            NSArray<NSString *> *local_copy = new_local ? g_rec_local_rows.array : nil;
            NSString *user_path = pso_user_path(), *local_path = dm_bake_local_path();
            MLOG("[bake-record] frame=%llu g_pso=%u new_user=%lu new_local=%lu "
                 "total_user=%lu total_local=%lu unrecordable_merged=%llu dropped_cap=%llu",
                 frame, g_pso.n, (unsigned long)new_user, (unsigned long)new_local,
                 (unsigned long)g_rec_user_rows.count, (unsigned long)g_rec_local_rows.count,
                 (unsigned long long)g_rec_unrecordable, (unsigned long long)g_rec_dropped);
            dispatch_async(write_q, ^{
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
    NSMutableSet<NSString *> *done_ok, *done_fail;
    NSFileHandle *file;
    pthread_mutex_t mu;
    _Atomic uint32_t built, failed, skipped, finished;
    _Atomic uint32_t sh_ok, sh_fail, sh_skip, can_ok, can_fail, can_skip;
    _Atomic uint32_t can_quar, can_direct, ex_ok, ex_fail;
    _Atomic uint32_t fail_logged;
    uint32_t since_sync;
    uint64_t t0;
} dm_bake_ctx;

// One finished item: counters, checkpoint append (fsync every 64), the
// shared prepare counters the progress screen reads, periodic RAM/flush.
static void dm_bake_finish(dm_bake_ctx *c, NSString *item, int result, NSString *why) {
    // result: 0 built, 1 failed, 2 skipped (checkpoint-verified)
    int canonical = [item hasPrefix:@"P:"];
    int exact_local = [item hasPrefix:@"X:"];
    if (result == 0) { atomic_fetch_add(&c->built, 1);
        atomic_fetch_add(exact_local ? &c->ex_ok : canonical ? &c->can_ok : &c->sh_ok, 1); }
    else if (result == 1) { atomic_fetch_add(&c->failed, 1); atomic_fetch_add(&g_prepare_failed, 1);
        atomic_fetch_add(exact_local ? &c->ex_fail : canonical ? &c->can_fail : &c->sh_fail, 1);
        if (atomic_fetch_add(&c->fail_logged, 1) < 8)
            MLOG("[bake] first-failure %s: %s", item.UTF8String,
                 (why ?: @"unknown").UTF8String); }
    else { atomic_fetch_add(&c->skipped, 1); atomic_fetch_add(&g_prepare_skipped, 1);
        atomic_fetch_add(canonical ? &c->can_skip : &c->sh_skip, 1); }
    uint32_t done = atomic_fetch_add(&g_prepare_done, 1) + 1;
    uint32_t fin = atomic_fetch_add(&c->finished, 1) + 1;
    // Exact-local rows have no archive to skip from: never checkpointed,
    // rebuilt in the gate every launch.
    if (result != 2 && !exact_local && c->file) {
        pthread_mutex_lock(&c->mu);
        NSString *line = result == 0
            ? [NSString stringWithFormat:@"ok\t%@\n", item]
            : [NSString stringWithFormat:@"fail\t%@\t%@\n", item,
               [[why ?: @"unknown" componentsSeparatedByCharactersInSet:
                 NSCharacterSet.whitespaceAndNewlineCharacterSet]
                componentsJoinedByString:@" "]];
        @try { [c->file writeData:[line dataUsingEncoding:NSUTF8StringEncoding]]; }
        @catch (NSException *e) { MLOG("[bake] checkpoint write failed: %s", e.reason.UTF8String); }
        if (++c->since_sync >= 64) { c->since_sync = 0; @try { [c->file synchronizeFile]; } @catch (NSException *e) {} }
        pthread_mutex_unlock(&c->mu);
    }
    if (canonical && result == 0 &&
        atomic_fetch_add(&g_bake_can_done, 1) % 64 == 63)
        dm_bake_archive_flush("batch");   // verify + bound poison batch to 64
    if (fin % 512 == 0) {
        MLOG("[bake] progress %u items (built=%u failed=%u skipped=%u) %.1fs",
             fin, atomic_load(&c->built), atomic_load(&c->failed),
             atomic_load(&c->skipped), (bp_now() - c->t0) / 1e9);
        dm_bake_ram("during", 0);
    }
    (void)done;
}
static int dm_bake_checkpointed(dm_bake_ctx *c, NSString *item) {
    // 0 not recorded, 1 recorded ok, 2 recorded fail
    pthread_mutex_lock(&c->mu);
    int r = [c->done_ok containsObject:item] ? 1 : [c->done_fail containsObject:item] ? 2 : 0;
    pthread_mutex_unlock(&c->mu);
    return r;
}

static int dm_bake_workers(void) {
    const char *e = getenv("DM_BAKE_WORKERS");
    int n = e ? atoi(e) : 0;
    if (n <= 0) { size_t sz = sizeof n; if (sysctlbyname("hw.activecpu", &n, &sz, NULL, 0) || n < 2) n = 2; }
    if (n > 4) n = 4;   // bound compiler + object RAM on a 4 GB phone
    return n;
}

// Vertex entry_z function for the depth-mode the guest has not chosen yet.
static id<MTLFunction> dm_bake_fn_z(NSString *key, NSMutableDictionary *cache, pthread_mutex_t *mu) {
    pthread_mutex_lock(mu); id<MTLFunction> have = cache[key]; pthread_mutex_unlock(mu);
    if (have) return have == NSNull.null ? nil : have;
    id<MTLFunction> fn = nil;
    @autoreleasepool {
        NSData *jd = nvn_shader_data(g_msl_dir,
            [NSString stringWithFormat:@"%@/%@_b.json", g_msl_dir, key]);
        NSDictionary *j = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
        NSString *entry = j[@"entry_z"];
        if (entry) {
            NSError *e = nil;
            id<MTLLibrary> lib = lib_from_file(
                [NSString stringWithFormat:@"%@/%@_b.metallib", g_msl_dir, key], &e);
            fn = lib ? [lib newFunctionWithName:entry] : nil;
            if (fn && fn.functionConstantsDictionary.count)
                fn = [lib newFunctionWithName:entry
                       constantValues:[MTLFunctionConstantValues new] error:&e];
        }
    }
    pthread_mutex_lock(mu); cache[key] = fn ?: NSNull.null; pthread_mutex_unlock(mu);
    return fn;
}

static void dm_bake_run(void) {
    if (!atomic_load(&g_bake_armed)) {
        MLOG("[bake] DM_BAKE=0: whole-set bake disabled, old warm/on-demand path "
             "(exact-pipeline recording still on unless DM_BAKE_RECORD=0)");
        atomic_store(&g_bake_gate_done, 1);
        return;
    }
    uint64_t t0 = bp_now();
    dm_bake_ram("before", 0);
    NSString *pairs_path = [g_shmap_path.stringByDeletingLastPathComponent
                            stringByAppendingPathComponent:@"shader_pairs.tsv"];
    // Enumerate the complete set from the bundled tables.
    NSArray<NSString *> *keys = [g_shmap.allKeys sortedArrayUsingSelector:@selector(compare:)];
    NSMutableArray<NSArray<NSString *> *> *pairs = [NSMutableArray array];
    NSMutableSet<NSString *> *seen_pairs = [NSMutableSet set];
    NSString *ptxt = [NSString stringWithContentsOfFile:pairs_path
                                               encoding:NSUTF8StringEncoding error:nil];
    for (NSString *raw in [ptxt componentsSeparatedByString:@"\n"]) {
        NSString *line = [raw stringByTrimmingCharactersInSet:
                          NSCharacterSet.whitespaceAndNewlineCharacterSet];
        if (!line.length || [line hasPrefix:@"#"] || [seen_pairs containsObject:line]) continue;
        NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
        if (c.count >= 2) { [seen_pairs addObject:line]; [pairs addObject:@[c[0], c[1]]]; }
    }
    // Recorded exact rows: user rows already warm-replayed before this
    // run (counted in gate progress by warm_worker); stage-less/TF local
    // rows replay in phase 3 below and are counted here.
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
    NSUInteger recorded_user = 0;
    {
        NSString *utxt = [NSString stringWithContentsOfFile:pso_user_path()
                                                   encoding:NSUTF8StringEncoding error:nil];
        for (NSString *raw in [utxt componentsSeparatedByString:@"\n"])
            if ([raw hasPrefix:@"R\t"]) recorded_user++;
    }
    uint32_t total = (uint32_t)(keys.count + pairs.count * 2 + exact_local.count);
    atomic_fetch_add(&g_prepare_total, total);
    if (atomic_load(&g_prepare_frontend)) atomic_store(&g_prepare_state, NVN_PREP_WORKING);
    MLOG("[bake] whole-set enumeration: %lu shaders from shader_map.tsv + %lu pairs x2 depth entries "
         "+ %lu recorded exact local (stage-less/TF, direct) = %u bake items; "
         "%lu recorded exact user rows already warm-replayed in this gate "
         "(exact draw descriptors are not enumerable from bundled data)",
         (unsigned long)keys.count, (unsigned long)pairs.count,
         (unsigned long)exact_local.count, total, (unsigned long)recorded_user);
    // Warm exact adds are already in the archive: flush+verify now, so a
    // poisoned warm row is proven before the canonical phase starts.
    dm_bake_archive_flush("warm-exact");

    dm_bake_ctx *ctxp = calloc(1, sizeof *ctxp);
    ctxp->done_ok = [NSMutableSet set]; ctxp->done_fail = [NSMutableSet set];
    pthread_mutex_init(&ctxp->mu, NULL); ctxp->t0 = t0;
    NSString *identity = dm_bake_identity(pairs_path);
    g_bake_identity_cached = identity;
    dm_bake_quarantine_load(identity);
    NSString *path = dm_bake_checkpoint_path();
    if (path) {
        NSString *old = [NSString stringWithContentsOfFile:path
                                                  encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSString *> *lines = [old componentsSeparatedByString:@"\n"];
        if (lines.count && [lines[0] isEqualToString:[@"# identity\t" stringByAppendingString:identity]]) {
            int archive_verified_marker = 0;
            for (NSString *line in lines) {
                NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                if (c.count >= 2 && [c[0] isEqualToString:@"ok"]) [ctxp->done_ok addObject:c[1]];
                else if (c.count >= 2 && [c[0] isEqualToString:@"fail"]) [ctxp->done_fail addObject:c[1]];
                else if ([line hasPrefix:@"# archive_verified"]) archive_verified_marker = 1;
                else if ([line hasPrefix:@"# archive_unverified"]) archive_verified_marker = 0;
            }
            MLOG("[bake] checkpoint resume: %lu ok + %lu failed already recorded for this identity "
                 "archive_verified_marker=%d",
                 (unsigned long)ctxp->done_ok.count, (unsigned long)ctxp->done_fail.count,
                 archive_verified_marker);
            if (!archive_verified_marker) {
                // Checkpoint ok != archive saved (2026-12-27: 4663 ok,
                // 376 saved). Canonical items must rebuild to re-add to
                // the archive; shader loads may still skip.
                NSMutableSet<NSString *> *can = [NSMutableSet set];
                for (NSString *item in ctxp->done_ok)
                    if ([item hasPrefix:@"P:"]) [can addObject:item];
                [ctxp->done_ok minusSet:can];
                if (can.count) MLOG("[bake] archive was not verified saved last run: "
                                    "rebuilding %lu canonical items instead of checkpoint-skipping them",
                                    (unsigned long)can.count);
            }
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        } else {
            if (old.length) MLOG("[bake] checkpoint identity changed (device/OS/chain/tables): rebuilding the set");
            [[NSString stringWithFormat:@"# identity\t%@\n", identity]
                writeToFile:path atomically:YES encoding:NSUTF8StringEncoding error:nil];
            ctxp->file = [NSFileHandle fileHandleForUpdatingAtPath:path];
            [ctxp->file seekToEndOfFile];
        }
        if (!ctxp->file) MLOG("[RED] [bake] checkpoint unavailable at %s: bake runs but cannot resume", path.UTF8String);
    } else MLOG("[RED] [bake] no DM_SAVE: checkpoint unavailable, bake runs but cannot resume");

    int workers = dm_bake_workers();
    NSMutableDictionary<NSString *, NvShader *> *keep = [NSMutableDictionary dictionary];
    pthread_mutex_t keep_mu = PTHREAD_MUTEX_INITIALIZER;
    NSMutableSet<NSString *> *cover_fs = [NSMutableSet set];
    for (NSArray<NSString *> *p in pairs) [cover_fs addObject:p[1]];

    // Phase 1: every shader function. Vertex + cover pixel shaders are kept
    // (bake-local) for phase 2; the rest are released as soon as validated.
    {
        __block _Atomic NSUInteger next = 0;
        dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++)
            dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                for (;;) {
                    NSUInteger i = atomic_fetch_add(&next, 1);
                    if (i >= keys.count) break;
                    prepare_foreground_wait();
                    @autoreleasepool {
                        NSString *key = keys[i];
                        NSString *item = [@"S:" stringByAppendingString:key];
                        int recorded = dm_bake_checkpointed(ctxp, item);
                        if (recorded) { dm_bake_finish(ctxp, item, recorded == 1 ? 2 : 1, @"recorded"); continue; }
                        int stage = stage_of(g_shmap[key]);
                        NvShader *sh = stage >= 0
                            ? shader_load([key stringByAppendingString:@"_b"], stage) : nil;
                        if (!sh || !sh->fn) {
                            dm_bake_finish(ctxp, item, 1,
                                [NSString stringWithFormat:@"shader_load stage=%d", stage]);
                            continue;
                        }
                        if (stage == 0 || [cover_fs containsObject:key]) {
                            pthread_mutex_lock(&keep_mu); keep[key] = sh; pthread_mutex_unlock(&keep_mu);
                        }
                        dm_bake_finish(ctxp, item, 0, nil);
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
    }
    MLOG("[bake] shader phase done: loaded=%u failed=%u skipped=%u kept-for-pipelines=%lu %.1fs",
         atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_fail), atomic_load(&ctxp->sh_skip),
         (unsigned long)keep.count, (bp_now() - t0) / 1e9);
    dm_bake_ram("after-shaders", 0);

    // Phase 2: every derivable pipeline descriptor (pairs x both depth
    // entries, canonical base state), captured by the binary archive.
    {
        g_pso_quiet = 1;   // canonical failures: counted, first 8 reasons logged
        NSMutableDictionary *fnz = [NSMutableDictionary dictionary];
        __block _Atomic NSUInteger next = 0;
        NSUInteger jobs = pairs.count * 2;
        dispatch_group_t g = dispatch_group_create();
        for (int w = 0; w < workers; w++)
            dispatch_group_async(g, dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                for (;;) {
                    NSUInteger i = atomic_fetch_add(&next, 1);
                    if (i >= jobs) break;
                    prepare_foreground_wait();
                    @autoreleasepool {
                        NSArray<NSString *> *pair = pairs[i / 2];
                        int depth_z = (int)(i % 2);
                        NSString *item = [NSString stringWithFormat:@"P:%@:%@:%d",
                                          pair[0], pair[1], depth_z];
                        int recorded = dm_bake_checkpointed(ctxp, item);
                        if (recorded) { dm_bake_finish(ctxp, item, recorded == 1 ? 2 : 1, @"recorded"); continue; }
                        pthread_mutex_lock(&keep_mu);
                        NvShader *vs = keep[pair[0]], *fs = keep[pair[1]];
                        pthread_mutex_unlock(&keep_mu);
                        // Resume path: the shader phase was checkpoint-skipped,
                        // so load just these two on demand.
                        if (!vs) vs = shader_load([pair[0] stringByAppendingString:@"_b"], 0);
                        if (!fs) fs = shader_load([pair[1] stringByAppendingString:@"_b"], 1);
                        if (!vs || !fs) { dm_bake_finish(ctxp, item, 1, @"pair shader load"); continue; }
                        pthread_mutex_lock(&keep_mu);
                        if (!keep[pair[0]]) keep[pair[0]] = vs;
                        if (!keep[pair[1]]) keep[pair[1]] = fs;
                        pthread_mutex_unlock(&keep_mu);
                        pso_key k; memset(&k, 0, sizeof k);
                        k.topology = MTLPrimitiveTopologyClassTriangle;
                        k.cfmt[0] = MTLPixelFormatRGBA16Float;
                        k.dfmt = k.sfmt = MTLPixelFormatDepth32Float_Stencil8;
                        k.samples = 1; k.chmask = 0xf;
                        // Through pso_build, the same path a real draw
                        // takes: it applies the non-point vertex variant
                        // (point_size beside triangle topology) and the
                        // primitive_id fallback. Calling pso_desc +
                        // the archive directly rejected all 1,564
                        // canonical pipelines on device (2026-12-27 log:
                        // misses=1564 added=0, gate failed=1564).
                        NSError *e = nil;
                        id<MTLRenderPipelineState> ps = nil;
                        // Quarantined suspects and, once the archive
                        // latch has died, every canonical item build
                        // direct: same compile warming, no archive
                        // capture, no further poisoning.
                        int quarantined = [g_bake_quarantine containsObject:item];
                        int direct = quarantined || atomic_load(&g_bake_archive_dead);
                        if (!depth_z) {
                            ps = direct ? dm_bake_direct_build(&k, vs, fs, &e)
                                        : pso_build(&k, vs, fs, nil, 0,
                                              vs->specialized || fs->specialized, &e);
                        } else {
                            MTLRenderPipelineDescriptor *d = pso_desc(&k, vs, fs, nil, 0);
                            id<MTLFunction> fz = d ? dm_bake_fn_z(pair[0], fnz, &keep_mu) : nil;
                            if (d && fz) {
                                d.vertexFunction = fz;
                                ps = direct ? [g_dev newRenderPipelineStateWithDescriptor:d error:&e]
                                            : nvn_cached_render_specialized(g_dev, d,
                                                  vs->specialized || fs->specialized, &e);
                                if (!ps && [e.localizedDescription containsString:@"point size"]) {
                                    // Non-point variant of entry_z from
                                    // the same compiled source library.
                                    NSError *ve = nil;
                                    if (nonpoint_vertex(vs, &ve) && vs->nonpoint_lib) {
                                        NSData *jd = nvn_shader_data(g_msl_dir,
                                            [NSString stringWithFormat:@"%@/%@_b.json", g_msl_dir, pair[0]]);
                                        NSDictionary *j = jd ? [NSJSONSerialization JSONObjectWithData:jd options:0 error:nil] : nil;
                                        id<MTLFunction> nz = j[@"entry_z"]
                                            ? [vs->nonpoint_lib newFunctionWithName:j[@"entry_z"]] : nil;
                                        if (nz) {
                                            d.vertexFunction = nz;
                                            ps = direct ? [g_dev newRenderPipelineStateWithDescriptor:d error:&e]
                                                        : nvn_cached_render_specialized(g_dev, d,
                                                              vs->specialized || fs->specialized, &e);
                                        }
                                    }
                                }
                            } else if (!e) e = [NSError errorWithDomain:@"DMBake" code:1
                                userInfo:@{NSLocalizedDescriptionKey: @"entry_z unavailable"}];
                        }
                        if (ps && quarantined) atomic_fetch_add(&ctxp->can_quar, 1);
                        else if (ps && direct) atomic_fetch_add(&ctxp->can_direct, 1);
                        else if (ps) dm_bake_suspect_note(item,
                            [NSString stringWithFormat:@"vs_spec=%d fs_spec=%d vfn=%s ffn=%s",
                             vs->specialized, fs->specialized,
                             vs->fn.name.UTF8String ?: "-", fs->fn.name.UTF8String ?: "-"]);
                        if (ps) dm_bake_finish(ctxp, item, 0, nil);
                        else dm_bake_finish(ctxp, item, 1,
                                 e.localizedDescription ?: @"descriptor rejected");
                        // ps released with the pool: archive keeps the binary,
                        // RAM does not keep the pipeline.
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        g_pso_quiet = 0;
        [fnz removeAllObjects];
    }

    // Phase 3: recorded exact stage-less/TF pipelines, built direct in
    // the gate every launch (no archive capture: they poison serialize,
    // proven above; no checkpoint skip: nothing persists them but this).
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
                            dm_bake_finish(ctxp, item, 1, @"exact-local row parse");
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
                            dm_bake_finish(ctxp, item, 1, @"exact-local shader load");
                            continue;
                        }
                        pso_key k = sk.k;
                        k.vs = (__bridge void *)vs; k.fs = (__bridge void *)fs;
                        k.fsfn = [c[0] isEqualToString:@"T"] ? TF_MARK : NULL;
                        NSError *e = nil;
                        id<MTLRenderPipelineState> ps = dm_bake_direct_build(&k, vs, fs, &e);
                        if (ps) dm_bake_finish(ctxp, item, 0, nil);
                        else dm_bake_finish(ctxp, item, 1,
                                 e.localizedDescription ?: @"exact-local descriptor rejected");
                    }
                }
            });
        dispatch_group_wait(g, DISPATCH_TIME_FOREVER);
        g_pso_quiet = 0;
        [dict removeAllObjects];
        MLOG("[bake] exact-local phase done: ok=%u failed=%u of %lu recorded stage-less/TF rows",
             atomic_load(&ctxp->ex_ok), atomic_load(&ctxp->ex_fail),
             (unsigned long)exact_local.count);
    }

    // Release every bake object before the guest starts.
    unsigned long kept = (unsigned long)keep.count;
    [keep removeAllObjects];
    int archive_verified = dm_bake_archive_flush("gate-end");
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    if (ctxp->file) {
        // Last marker wins on resume: canonical checkpoint skips are
        // trusted next launch only if this run proved the save.
        NSString *marker = [NSString stringWithFormat:
            archive_verified ? @"# archive_verified\tadded=%llu\tsaved=%llu\n"
                             : @"# archive_unverified\tadded=%llu\tsaved=%llu\twrite_failed=%d\n",
            (unsigned long long)cs.added, (unsigned long long)cs.saved, cs.write_failed];
        @try {
            [ctxp->file writeData:[marker dataUsingEncoding:NSUTF8StringEncoding]];
            [ctxp->file synchronizeFile]; [ctxp->file closeFile];
        } @catch (NSException *e) {}
    }
    MLOG("[bake] done total=%u shaders ok=%u failed=%u skipped=%u "
         "canonical ok=%u failed=%u skipped=%u quarantined=%u direct=%u "
         "exact-local ok=%u failed=%u recorded-user=%lu "
         "released %lu bake shaders, resident shader cache=%lu c1_alloc=%lluMB "
         "archive hits=%llu misses=%llu added=%llu saved=%llu write_failed=%d "
         "archive_verified=%d flushes=%u flush_ms_total=%llu %.1fs",
         total, atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_fail),
         atomic_load(&ctxp->sh_skip), atomic_load(&ctxp->can_ok),
         atomic_load(&ctxp->can_fail), atomic_load(&ctxp->can_skip),
         atomic_load(&ctxp->can_quar), atomic_load(&ctxp->can_direct),
         atomic_load(&ctxp->ex_ok), atomic_load(&ctxp->ex_fail),
         (unsigned long)recorded_user, kept,
         (unsigned long)(g_shcache ? g_shcache.count : 0),
         (unsigned long long)(g_c1_alloc_bytes >> 20),
         cs.hits, cs.misses, cs.added, cs.saved, cs.write_failed,
         archive_verified, atomic_load(&g_bake_flush_n),
         (unsigned long long)g_bake_flush_ms_total, (bp_now() - t0) / 1e9);
    dm_bake_ram("after", 0);
    atomic_store(&g_bake_gate_done, 1);   // warm drain may now decide claim vs discard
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
