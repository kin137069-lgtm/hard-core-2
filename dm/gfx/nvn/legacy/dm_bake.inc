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
static void dm_bake_ram_log(unsigned long long frame) { dm_bake_ram("run", frame); }

// Recorded warm objects: claimed resident on the old path, discarded when
// the bake is armed (the archive already captured them in warm_row).
static void dm_bake_warm_drain(void) {
    if (!atomic_load(&g_bake_armed)) { warm_claim(); return; }
    if (!atomic_exchange_explicit(&g_warm_ready, 0, memory_order_acq_rel)) return;
    os_unfair_lock_lock(&g_warm_lock);
    unsigned long n = (unsigned long)g_warm_items.count;
    [g_warm_items removeAllObjects];
    os_unfair_lock_unlock(&g_warm_lock);
    if (n) MLOG("[bake] discarded %lu recorded warm objects instead of keeping them resident (archive holds them)", n);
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

typedef struct {
    NSMutableSet<NSString *> *done_ok, *done_fail;
    NSFileHandle *file;
    pthread_mutex_t mu;
    _Atomic uint32_t built, failed, skipped, finished;
    _Atomic uint32_t sh_ok, sh_fail, sh_skip, can_ok, can_fail, can_skip;
    _Atomic uint32_t fail_logged;
    uint32_t since_sync;
    uint64_t t0;
} dm_bake_ctx;

// One finished item: counters, checkpoint append (fsync every 64), the
// shared prepare counters the progress screen reads, periodic RAM/flush.
static void dm_bake_finish(dm_bake_ctx *c, NSString *item, int result, NSString *why) {
    // result: 0 built, 1 failed, 2 skipped (checkpoint-verified)
    int canonical = [item hasPrefix:@"P:"];
    if (result == 0) { atomic_fetch_add(&c->built, 1);
        atomic_fetch_add(canonical ? &c->can_ok : &c->sh_ok, 1); }
    else if (result == 1) { atomic_fetch_add(&c->failed, 1); atomic_fetch_add(&g_prepare_failed, 1);
        atomic_fetch_add(canonical ? &c->can_fail : &c->sh_fail, 1);
        if (atomic_fetch_add(&c->fail_logged, 1) < 8)
            MLOG("[bake] first-failure %s: %s", item.UTF8String,
                 (why ?: @"unknown").UTF8String); }
    else { atomic_fetch_add(&c->skipped, 1); atomic_fetch_add(&g_prepare_skipped, 1);
        atomic_fetch_add(canonical ? &c->can_skip : &c->sh_skip, 1); }
    uint32_t done = atomic_fetch_add(&g_prepare_done, 1) + 1;
    uint32_t fin = atomic_fetch_add(&c->finished, 1) + 1;
    if (result != 2 && c->file) {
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
    if (fin % 512 == 0) {
        MLOG("[bake] progress %u items (built=%u failed=%u skipped=%u) %.1fs",
             fin, atomic_load(&c->built), atomic_load(&c->failed),
             atomic_load(&c->skipped), (bp_now() - c->t0) / 1e9);
        dm_bake_ram("during", 0);
        nvn_cache_flush();   // bound archive loss on a kill; atomic replace inside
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
        MLOG("[bake] DM_BAKE=0: whole-set bake disabled, old warm/on-demand path");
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
    uint32_t total = (uint32_t)(keys.count + pairs.count * 2);
    atomic_fetch_add(&g_prepare_total, total);
    if (atomic_load(&g_prepare_frontend)) atomic_store(&g_prepare_state, NVN_PREP_WORKING);
    MLOG("[bake] whole-set enumeration: %lu shaders from shader_map.tsv + %lu pairs x2 depth entries "
         "= %u items (exact draw descriptors are not enumerable from bundled data; "
         "recorded exact rows bake through the warm list)", (unsigned long)keys.count,
         (unsigned long)pairs.count, total);

    dm_bake_ctx *ctxp = calloc(1, sizeof *ctxp);
    ctxp->done_ok = [NSMutableSet set]; ctxp->done_fail = [NSMutableSet set];
    pthread_mutex_init(&ctxp->mu, NULL); ctxp->t0 = t0;
    NSString *identity = dm_bake_identity(pairs_path);
    NSString *path = dm_bake_checkpoint_path();
    if (path) {
        NSString *old = [NSString stringWithContentsOfFile:path
                                                  encoding:NSUTF8StringEncoding error:nil];
        NSArray<NSString *> *lines = [old componentsSeparatedByString:@"\n"];
        if (lines.count && [lines[0] isEqualToString:[@"# identity\t" stringByAppendingString:identity]]) {
            for (NSString *line in lines) {
                NSArray<NSString *> *c = [line componentsSeparatedByString:@"\t"];
                if (c.count >= 2 && [c[0] isEqualToString:@"ok"]) [ctxp->done_ok addObject:c[1]];
                else if (c.count >= 2 && [c[0] isEqualToString:@"fail"]) [ctxp->done_fail addObject:c[1]];
            }
            MLOG("[bake] checkpoint resume: %lu ok + %lu failed already recorded for this identity",
                 (unsigned long)ctxp->done_ok.count, (unsigned long)ctxp->done_fail.count);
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
                        if (!depth_z) {
                            ps = pso_build(&k, vs, fs, nil, 0,
                                           vs->specialized || fs->specialized, &e);
                        } else {
                            MTLRenderPipelineDescriptor *d = pso_desc(&k, vs, fs, nil, 0);
                            id<MTLFunction> fz = d ? dm_bake_fn_z(pair[0], fnz, &keep_mu) : nil;
                            if (d && fz) {
                                d.vertexFunction = fz;
                                ps = nvn_cached_render_specialized(g_dev, d,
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
                                            ps = nvn_cached_render_specialized(g_dev, d,
                                                     vs->specialized || fs->specialized, &e);
                                        }
                                    }
                                }
                            } else if (!e) e = [NSError errorWithDomain:@"DMBake" code:1
                                userInfo:@{NSLocalizedDescriptionKey: @"entry_z unavailable"}];
                        }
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

    // Release every bake object before the guest starts.
    unsigned long kept = (unsigned long)keep.count;
    [keep removeAllObjects];
    nvn_cache_flush();
    if (ctxp->file) {
        @try { [ctxp->file synchronizeFile]; [ctxp->file closeFile]; } @catch (NSException *e) {}
    }
    nvn_cache_status cs; nvn_cache_snapshot(&cs);
    MLOG("[bake] done total=%u shaders ok=%u failed=%u skipped=%u "
         "canonical ok=%u failed=%u skipped=%u (checkpoint/archive) "
         "released %lu bake shaders, resident shader cache=%lu c1_alloc=%lluMB "
         "archive hits=%llu misses=%llu added=%llu saved=%llu %.1fs",
         total, atomic_load(&ctxp->sh_ok), atomic_load(&ctxp->sh_fail),
         atomic_load(&ctxp->sh_skip), atomic_load(&ctxp->can_ok),
         atomic_load(&ctxp->can_fail), atomic_load(&ctxp->can_skip), kept,
         (unsigned long)(g_shcache ? g_shcache.count : 0),
         (unsigned long long)(g_c1_alloc_bytes >> 20),
         cs.hits, cs.misses, cs.added, cs.saved, (bp_now() - t0) / 1e9);
    dm_bake_ram("after", 0);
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
