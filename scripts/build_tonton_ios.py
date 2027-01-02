#!/usr/bin/env python3
"""Build and verify complete iOS IPAs with an explicit, isolated deployment target.

16/17 use the coherent classic engine/translator revision below, never a modern
shader cache with a legacy ABI. 26 uses this checkout. No inputs or saves move.
"""
import argparse
import fcntl
import hashlib
import json
import os
from pathlib import Path
import plistlib
import shutil
import struct
import subprocess
import sys
import tarfile
import tempfile
import zipfile

REPO = Path(__file__).resolve().parents[1]
CLASSIC = 'b5ac83de5c3c01ab30b3e0dbac8eaf32fe2f9b14'
TARGETS = ('16.1', '17.0', '26.0')
OVERLAY_VERSION = 31


def say(message):
    print(json.dumps({'ev': 'say', 'msg': message}), flush=True)


def classic_engine(cache):
    """Export an engine as one transaction; incomplete exports are never reused."""
    cache.mkdir(parents=True, exist_ok=True)
    target = cache / f'classic-{CLASSIC[:12]}-v{OVERLAY_VERSION}'
    with (cache / '.classic.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        stamp = target / '.tonton-engine.json'
        if stamp.is_file():
            saved = json.loads(stamp.read_text())
            if saved.get('commit') != CLASSIC or any(
                    hashlib.sha256((target / path).read_bytes()).hexdigest() != digest
                    for path, digest in saved['overlays'].items()):
                raise ValueError(f'Compatibility engine was modified: {target}; choose a new cache directory')
            return target
        if target.exists():
            raise ValueError(f'Incomplete engine directory: {target}; choose a new cache directory')
        with tempfile.TemporaryDirectory(prefix='.classic-', dir=cache) as tmp:
            root = Path(tmp)
            archive = root / 'engine.tar'
            with archive.open('wb') as output:
                subprocess.run(['git', '-C', str(REPO), 'archive', CLASSIC], stdout=output, check=True)
            with tarfile.open(archive) as tar:
                tar.extractall(root / 'engine', filter='data')
            archive.unlink()
            engine = root / 'engine'
            # Use the pinned engine and translator together. The target-independent
            # 16.1 legacy shader libraries also run on 17.
            gen = engine / 'dm/ios/tools/gen_build.py'
            text = gen.read_text()
            text = text.replace("minimum = '16.1' if renderer == 'legacy' else '26.0'",
                                "minimum = os.environ.get('DM_IOS_DEPLOYMENT_TARGET', '16.1') if renderer == 'legacy' else '26.0'")
            text = text.replace("('26.0' if renderer == 'metal4' else '16.1')", 'minimum')
            text = text.replace("'MSL_MIN_iphoneos=' + minimum", "'MSL_MIN_iphoneos=16.1'")
            gen.write_text(text)
            pack = engine / 'dm/ios/tools/build_ipa.sh'
            pack_text = pack.read_text().replace('legacy) export DM_IOS_DEPLOYMENT_TARGET=16.1 ;;',
                'legacy) export DM_IOS_DEPLOYMENT_TARGET=${DM_IOS_DEPLOYMENT_TARGET:-16.1} ;;')
            # Record the exact profile and passed inputs, including synthesized
            # profiles; never guess the most recent patched directory.
            hook = '\nif [ -n "${TONTON_SHARED_HOOK:-}" ]; then\n' + (
                '  "${TONTON_SHARED_PYTHON}" "$TONTON_SHARED_HOOK" build-framework'
                ' "$IOS_SOURCE/../.." "$PATCHED" "$W" "$GAME" "$DM_IOS_DEPLOYMENT_TARGET"'
                ' "$DM_DISPLAY_NAME" "$DM_APP_VERSION" "$PKG" "$ROMFS" $MODS || die "shared framework"\nfi\n')
            marker = 't "pack IPA (already-compressed game files stored, everything else deflated)"'
            if pack_text.count(marker) != 1:
                raise ValueError('Classic checkout packaging hook moved')
            companion_call = 'python3 tools/validate_shader_companions.py "$GD/$COMPANION_REQUIREMENTS" "$MSL_IOS/b-$V" "$V"'
            if pack_text.count(companion_call) != 1:
                raise ValueError('Classic profile companion check moved')
            pack_text = pack_text.replace(companion_call,
                'companion_audit=()\n'
                '    if [ "${DM_IOS_RENDERER:-legacy}" = legacy ]; then companion_audit=(--legacy-audit "$W/legacy-resource-audit.json"); fi\n'
                '    ' + companion_call + ' ${companion_audit[@]+"${companion_audit[@]}"}')
            pack.write_text(pack_text.replace(marker, hook + marker))
            # The fixture compiles the production project without proprietary data.
            fixture = engine / 'dm/ios/tools/build_smoke.py'
            shutil.copyfile(REPO / 'dm/ios/tools/build_smoke.py', fixture)
            # The classic host and its translator need the same proof and
            # layout for Z-A's array image atomic. Regenerate the chain header;
            # the unchanged MSL can still use the content-addressed Metal cache.
            additions = []
            def replace(rel, old, new):
                dst = engine / rel
                body = dst.read_text()
                if body.count(old) != 1:
                    raise ValueError(f'Classic engine overlay moved: {rel}')
                dst.write_text(body.replace(old, new))
                additions.append(dst)

            # Runtime-only backport: older Metal releases otherwise clear D16
            # into a different quantization bin than an equal fragment depth.
            legacy_renderer = 'dm/gfx/nvn/nvn_mtl_legacy.inc'
            replace(legacy_renderer, '#include "nvn_mtl.h"\n',
                    '#include "nvn_mtl.h"\n#include "nvn_depth_clear.h"\n')
            replace(legacy_renderer, 'pd.depthAttachment.clearDepth = R.cd;',
                    'pd.depthAttachment.clearDepth = pd.depthAttachment.texture.pixelFormat == MTLPixelFormatDepth16Unorm ? nvn_depth16_clear_value(R.cd) : R.cd;')
            replace(legacy_renderer, 'rp.depthAttachment.clearDepth = c->c.f[0];',
                    'rp.depthAttachment.clearDepth = pf == MTLPixelFormatDepth16Unorm ? nvn_depth16_clear_value(c->c.f[0]) : c->c.f[0];')

            # First-launch whole-set native Metal bake (dm_bake.inc): all
            # 3,099 shaders (depth-zero/entry_z applied in dm_bake_arm
            # before shmap_load/warm) + recorded exact pipelines claimed
            # resident into g_pso behind the frontend gate, archive as
            # second layer (flush+verify per 8 adds, <=8-row quarantine).
            # Canonical cover pipelines dropped: 0/236 matched exact
            # draws and their stage-less batch poisoned archive serialize.
            # DM_BAKE=0 restores the old warm/on-demand path exactly.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/dm_bake.inc',
                            engine / 'dm/gfx/nvn/dm_bake.inc')
            additions.append(engine / 'dm/gfx/nvn/dm_bake.inc')
            # Texture lag (dm_ds_tex.inc): content-hash skip of identical
            # dirty re-uploads (65,153 re-uploads vs 352 first on device)
            # + persistent BC->ASTC/R8/RG8 transcode cache in Documents,
            # [ds-tex] census. DM_DS_TEX=0 stock path exactly.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/dm_ds_tex.inc',
                            engine / 'dm/gfx/nvn/dm_ds_tex.inc')
            additions.append(engine / 'dm/gfx/nvn/dm_ds_tex.inc')
            # Whole-game TPF texture bake (dm_ds_tpf.inc, overlay
            # v16): romfs dvdbnd/DCX/BND3/BDF3/TPF enumeration into
            # the same dm_tex_cache at the bake gate; romfs_image.h
            # copied beside it (already included via nvn_shader_image.h
            # in this TU, guarded there). DM_DS_TPF_BAKE=0 = v15
            # encounter-only cache.
            shutil.copyfile(REPO / 'dm/gfx/nvn/legacy/dm_ds_tpf.inc',
                            engine / 'dm/gfx/nvn/dm_ds_tpf.inc')
            additions.append(engine / 'dm/gfx/nvn/dm_ds_tpf.inc')
            shutil.copyfile(REPO / 'dm/host/romfs_image.h',
                            engine / 'dm/gfx/nvn/romfs_image.h')
            additions.append(engine / 'dm/gfx/nvn/romfs_image.h')
            replace(legacy_renderer, '#include "nvn_legacy_sparse.inc"\n',
                    '#include "nvn_legacy_sparse.inc"\n#include "dm_ds_tex.inc"\n#include "dm_ds_tpf.inc"\n')
            replace(legacy_renderer,
                    '            if (clean && atomic_load_explicit(&g_up_lost_n, memory_order_relaxed) && up_lost_take(pk->tex)) { clean = 0;',
                    '            int ds_tex_lost = 0;\n'
                    '            if (clean && atomic_load_explicit(&g_up_lost_n, memory_order_relaxed) && up_lost_take(pk->tex)) { clean = 0; ds_tex_lost = 1;')
            replace(legacy_renderer,
                    '            id<MTLTexture> reuse = nil;',
                    '            if (!ds_tex_lost && dm_ds_tex_reupload_skip(pk, t)) return pk->tex;\n'
                    '            id<MTLTexture> reuse = nil;')
            replace(legacy_renderer,
                    '        pk->tex = pkg_upload(t, &pk->stamp, nil, 0);',
                    '        pk->tex = dm_ds_tex_first_upload(t, &pk->stamp);')
            replace(legacy_renderer, '#include "nvn_prepare.h"\n',
                    '#include "nvn_prepare.h"\n'
                    'int dm_bake_enabled(void);\n'
                    'int dm_bake_census_complete(void);\n'
                    'static void dm_bake_arm(void);\n'
                    'static void dm_bake_run(void);\n'
                    'static void dm_bake_warm_drain(void);\n'
                    'static void dm_bake_ram_log(unsigned long long frame);\n'
                    'static void dm_bake_suspend_flush(void);\n'
                    'void dm_bake_hot_harvest(void); void dm_bake_hot_miss_note(const void *);   // v31 hot-set, called from mtl_sub_begin\n')
            replace(legacy_renderer,
                    'static void warm_worker(NSArray<NSString *> *paths) {',
                    '#include "dm_bake.inc"\n'
                    'static void warm_worker(NSArray<NSString *> *paths) {')  # dm_bake_exact_build defined in the include, above warm_row
            replace(legacy_renderer,
                    'atomic_store(&g_prepare_total, (uint32_t)rows.count);',
                    'atomic_fetch_add(&g_prepare_total, (uint32_t)rows.count);')
            replace(legacy_renderer,
                    'if (!rows.count) atomic_fetch_add(&g_prepare_failed, 1);',
                    'if (!rows.count && !dm_bake_enabled()) atomic_fetch_add(&g_prepare_failed, 1);')
            replace(legacy_renderer,
                    'if (atomic_load(&g_prepare_frontend) && done % 64 == 0) warm_claim();',
                    'if (atomic_load(&g_prepare_frontend) && done % 64 == 0) dm_bake_warm_drain();')
            replace(legacy_renderer,
                    'mtl_init(); shmap_load(); // warm_start runs synchronously on this worker.\n            warm_claim();',
                    'mtl_init(); dm_bake_arm(); shmap_load(); // warm_start runs synchronously on this worker.\n'
                    '            dm_bake_run();\n'
                    '            dm_bake_warm_drain();')
            replace(legacy_renderer,
                    'static int warm_row(NSString *line, NSMutableDictionary<NSString *, NvShader *> *dict) {',
                    'static id<MTLRenderPipelineState> dm_bake_exact_build(pso_key *, NvShader *, NvShader *, id<MTLFunction>, int, int, NSError **, NSString *);\n'
                    'static int warm_row(NSString *line, NSMutableDictionary<NSString *, NvShader *> *dict) {')
            replace(legacy_renderer,
                    '        NSError *e = nil; id ps = pso_build(&k, vs, fs, fsfn, sk.merged, sk.fz || vs->specialized || (fs && fs->specialized), &e);',
                    '        NSError *e = nil; id ps = dm_bake_exact_build(&k, vs, fs, fsfn, sk.merged, sk.fz || vs->specialized || (fs && fs->specialized), &e, c[1]);')
            # Suspend/drain: persist exact recording + archive flush.
            # Hard gate state: census complete is READY despite
            # skipped-valid/archive write_failed; incomplete PARTIAL
            # and front gate holds guest (state==4 only).
            replace(legacy_renderer,
                    '            atomic_store(&g_prepare_state, atomic_load(&g_prepare_failed) || atomic_load(&g_prepare_skipped) || cs.write_failed ? NVN_PREP_PARTIAL : NVN_PREP_READY);',
                    '            atomic_store(&g_prepare_state, dm_bake_census_complete() ? NVN_PREP_READY : NVN_PREP_PARTIAL);\n'
                    '            MLOG("[ds-census] prepare state=%s census_complete=%d failed=%u skipped=%u write_failed=%d guest=%s", dm_bake_census_complete() ? "READY" : "PARTIAL-HOLD", dm_bake_census_complete(), atomic_load(&g_prepare_failed), atomic_load(&g_prepare_skipped), cs.write_failed, dm_bake_census_complete() ? "released" : "held-in-gate");')
            # ---- overlay v17: resident-key ROOT fix + archive variant
            # exclusion + BC1 alpha-one + recorded dedupe ----
            # ROOT (tpf-test: exact claimed 1065 resident 520 yet
            # runtime_new=932): pinned pso_key_fill never norms, while
            # pso_skey_parse norms recorded rows, so live draw keys
            # (blend/mask bits for absent attachments, unpaired depth)
            # never byte-match resident exact pipelines. Mirror repo
            # legacy nvn_mtl_legacy.inc pso_key_fill tail. TF caller
            # (lmap=0, no formats) and merged caller (lmap=1, logical
            # slots preserved by norm) verified.
            replace(legacy_renderer,
                    '    for (int v = 0; v < rf->nv; v++) { int a = rf->v[v].nvn; if (a < 16 && a < S.nattr) { k->attr[a] = S.attr[a]; int st = S.attr[a].stream; if (st < 16) k->stream[st] = S.stream[st]; } }\n}',
                    '    for (int v = 0; v < rf->nv; v++) { int a = rf->v[v].nvn; if (a < 16 && a < S.nattr) { k->attr[a] = S.attr[a]; int st = S.attr[a].stream; if (st < 16) k->stream[st] = S.stream[st]; } }\n'
                    '    pso_key_norm(k, lmap);   // v17 ROOT: live keys must hash the normed bytes recorded rows replay\n}')
            # Variant-function descriptors never archive-capture in
            # pso_build either (runtime path): fn_u/dual/fn_p/nonpoint/
            # TF/hilite all swap plain vs->fn/fs->fn; direct compile.
            replace(legacy_renderer,
                    '    id<MTLRenderPipelineState> ps = nvn_cached_render_specialized(g_dev, d, specialized, error);',
                    '    int dm_variant_fn = d.vertexFunction != vs->fn || (fs && d.fragmentFunction != fs->fn) || !fs || fsfn != nil;\n'
                    '    id<MTLRenderPipelineState> ps = dm_variant_fn\n'
                    '        ? [g_dev newRenderPipelineStateWithDescriptor:d error:error]   // v17: variant fn, no archive capture\n'
                    '        : nvn_cached_render_specialized(g_dev, d, specialized, error);\n'
                    '    if (dm_variant_fn) dm_ds_bypass_note(7);   // v31 bypass class runtime variant-fn')
            replace(legacy_renderer,
                    '        ps = nvn_cached_render_specialized(g_dev, d, specialized, &retry);',
                    '        ps = [g_dev newRenderPipelineStateWithDescriptor:d error:&retry];   // v17 nonpoint variant: direct, no archive')
            # Recorded dedupe by normed key pre-build in warm_worker.
            replace(legacy_renderer,
                    '        for (NSString *line in rows) {',
                    '        rows = dm_bake_dedupe_rows(rows);   // v17 normed dedupe pre-build\n'
                    '        for (NSString *line in rows) {')
            # BC1 RGB_DXT1 (0x41/0x45) has no alpha: punch-through
            # blocks leak alpha 0 through ASTC (rainbow/gate doors).
            # Compose format swizzle alpha=ONE after guest selection:
            # guest alpha select reads ONE, other channels untouched.
            # No rebake: view swizzle only. 0x42 RGBA_DXT1 keeps alpha.
            replace(legacy_renderer,
                    '    if (format_swizzle && !nvn_fmt_to_mtl(r.has_v && r.v.set_format ? r.v.format : r.t.d.format, &ignored_pf, format_sw)) nvn_fmt_to_mtl(r.t.d.format, &ignored_pf, format_sw);',
                    '    if (format_swizzle && !nvn_fmt_to_mtl(r.has_v && r.v.set_format ? r.v.format : r.t.d.format, &ignored_pf, format_sw)) nvn_fmt_to_mtl(r.t.d.format, &ignored_pf, format_sw);\n'
                    '    { uint32_t dm_eff_fmt = r.has_v && r.v.set_format ? r.v.format : r.t.d.format; uint8_t dm_fsw[4]; uint32_t dm_fpf;\n'
                    '      int dm_noalpha = nvn_fmt_to_mtl(dm_eff_fmt, &dm_fpf, dm_fsw) && dm_fsw[3] == NVN_SWZ_ONE;   // v19: every no-alpha format (RGBX8 0x6d etc), not just BC1 RGB\n'
                    '      if (dm_noalpha || ((dm_eff_fmt == 0x42 || dm_eff_fmt == 0x46) && getenv("DM_DS_BC1_ALPHA") && !strcmp(getenv("DM_DS_BC1_ALPHA"), "one"))) { format_sw[3] = NVN_SWZ_ONE;\n'
                    '          static unsigned dm_a1; if (dm_a1++ < 8) MLOG("[ds-tex] no-alpha alpha-one view fmt=%#x tid=%d (guest swizzle composed after format, no rebake)", dm_eff_fmt, tid); } }')
            # Archive fresh generation after serialize failure.
            replace('dm/gfx/nvn/nvn_pipeline_cache.h',
                    'void nvn_cache_flush(void);',
                    'void nvn_cache_flush(void);\nint nvn_cache_reset_generation(void);   // v17: fresh empty archive, latch cleared, returns generation')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    'static int initialized, save_scheduled;',
                    'static int initialized, save_scheduled, cache_generation;\nstatic id<MTLDevice> cache_device;')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    initialized = 1;',
                    '    initialized = 1; cache_device = device;')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    PCLOG("identity=%s loaded=%d disabled=%d", key.UTF8String, stats.loaded, stats.disabled);',
                    '    PCLOG("identity=%s loaded=%d disabled=%d generation=%d file=%s size=%llu stable archive identity", key.UTF8String, stats.loaded, stats.disabled, cache_generation, cache_file.UTF8String, (unsigned long long)(attr ? [attr fileSize] : 0));')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    'void nvn_cache_flush_async(void) {',
                    'int nvn_cache_reset_generation(void) {   // v17 serialize poison: fresh generation, no permanent latch\n'
                    '    pthread_mutex_lock(&cache_mu);\n'
                    '    if (!archive || !cache_device) { pthread_mutex_unlock(&cache_mu); return cache_generation; }\n'
                    '    NSDictionary *attr = [NSFileManager.defaultManager attributesOfItemAtPath:cache_file error:nil];\n'
                    '    MTLBinaryArchiveDescriptor *d = [MTLBinaryArchiveDescriptor new];\n'
                    '    NSError *error = nil;\n'
                    '    id<MTLBinaryArchive> fresh = [cache_device newBinaryArchiveWithDescriptor:d error:&error];\n'
                    '    if (!fresh) { PCLOG("fresh generation failed: %s; latch retained", error.localizedDescription.UTF8String); pthread_mutex_unlock(&cache_mu); return cache_generation; }\n'
                    '    archive = fresh; cache_generation++;\n'
                    '    PCLOG("fresh archive generation=%d identity_file=%s old_size=%llu added=%llu saved=%llu write_failed=%d -> added/saved restart, latch cleared", cache_generation, cache_file.UTF8String, (unsigned long long)(attr ? [attr fileSize] : 0), stats.added, stats.saved, stats.write_failed);\n'
                    '    stats.added = stats.saved = 0; stats.write_failed = 0; stats.loaded = 0;\n'
                    '    pthread_mutex_unlock(&cache_mu);\n'
                    '    return cache_generation;\n'
                    '}\n'
                    'void nvn_cache_flush_async(void) {')
            # v23 archive identity stability: c1_full.tsv is regenerated
            # by each CI shader build and orphaned the previous archive
            # identity on update (loaded=0, hits tiny) even though chain,
            # shader_map and fixups were unchanged. Pipeline binaries are
            # partitioned by CACHE_ABI+game+chain+device+OS+fixups+
            # shader_map; c1 guard table is not a descriptor input.
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '[@[@"shader_map.tsv", @"c1_full.tsv"] containsObject:name]',
                    '[@[@"shader_map.tsv"] containsObject:name]')
            # v26 stable archive identity: registryID/osbuild/OS
            # version orphaned archive on reboot/OS update
            # (loaded=0). Partition by ABI+game+chain+GPU name+
            # fixups+shader_map only; Metal rejects incompatible
            # archive safely and rebuilds.
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '@(device.registryID)',
                    '@"stable-identity-v26"')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '@(osbuild) ?: @"unknown"',
                    '@"stable-os"')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    'NSProcessInfo.processInfo.operatingSystemVersionString',
                    '@"stable-os-version"')
            # v23 fresh generation must not destroy the previous saved
            # archive file when the new generation later serializes.
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    archive = fresh; cache_generation++;\n',
                    '    if (attr && [attr fileSize] > 0) PCLOG("fresh generation preserved previous archive in place file=%s size=%llu (v31: not moved until new generation serializes over it; old archive stays lookup-able)", cache_file.UTF8String, (unsigned long long)[attr fileSize]);\n'
                    '    archive = fresh; cache_generation++;\n')
            replace(legacy_renderer,
                    'void mtl_drain(void) { pso_learning_drain_timeout(100);',
                    'void mtl_drain(void) { dm_bake_suspend_flush(); pso_learning_drain_timeout(100);')
            replace(legacy_renderer,
                    '    tex_format_stat();\n    if (g_allocprof > 0) {',
                    '    tex_format_stat();\n    dm_bake_ram_log(frame);\n    if (g_allocprof > 0) {')
            # iOS front end: hold the guest boot behind the bake gate with
            # the existing front_progress screen (title carries the
            # failed/skipped counts; the bar carries done/total).
            replace('dm/ios/Sources/front_ios.m',
                    'void front_ios_boot(void);\nint front_ios_boot_ok(void);',
                    'void front_ios_boot(void);\nint front_ios_boot_ok(void);\n'
                    'int dm_bake_enabled(void);\n'
                    'void dm_bake_gate_start(void);\n'
                    'int dm_bake_gate_poll(uint32_t *, uint32_t *, uint32_t *, uint32_t *);\n'
                    'static void dm_bake_gate_then_boot(void) {\n'
                    '    if (!dm_bake_enabled()) { front_ios_boot(); return; }\n'
                    '    dm_bake_gate_start();\n'
                    '    __block NSTimer *timer = [NSTimer scheduledTimerWithTimeInterval:0.1 repeats:YES block:^(NSTimer *t) {\n'
                    '        uint32_t total = 0, done = 0, failed = 0, skipped = 0;\n'
                    '        int state = dm_bake_gate_poll(&total, &done, &failed, &skipped);\n'
                    '        if (state == 4) {   // NVN_PREP_READY only: hard gate, PARTIAL/FAILED hold guest\n'
                    '            [t invalidate]; timer = nil;\n'
                    '            front_progress(NULL, (long)done, (long)total);\n'
                    '            NSLog(@"[bake] gate open state=%d total=%u done=%u failed=%u skipped=%u", state, total, done, failed, skipped);\n'
                    '            front_ios_boot();\n'
                    '            return;\n'
                    '        }\n'
                    '        char title[160];\n'
                    '        uint32_t built = done > skipped + failed ? done - skipped - failed : 0;\n'
                    '        snprintf(title, sizeof title, "%s shaders + textures + pipelines (built %u, skipped-valid %u, failed %u)", skipped >= built ? "Verifying" : "Building", built, skipped, failed);\n'
                    '        front_progress(title, (long)done, (long)(total ? total : 1));\n'
                    '    }];\n'
                    '    (void)timer;\n'
                    '}')
            replace('dm/ios/Sources/front_ios.m',
                    '    tv_attach();   // a TV connected while the launcher showed\n    front_ios_boot();',
                    '    tv_attach();   // a TV connected while the launcher showed\n'
                    '    dm_bake_gate_then_boot();   // bake gate: guest/menu held until the whole set is built or failures are reported')


            # ---- hard core 2: phone controls, advanced logs, black-scene
            # fixes, 60 fps, English pre-settings (2026-12-27, Hamza order).
            # Controls: dm_ds_touch.inc inside DmGamepad (DM_DS_TOUCH=0 =
            # stock pad exactly). Logs: dm_ds_log.inc ([ds] per 300
            # frames, [ds-spike] 1/s, [ds-black]; DM_DS_LOG=0 off).
            # Black: profile render_cond on + AO primitive-id emulation
            # (overlay v13): c1d0b7f1 writes 320x180x4 image layer =
            # primitive_id over four fullscreen triangles (VS c9a3b872
            # vid%3); A13 rejects [[primitive_id]], constant 0 emptied
            # layers 1-3 (Video_91 worse). Translator emits main0_q
            # (layer = dm_prim [[buffer(28)]]), host retries pipeline
            # with it only on primitive_id rejection, draw splits
            # 12 verts into 4x3 subdraws with dm_prim=k, attachment
            # store DontCare when image-only prim-emu, no raster write.
            # DM_DS_PRIM=0 = v12 missing pass exactly.
            # 60 fps: cuts BAKED into main.patched.bin (inputs-v2). Runtime
            # write crashed SIGBUS on signed TEXT (2026-12-27 device log);
            # hle_fpslock tick is verify/log only, never writes.
            def replace_all(rel, old, new):
                dst = engine / rel
                body = dst.read_text()
                if old not in body:
                    raise ValueError(f'Classic engine overlay moved: {rel}: {old[:60]}')
                dst.write_text(body.replace(old, new))
                if dst not in additions: additions.append(dst)
            for src_rel, dst_rel in (
                    ('dm/ios/Sources/dm_ds_touch.inc', 'dm/ios/Sources/dm_ds_touch.inc'),
                    ('dm/gfx/nvn/legacy/dm_ds_log.inc', 'dm/gfx/nvn/dm_ds_log.inc')):
                shutil.copyfile(REPO / src_rel, engine / dst_rel)
                additions.append(engine / dst_rel)
            pad = 'dm/ios/Sources/DmGamepad.m'
            replace(pad, '@implementation DmGamepad {',
                    '@interface DmGamepad (DsTouch)\n'
                    '- (CGRect)corner; - (CGRect)safe; - (CGFloat)u;\n'
                    '- (BOOL)dsEnabled; - (void)dsLayout; - (void)dsRefresh; - (void)dsApplyLayout;\n'
                    '- (void)dsTick; - (void)dsResetState;\n'
                    '- (void)dsTouchesBegan:(NSSet<UITouch *> *)ts;\n'
                    '- (void)dsTouchesMoved:(NSSet<UITouch *> *)ts;\n'
                    '- (void)dsEndTouches:(NSSet<UITouch *> *)ts;\n'
                    '@end\n'
                    'static CGFloat dist(CGPoint a, CGPoint b);\n'
                    '@implementation DmGamepad {')
            replace(pad, '- (void)applyLayout {   // show / hide the controls for the current layout',
                    '#include "dm_ds_touch.inc"\n'
                    '- (void)applyLayout {   // show / hide the controls for the current layout\n'
                    '    if ([self dsEnabled]) { [self dsApplyLayout]; return; }')
            replace(pad, '- (void)layoutSubviews {\n    [super layoutSubviews];',
                    '- (void)layoutSubviews {\n    [super layoutSubviews];\n'
                    '    if ([self dsEnabled]) { [self dsLayout]; return; }')
            replace(pad, '- (void)refresh {   // pressed state',
                    '- (void)refresh { if ([self dsEnabled]) { [self dsRefresh]; return; }   // pressed state')
            replace(pad, '- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {',
                    '- (void)touchesBegan:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {\n'
                    '    if ([self dsEnabled] && !_padOff) { [self dsTouchesBegan:ts]; return; }')
            replace(pad, '- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {',
                    '- (void)touchesMoved:(NSSet<UITouch *> *)ts withEvent:(UIEvent *)e {\n'
                    '    if ([self dsEnabled] && !_padOff) { [self dsTouchesMoved:ts]; return; }')
            replace(pad, '- (void)endTouches:(NSSet<UITouch *> *)ts tapped:(BOOL)ended {',
                    '- (void)endTouches:(NSSet<UITouch *> *)ts tapped:(BOOL)ended {\n'
                    '    if ([self dsEnabled]) { [self dsEndTouches:ts]; return; }')
            replace(pad, '- (void)reset { _hoverValid = NO;',
                    '- (void)reset { [self dsResetState]; _hoverValid = NO;')
            replace(pad, '[weakSelf updateSkillFaceLayout];   // the main run loop owns geometry and touch routing together',
                    '[weakSelf updateSkillFaceLayout]; [weakSelf dsTick];   // the main run loop owns geometry and touch routing together')
            # Renderer: [ds] logs + conditional-render counters + black notes
            replace(legacy_renderer,
                    'void mtl_set_frame(uint64_t f) { atomic_store(&g_cur_frame, f); if (g_ub_n) ub_frame(f); }',
                    'static void dm_ds_log_frame(uint64_t); static void dm_ds_log_stat(unsigned long long, unsigned long long);\n'
                    'static void dm_ds_black_note(const char *, const char *); static void dm_ds_cond_note(int, int);\n'
                    'static void dm_ds_watch_pass(unsigned, unsigned, const uint32_t *, uint32_t, uint32_t, uint32_t, int, int, int, uint64_t);\n'
                    'static void dm_ds_watch_a2c(int, int, unsigned);\n'
                    'static void dm_ds_watch_view(int, uint64_t, int, unsigned, unsigned, unsigned, unsigned, int, int, unsigned, int, unsigned, int, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, unsigned, int, int);\n'
                    'static void dm_ds_watch_sampler(int, int, int, int, int, int, float, float, float, float, int, int, float);\n'
                    'static void dm_ds_watch_prim(uint64_t, unsigned, unsigned, int, int, uint64_t, int, unsigned, unsigned, unsigned, int, int, int);\n'
                    'static void dm_ds_pred_note(int, uint64_t); static void dm_ds_bypass_note(int);\n'
                    'void dm_bake_hot_harvest(void); void dm_bake_hot_miss_note(const void *);\n'
                    'static void dm_ds_watch_pso(int, int, int, int, uint64_t, uint64_t, const char *, const char *, unsigned, unsigned, unsigned);\n'
                    'static void dm_ds_watch_alpha_ref(float); static void dm_ds_watch_alpha_miss(unsigned, const char *);\n'
                    'static uint64_t ds_cond_skip, ds_cond_draw;\n'
                    'void mtl_set_frame(uint64_t f) { atomic_store(&g_cur_frame, f); if (g_ub_n) ub_frame(f); dm_ds_log_frame(f); }')
            replace(legacy_renderer,
                    'void mtl_mem_stat(unsigned long long frame, unsigned long long rss_mb) {',
                    '#include "dm_ds_log.inc"\n'
                    'void mtl_mem_stat(unsigned long long frame, unsigned long long rss_mb) {\n'
                    '    dm_ds_log_stat(frame, rss_mb);   // [ds] per-300-frames line (DM_DS_LOG=0 off)')
            replace(legacy_renderer,
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    PD("E %llu render enable %d", g_stat_pass, rc->mode == 2);',
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    dm_ds_cond_note(would_skip, 1);\n'
                    '                    PD("E %llu render enable %d", g_stat_pass, rc->mode == 2);')
            replace(legacy_renderer,
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    PD("E %llu conditional render %s addr=%#llx values %llu / %llu%s%s", g_stat_pass,',
                    '                    g_rc_skip = would_skip && !rc_always_draw();\n'
                    '                    dm_ds_cond_note(would_skip, known);\n'
                    '                    PD("E %llu conditional render %s addr=%#llx values %llu / %llu%s%s", g_stat_pass,')
            # v29 watcher only: pass signature/dims, sync-vs-predictive
            # compile miss, delivered alpha state (never applied).
            replace(legacy_renderer,
                    '    g_enc = enc_r_begin_pass(pd);\n    args_dirty_all();\n    g_stat_pass++;',
                    '    g_enc = enc_r_begin_pass(pd);\n    args_dirty_all();\n    g_stat_pass++;\n'
                    '    dm_ds_watch_pass(g_pass.tw, g_pass.th, g_pass.cfmt, g_pass.dfmt, g_pass.sfmt, g_pass.samples, clear_only, natt, nload, g_bw_load + g_bw_store);   // v29 watcher, counters only')
            replace(legacy_renderer,
                    '    ps = g_pso_lmap || ms_fn || min_fn ? nil : pso_pend_take(&k);\n    if (ps) g_pp_taken++;',
                    '    uint64_t ds_kicked0 = g_pp_kicked; int ds_taken = 0;\n'
                    '    ps = g_pso_lmap || ms_fn || min_fn ? nil : pso_pend_take(&k);\n'
                    '    if (ps) { g_pp_taken++; ds_taken = 1; }')
            replace(legacy_renderer,
                    '    g_bp_pso_n++; g_bp_pso_ns += bp_now() - bt;\n    if (!ps) { MLOG("[RED] Render pipeline failed',
                    '    g_bp_pso_n++; g_bp_pso_ns += bp_now() - bt;\n'
                    '    dm_ds_watch_pso(ds_taken, g_pso_lmap != NULL, ms_fn || min_fn || g_pso_fsfn != NULL, ps != nil, g_pp_kicked - ds_kicked0, bp_now() - bt, vs->key, fs ? fs->key : "-", g_pass.tw, g_pass.th, S.color.alpha_func);   // v29 watcher\n'
                    '    dm_ds_watch_alpha_miss(S.color.alpha_func, fs ? fs->key : "-");   // delivered alpha, applied=0\n'
                    '    if (!ps) { MLOG("[RED] Render pipeline failed')
            replace(legacy_renderer,
                    '        case OP_BLEND_COLOR: memcpy(S.blend_color, ((const p_blend_color *)a)->rgba, 16); break;',
                    '        case OP_BLEND_COLOR: memcpy(S.blend_color, ((const p_blend_color *)a)->rgba, 16); break;\n'
                    '        case OP_ALPHA_REF: dm_ds_watch_alpha_ref(((const p_alpha_ref *)a)->ref); break;   // v29 watcher only, never applied')
            replace(legacy_renderer,
                    '            case OP_POLY_OFFSET: case OP_VIEWPORTS: case OP_DEPTH_RANGE: case OP_DEPTH_CLAMP: case OP_BLEND_COLOR: case OP_COPY_STRIDE:',
                    '            case OP_POLY_OFFSET: case OP_VIEWPORTS: case OP_DEPTH_RANGE: case OP_DEPTH_CLAMP: case OP_BLEND_COLOR: case OP_ALPHA_REF: case OP_COPY_STRIDE:')
            # primitive-id emulation entry (main0_q via entry_p, dmsh_build below)
            replace(legacy_renderer,
                    '@interface NvShader : NSObject { @public id<MTLFunction> fn, tf_fn, fn_d, fn_u;',
                    '@interface NvShader : NSObject { @public id<MTLFunction> fn, tf_fn, fn_d, fn_u, fn_p; _Atomic int prim_emu;')
            replace(legacy_renderer,
                    '        if (j[@"entry_u"]) {',
                    '        if (j[@"entry_p"]) o->fn_p = [lib newFunctionWithName:j[@"entry_p"]];\n'
                    '        if (j[@"entry_u"]) {')
            replace(legacy_renderer,
                    'static id<MTLRenderPipelineState> pso_build(const pso_key *k, NvShader *vs, NvShader *fs, id<MTLFunction> fsfn, int merged, int specialized, NSError **error) {',
                    'static int g_pso_quiet;   // bake canonical phase: failures counted + first 8 logged there, not one RED line each\n'
                    'static id<MTLRenderPipelineState> pso_build(const pso_key *k, NvShader *vs, NvShader *fs, id<MTLFunction> fsfn, int merged, int specialized, NSError **error) {')
            # AO prim-emu pipeline retry (v13): only on a
            # primitive_id rejection of the plain fragment entry,
            # rebuild the same descriptor with main0_q (fn_p).
            replace(legacy_renderer,
                    '    if (!ps) MLOG("[RED] Pipeline descriptor rejected',
                    '    if (!ps && fs && fs->fn_p && dm_ds_prim_on() && d.fragmentFunction == fs->fn && [why containsString:@"primitive_id"]) {\n'
                    '        d.fragmentFunction = fs->fn_p;   // main0_q: layer = dm_prim [[buffer(28)]]\n'
                    '        NSError *retry = nil;\n'
                    '        ps = [g_dev newRenderPipelineStateWithDescriptor:d error:&retry];   // v17 prim-emu variant: direct, never archive\n'
                    '        if (ps) { atomic_store(&fs->prim_emu, 1); if (error) *error = nil;\n'
                    '            static _Atomic int noted; if (!atomic_exchange(&noted, 1)) MLOG("[ds-black] prim_emu first pipeline vs=%s fs=%s topology=%u entry=main0_q buffer=28", vs->key, fs->key, k->topology);\n'
                    '        } else if (error) *error = retry;\n'
                    '    }\n'
                    '    if (!ps && fs && [why containsString:@"primitive_id"]) MLOG("[ds-black] primitive_id pipeline rejected prim_emu_on=%d fn_p=%d vs=%s fs=%s topology=%u", dm_ds_prim_on(), fs->fn_p != nil, vs->key, fs->key, k->topology);\n'
                    '    if (!ps && !g_pso_quiet) MLOG("[RED] Pipeline descriptor rejected')
            # AO prim-emu attachment store + draw split (v13).
            # sd_att gains imgw (image write) separate from wrote
            # (raster write): an image-only prim-emu pass must not
            # store its attachment tile over the image result.
            replace(legacy_renderer,
                    'typedef struct { uint64_t ser, bytes; uint32_t lv, sl; int idx; uint8_t depth, state, ridx, drawn, why, load, wrote, wwhy; const char *wkey; int wslot; } sd_att;',
                    'typedef struct { uint64_t ser, bytes; uint32_t lv, sl; int idx; uint8_t depth, state, ridx, drawn, why, load, wrote, wwhy, imgw, primemu; const char *wkey; int wslot; } sd_att;')
            replace(legacy_renderer,
                    '    gpu_tex_mark_program_images(pr);\n    if (!tbdr_on()) {',
                    '    gpu_tex_mark_program_images(pr);\n'
                    '    int dm_primemu_draw = pr && pr->sh[1] && atomic_load(&pr->sh[1]->prim_emu);\n'
                    '    if (dm_primemu_draw) {   // imgw separate from raster wrote, even with TBDR off\n'
                    '        int iw = 0; uint32_t cmask = pr->sh[1]->rf.color_mask;\n'
                    '        uint64_t dm_img_ser = 0; int dm_img_tid = 0; unsigned dm_img_layer = 0;   // v31 prim watcher: attachment==image serials\n'
                    '        for (int st = 0; st < 6 && !dm_img_ser; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh) continue;\n'
                    '            for (int i = 0; i < sh->rf.nb; i++) if (sh->rf.b[i].kind == NVN_RB_IMG && sh->rf.b[i].rw && sh->rf.b[i].reg < 32) { uint64_t hh = S.img[st][sh->rf.b[i].reg]; dm_img_tid = (int)(hh & 0xfffff); dm_img_ser = h_ser(hh); if (dm_img_tid > 0 && dm_img_tid < g_ntreg && g_treg[dm_img_tid].has_v && g_treg[dm_img_tid].v.set_layers) dm_img_layer = g_treg[dm_img_tid].v.min_layer; break; } }\n'
                    '        for (int st = 0; st < 6; st++) { __unsafe_unretained NvShader *sh = pr->sh[st]; if (!sh) continue;\n'
                    '            for (int i = 0; i < sh->rf.nb; i++) if (sh->rf.b[i].kind == NVN_RB_IMG && sh->rf.b[i].rw) iw = 1; }\n'
                    '        for (int i = 0; i < g_nsd; i++) { sd_att *t = &g_sd[i]; t->primemu = 1; if (iw) t->imgw = 1;\n'
                    '            if (t->depth == 0 && t->idx >= 0 && (((S.chmask.mask >> (4 * t->idx)) & 0xf) || (cmask >> t->idx & 1))) t->wrote = 1;\n'
                    '            else if (t->depth == 1 && S.ds.dw) t->wrote = 1;\n'
                    '            else if (t->depth == 2 && S.ds.st && (S.st_wmask[0] || S.st_wmask[1]) && (S.ds.fail_f != NVN_STENCIL_OP_KEEP || S.ds.zfail_f != NVN_STENCIL_OP_KEEP || S.ds.zpass_f != NVN_STENCIL_OP_KEEP || S.ds.fail_b != NVN_STENCIL_OP_KEEP || S.ds.zfail_b != NVN_STENCIL_OP_KEEP || S.ds.zpass_b != NVN_STENCIL_OP_KEEP)) t->wrote = 1;\n'
                    '            dm_ds_watch_prim(t->ser, t->lv, t->sl, t->idx, t->depth, dm_img_ser, dm_img_tid, dm_img_layer, S.chmask.mask, cmask, t->load, t->imgw, t->wrote); }   // v31 watcher only\n'
                    '    }\n'
                    '    if (!tbdr_on()) {')
            replace(legacy_renderer,
                    '        if (image_write) { t->wrote = 1; t->wwhy = 1; }',
                    '        if (image_write && dm_primemu_draw) { t->primemu = 1; t->imgw = 1; }   // image-only: not a raster write\n'
                    '        else if (image_write) { t->wrote = 1; t->wwhy = 1; }')
            replace(legacy_renderer,
                    '        for (int i = 0; i < g_nsd; i++) { sd_att *t = &g_sd[i];\n'
                    '            if (t->depth == 1) [g_enc setDepthStoreAction:MTLStoreActionStore]; else if (t->depth == 2) [g_enc setStencilStoreAction:MTLStoreActionStore]; else [g_enc setColorStoreAction:MTLStoreActionStore atIndex:(NSUInteger)t->idx]; }',
                    '        for (int i = 0; i < g_nsd; i++) { sd_att *t = &g_sd[i];\n'
                    '            int prim_dc = t->primemu && t->imgw && !t->wrote;   // image-only prim-emu: tile store would clobber image\n'
                    '            if (t->primemu) dm_ds_store_note(t->idx, t->depth, t->imgw, t->wrote, prim_dc);\n'
                    '            MTLStoreAction sa = prim_dc ? MTLStoreActionDontCare : MTLStoreActionStore;\n'
                    '            if (t->depth == 1) [g_enc setDepthStoreAction:sa]; else if (t->depth == 2) [g_enc setStencilStoreAction:sa]; else [g_enc setColorStoreAction:sa atIndex:(NSUInteger)t->idx]; }')
            replace(legacy_renderer,
                    '        int dead = t->state == 2 || udc_dead || xvdead; MTLStoreAction sa = dead ? MTLStoreActionDontCare : MTLStoreActionStore;',
                    '        int prim_dc = t->primemu && t->imgw && !t->wrote;\n'
                    '        if (t->primemu) dm_ds_store_note(t->idx, t->depth, t->imgw, t->wrote, prim_dc);\n'
                    '        int dead = t->state == 2 || udc_dead || xvdead || prim_dc; MTLStoreAction sa = dead ? MTLStoreActionDontCare : MTLStoreActionStore;')
            # Layer 0 bound for every prim-emu draw (gate-fail and
            # indexed/indirect fallthrough), split overrides per k.
            replace(legacy_renderer,
                    '    if (pr->sh[1] && pr->sh[1]->zero_image_variant) [en setFragmentBytes:g_zero_image_layout length:sizeof g_zero_image_layout atIndex:29];',
                    '    if (pr->sh[1] && pr->sh[1]->zero_image_variant) [en setFragmentBytes:g_zero_image_layout length:sizeof g_zero_image_layout atIndex:29];\n'
                    '    if (pr->sh[1] && atomic_load(&pr->sh[1]->prim_emu)) { uint32_t dm_prim0 = 0; [en setFragmentBytes:&dm_prim0 length:sizeof dm_prim0 atIndex:28]; }')
            replace(legacy_renderer,
                    '    } else if (dw) {\n'
                    '        if (dw->count && (dw->instances > 1 || dw->base_instance)) enc_r_draw_instanced(en, mp, dw->first, dw->count, dw->instances > 0 ? dw->instances : 1, dw->base_instance);\n'
                    '        else if (dw->count) enc_r_draw(en, mp, dw->first, dw->count);',
                    '    } else if (dw && pr->sh[1] && atomic_load(&pr->sh[1]->prim_emu)) {\n'
                    '        if (!dw->ind && prim == 4 && dw->count == 12 && dw->instances <= 1 && !dw->base_instance) {\n'
                    '            static int noted; if (!noted++) MLOG("[ds-black] prim_emu first draw vs=%s fs=%s prim=%d first=%d count=%d instances=%d base_instance=%d ind=%#llx target=%lux%lu cfmt=%u topology=%u split=4x3", pr->sh[0] ? pr->sh[0]->key : "-", pr->sh[1]->key, prim, dw->first, dw->count, dw->instances, dw->base_instance, (unsigned long long)dw->ind, (unsigned long)tw, (unsigned long)th, g_pass.cfmt[0], (unsigned)mp);\n'
                    '            for (uint32_t k = 0; k < 4; k++) { [en setFragmentBytes:&k length:sizeof k atIndex:28]; enc_r_draw(en, mp, dw->first + 3 * k, 3); }\n'
                    '            dm_prim_subdraws += 4;\n'
                    '        } else {   // gate fail: layer 0 already bound, draw whole\n'
                    '            dm_prim_gate_rejects++;\n'
                    '            static int rej; if (rej++ < 8) MLOG("[ds-black] prim_emu gate reject vs=%s fs=%s prim=%d first=%d count=%d instances=%d base_instance=%d ind=%#llx target=%lux%lu fallthrough=layer0", pr->sh[0] ? pr->sh[0]->key : "-", pr->sh[1]->key, prim, dw->first, dw->count, dw->instances, dw->base_instance, (unsigned long long)dw->ind, (unsigned long)tw, (unsigned long)th);\n'
                    '            if (dw->count && (dw->instances > 1 || dw->base_instance)) enc_r_draw_instanced(en, mp, dw->first, dw->count, dw->instances > 0 ? dw->instances : 1, dw->base_instance);\n'
                    '            else if (dw->count) enc_r_draw(en, mp, dw->first, dw->count);\n'
                    '        }\n'
                    '    } else if (dw) {\n'
                    '        if (dw->count && (dw->instances > 1 || dw->base_instance)) enc_r_draw_instanced(en, mp, dw->first, dw->count, dw->instances > 0 ? dw->instances : 1, dw->base_instance);\n'
                    '        else if (dw->count) enc_r_draw(en, mp, dw->first, dw->count);')
            replace(legacy_renderer,
                    '    if (!ps) { MLOG("[RED] Render pipeline failed vs=%s fs=%s pass=%llu formats=%u/%u/%u depth=%d/%d bound-depth=%llu dt=%d dw=%d topology=%u: %s", vs->key, fs ? fs->key : "-", (unsigned long long)g_pass.serial, k.cfmt[0], k.dfmt, k.sfmt, g_pass.hd, g_pass.hs, (unsigned long long)(R.rt.depth ? R.rt.depth->serial : 0), S.ds.dt, S.ds.dw, k.topology, e.localizedDescription.UTF8String); hm_put_id(&g_pso_fail, &k, NSNull.null);',
                    '    if (!ps) { MLOG("[RED] Render pipeline failed vs=%s fs=%s pass=%llu formats=%u/%u/%u depth=%d/%d bound-depth=%llu dt=%d dw=%d topology=%u: %s", vs->key, fs ? fs->key : "-", (unsigned long long)g_pass.serial, k.cfmt[0], k.dfmt, k.sfmt, g_pass.hd, g_pass.hs, (unsigned long long)(R.rt.depth ? R.rt.depth->serial : 0), S.ds.dt, S.ds.dw, k.topology, e.localizedDescription.UTF8String);\n'
                    '        dm_ds_black_note("pipeline", e.localizedDescription.UTF8String);\n'
                    '        MLOG("[ds-black] pass=%llu target=%ux%u fmt=%u topology=%u vs=%s fs=%s exposure=unknown(not host state) cond_skip=%llu cond_draw=%llu cond_unknown=%llu prim_layer_note=AO-image-320x180x4-layer-from-primitive_id prim_emu=main0_q-split4x3", (unsigned long long)g_pass.serial, R.rt.n && R.rt.color[0] ? R.rt.color[0]->d.width : 0, R.rt.n && R.rt.color[0] ? R.rt.color[0]->d.height : 0, k.cfmt[0], k.topology, vs->key, fs ? fs->key : "-", (unsigned long long)ds_cond_skip, (unsigned long long)ds_cond_draw, (unsigned long long)ds_cond_unknown);\n'
                    '        hm_put_id(&g_pso_fail, &k, NSNull.null);')
            # Conditional rendering for this title (profile key, see
            # dm/games/README.md render_cond: without it conditional
            # clears all run and the 3D scene can come out black).
            replace('dm/games/01004AB00A260000/game.tsv', 'pad_layout\tfull\n',
                    'pad_layout\tfull\nrender_cond\ton\n')
            # 60 fps runtime cuts (proven profile patches, env toggle)
            replace('dm/host/hle_fpslock.c',
                    'void dm_fps_lock_tick(void) {\n    witcher_fps_tick();',
                    'static void ds_fps_tick(void) {\n'
                    '    // Dark Souls Remastered 1.0.3 (build df3766a2...): re-apply\n'
                    '    // the two proven 60 fps cuts from the game profile\n'
                    '    // (patches.py) at runtime, because the shipped inputs carry\n'
                    '    // the original 30 fps words. Limiter constant main+0x706fa4\n'
                    '    // mov w1,#30 -> #60; fixed step load main+0x667904\n'
                    '    // 1/30 -> 1/60. DM_DS_FPS=30 restores the original words.\n'
                    '    // Words are verified before any write; another build or an\n'
                    '    // unexpected word leaves timing untouched.\n'
                    '    static int state, target; static uint8_t *ds_base;\n'
                    '    if (state < 0) return;\n'
                    '    if (!state) {\n'
                    '        state = -1;\n'
                    '        for (int i = 0; i < g_nmod; i++)\n'
                    '            if (!strcmp(g_mod[i].name, "main") &&\n'
                    '                !strcmp(g_mod[i].build_id, "df3766a2bb651a3e822828abf10b6f7b"))\n'
                    '                ds_base = g_mod[i].base;\n'
                    '        if (!ds_base) return;\n'
                    '        const char *e = getenv("DM_DS_FPS");\n'
                    '        target = e ? atoi(e) : 60;\n'
                    '        if (target != 30 && target != 60) {\n'
                    '            LOG("[RED] DM_DS_FPS=%s: must be 30 or 60; leaving frame timing", e);\n'
                    '            return;\n'
                    '        }\n'
                    '        state = 1;\n'
                    '    }\n'
                    '    static const struct { uint32_t off, orig, cut; } cuts[2] = {\n'
                    '        {0x706fa4, 0x321f0fe1u, 0x52800781u},\n'
                    '        {0x667904, 0xbd46ed08u, 0xbd483508u}};\n'
                    '    uint32_t cur[2];\n'
                    '    for (int i = 0; i < 2; i++)\n'
                    '        if (!rd((uint64_t)(ds_base + cuts[i].off), &cur[i], 4) ||\n'
                    '            (cur[i] != cuts[i].orig && cur[i] != cuts[i].cut)) {\n'
                    '            static int noted;\n'
                    '            if (!noted++) LOG("[RED] main: DS frame-timing word at +%#x is %#x, expected %#x/%#x; leaving timing", cuts[i].off, cur[i], cuts[i].orig, cuts[i].cut);\n'
                    '            return;\n'
                    '        }\n'
                    '    // CRASH FIX 2026-12-27: never write these words at runtime.\n'
                    '    // Device log proved SIGBUS in dm_fps_lock_tick writing\n'
                    '    // main+0x706fa4: signed __TEXT is prot=0x5 read/execute.\n'
                    '    // The 60 fps cuts are now baked into main.patched.bin\n'
                    '    // (private inputs-v2) before signing; this tick only\n'
                    '    // verifies and logs once. DM_DS_FPS cannot unpatch code.\n'
                    '    static int noted;\n'
                    '    if (!noted++) LOG("[unified-log] DS frame timing baked words %#x %#x target=%d runtime_write=never (signed TEXT crash guard)", cur[0], cur[1], target);\n'
                    '    state = -1;\n'
                    '}\n'
                    'void dm_fps_lock_tick(void) {\n    ds_fps_tick();\n    witcher_fps_tick();')
            replace('dm/host/hle_fpslock.c', '#include <mach/mach.h>',
                    '#include <mach/mach.h>\n#include <libkern/OSCacheControl.h>')
            # Translator: primitive-id emulation entry main0_q (rename
            # from main0_p busts the pipeline archive identity)
            replace('dm/gfx/tools/dmsh_build.py', 'def fs_dual(src):',
                    'def fs_prim_emu(src):\n'
                    '    """A primitive_id-free copy of fragment main0 as main0_q, with\n'
                    '    primitive_id := dm_prim, a host-supplied constant uint at\n'
                    '    [[buffer(28)]]. A13 rejects [[primitive_id]]; the host\n'
                    '    retries only on that rejection and splits the 4-triangle\n'
                    '    AO draw into 4 subdraws with dm_prim = layer 0..3 (the\n'
                    '    shader writes image layer = primitive_id, c15[14+prim],\n'
                    '    c15[10+(prim&3)]). Returns extra source or None."""\n'
                    '    if "[[primitive_id]]" not in src: return None\n'
                    '    if "[[buffer(28)]]" in src: return None\n'
                    '    print("fs_prim_emu: primitive_id present, form:", src[max(0,src.find("[[primitive_id]]")-120):src.find("[[primitive_id]]")+40].replace(chr(10)," | "))\n'
                    '    m = re.search(r"^.*\\bfragment\\s+\\w+\\s+main0\\s*\\(", src, re.M)\n'
                    '    if not m: return None\n'
                    '    body = re.sub(r"\\bmain0\\s*\\(", "main0_q(", src[m.start():], count=1)\n'
                    '    struct_p = ""\n'
                    '    pm = re.search(r"\\b(?:uint|int)\\s+(\\w+)\\s*\\[\\[primitive_id\\]\\]", body)\n'
                    '    if pm:\n'
                    '        name = pm.group(1)\n'
                    '        body = re.sub(r",\\s*(?:uint|int)\\s+" + name + r"\\s*\\[\\[primitive_id\\]\\]", "", body, count=1)\n'
                    '        body = re.sub(r"(?:uint|int)\\s+" + name + r"\\s*\\[\\[primitive_id\\]\\]\\s*,\\s*", "", body, count=1)\n'
                    '        if "[[primitive_id]]" in body: return None\n'
                    '    else:\n'
                    '        st = None\n'
                    '        for cand in re.finditer(r"struct\\s+(\\w+)\\s*\\{(.*?)\\};", src, re.S):\n'
                    '            if "[[primitive_id]]" in cand.group(2): st = cand; break\n'
                    '        if not st: return None\n'
                    '        mm = re.search(r"(?:uint|int)\\s+(\\w+)\\s*\\[\\[primitive_id\\]\\]\\s*;", st.group(2))\n'
                    '        if not mm: return None\n'
                    '        name = mm.group(1)\n'
                    '        inner = re.sub(r"[^;{}]*\\[\\[primitive_id\\]\\]\\s*;", "", st.group(2), count=1)\n'
                    '        struct_p = "struct " + st.group(1) + "_p\\n{" + inner + "};\\n"\n'
                    '        body = re.sub(r"\\b" + st.group(1) + r"\\b", st.group(1) + "_p", body, count=1)\n'
                    '        body = re.sub(r"\\b\\w+\\." + name + r"\\b", name, body)\n'
                    '        if "[[primitive_id]]" in body: return None\n'
                    '    sig = body.find("("); depth = 0; end = -1\n'
                    '    for j in range(sig, len(body)):\n'
                    '        if body[j] == "(": depth += 1\n'
                    '        elif body[j] == ")":\n'
                    '            depth -= 1\n'
                    '            if depth == 0: end = j; break\n'
                    '    if end < 0: return None\n'
                    '    pname = "dm_prim" if name != "dm_prim" else "dm_prim_in"\n'
                    '    sep = "" if not body[sig + 1:end].strip() else ", "\n'
                    '    body = body[:end] + sep + f"constant uint &{pname} [[buffer(28)]]" + body[end:]\n'
                    '    i = body.find("{", end)\n'
                    '    if i < 0: return None\n'
                    '    body = body[:i + 1] + f"\\n    uint {name} = {pname};   // main0_q: prim_emu layer (A13)" + body[i + 1:]\n'
                    '    return "\\n" + struct_p + body\n'
                    '\n'
                    'def fs_dual(src):')
            replace('dm/gfx/tools/dmsh_build.py',
                    "    fu, fmask = fs_uint(src) if j['stage'] == 'ps' else (None, 0)",
                    "    fp = fs_prim_emu(src) if j['stage'] == 'ps' else None   # prim-emu entry main0_q (see fs_prim_emu)\n"
                    "    fu, fmask = fs_uint(src) if j['stage'] == 'ps' else (None, 0)")
            replace('dm/gfx/tools/dmsh_build.py',
                    "    if fu or fd: plain = src; open(msl, 'w').write((fu or src) + (fd or ''))",
                    "    if fu or fd or fp: plain = src; open(msl, 'w').write((fu or src) + (fd or '') + (fp or ''))")
            replace('dm/gfx/tools/dmsh_build.py',
                    "        if not lay and not fu and not fd: return 'metal failed', str(e)[:160], None",
                    "        if not lay and not fu and not fd and not fp: return 'metal failed', str(e)[:160], None")
            replace('dm/gfx/tools/dmsh_build.py',
                    "        open(msl, 'w').write(plain); lay = fu = fd = None",
                    "        open(msl, 'w').write(plain); lay = fu = fd = fp = None")
            replace('dm/gfx/tools/dmsh_build.py',
                    "            **({'entry_layer': 'main0_l', 'entry_layer_z': 'main0_lz', 'layer_from': lay} if lay else {}), **({'entry_u': 'main0_u'} if fu else {}), **({'entry_m': 'main0_m', 'uint_mask_m': fmask} if fu and fmask else {}), **({'entry_d': 'main0_d'} if fd else {}),",
                    "            **({'entry_layer': 'main0_l', 'entry_layer_z': 'main0_lz', 'layer_from': lay} if lay else {}), **({'entry_u': 'main0_u'} if fu else {}), **({'entry_m': 'main0_m', 'uint_mask_m': fmask} if fu and fmask else {}), **({'entry_d': 'main0_d'} if fd else {}), **({'entry_p': 'main0_q'} if fp else {}),")
            # Unified deep log (Hamza 2026-12-27: all logs in ONE
            # place, deeper, log everything). Documents/log.txt is
            # append-only across sessions with a session header;
            # legacy log.prev.txt + Logs/previous-*.txt +
            # Logs/Crashes/crash-*.txt are merged into it once
            # (tail-capped) and removed, so one file holds launcher,
            # bake, [ds], black, input, lifecycle and crash sections.
            # Cap: never over 5 MB (rotate 4.8 MB, keep 2.4 MB tail). Crash handler already
            # writes [dm] CRASH to stderr = this same file.
            replace('dm/ios/Sources/main.m',
                    '    // Log: the host only writes to stderr; redirect it to Documents/log.txt (the previous one is kept as log.prev.txt), retrieve it from the Files app when something goes wrong\n'
                    '    NSString *log = [doc stringByAppendingPathComponent:@"log.txt"], *prev = [doc stringByAppendingPathComponent:@"log.prev.txt"];\n'
                    '    // Keep a bounded history across repeated launches: the report being\n'
                    '    // investigated must survive the player\'s attempts to reopen the game.\n'
                    '    NSString *history = [doc stringByAppendingPathComponent:@"Logs"];\n'
                    '    [fm createDirectoryAtPath:history withIntermediateDirectories:YES attributes:nil error:nil];\n'
                    '    // Do not rotate away the evidence if a crash archive could not be made.\n'
                    '    if (!dm_archive_crash_log(log, history) || !dm_archive_crash_log(prev, history)) {\n'
                    '        NSLog(@"[RED] boot: cannot preserve crash log; existing reports retained");\n'
                    '        return 0;\n'
                    '    }\n'
                    '    if ([fm fileExistsAtPath:prev]) {\n'
                    '        NSString *last = [history stringByAppendingPathComponent:@"previous-4.txt"];\n'
                    '        [fm removeItemAtPath:last error:nil];\n'
                    '        for (int i = 3; i >= 1; i--) {\n'
                    '            NSString *a = [history stringByAppendingPathComponent:[NSString stringWithFormat:@"previous-%d.txt", i]];\n'
                    '            NSString *b = [history stringByAppendingPathComponent:[NSString stringWithFormat:@"previous-%d.txt", i + 1]];\n'
                    '            [fm moveItemAtPath:a toPath:b error:nil];\n'
                    '        }\n'
                    '        [fm moveItemAtPath:prev toPath:[history stringByAppendingPathComponent:@"previous-1.txt"] error:nil];\n'
                    '    }\n'
                    '    [fm moveItemAtPath:log toPath:prev error:nil];\n'
                    '    if (freopen(log.fileSystemRepresentation, "w", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);\n'
                    '    else NSLog(@"[RED] boot: cannot open Documents log (errno %d)", errno);',
                    '    // [unified-log] ONE log file: Documents/log.txt, append\n'
                    '    // across sessions, everything in one place.\n'
                    '    NSString *log = [doc stringByAppendingPathComponent:@"log.txt"];\n'
                    '    {   // merge legacy separate logs once, then remove them\n'
                    '        NSMutableArray<NSString *> *legacy = [NSMutableArray array];\n'
                    '        NSString *prev = [doc stringByAppendingPathComponent:@"log.prev.txt"];\n'
                    '        if ([fm fileExistsAtPath:prev]) [legacy addObject:prev];\n'
                    '        NSString *hist = [doc stringByAppendingPathComponent:@"Logs"];\n'
                    '        for (NSString *n in [fm contentsOfDirectoryAtPath:hist error:nil])\n'
                    '            if ([n hasSuffix:@".txt"]) [legacy addObject:[hist stringByAppendingPathComponent:n]];\n'
                    '        NSString *cr = [hist stringByAppendingPathComponent:@"Crashes"];\n'
                    '        for (NSString *n in [fm contentsOfDirectoryAtPath:cr error:nil])\n'
                    '            if ([n hasSuffix:@".txt"]) [legacy addObject:[cr stringByAppendingPathComponent:n]];\n'
                    '        if (legacy.count) {\n'
                    '            NSFileHandle *out = [NSFileHandle fileHandleForWritingAtPath:log];\n'
                    '            if (!out) { [fm createFileAtPath:log contents:nil attributes:nil]; out = [NSFileHandle fileHandleForWritingAtPath:log]; }\n'
                    '            [out seekToEndOfFile];\n'
                    '            for (NSString *f in legacy) {\n'
                    '                NSData *d = [NSData dataWithContentsOfFile:f];\n'
                    '                if (d.length > 1048576) d = [d subdataWithRange:NSMakeRange(d.length - 1048576, 1048576)];\n'
                    '                [out writeData:[[NSString stringWithFormat:@"\\n[unified-log] imported legacy %@ (%lu bytes tail)\\n", f.lastPathComponent, (unsigned long)d.length] dataUsingEncoding:NSUTF8StringEncoding]];\n'
                    '                if (d) [out writeData:d];\n'
                    '                [fm removeItemAtPath:f error:nil];\n'
                    '            }\n'
                    '            [out synchronizeFile]; [out closeFile];\n'
                    '            [fm removeItemAtPath:hist error:nil];\n'
                    '        }\n'
                    '    }\n'
                    '    // cap=5000000-keep-2400000: Hamza log must not pass 5 MB.\n'
                    '    // Rotate at 4.8 MB (startup + 1 s runtime check), keep the\n'
                    '    // last 2.4 MB tail in the same single file, so a crash tail\n'
                    '    // at EOF survives rotation and the next session.\n'
                    '    void (^ds_log_rotate)(void) = ^{\n'
                    '        @autoreleasepool {\n'
                    '            NSDictionary *at = [NSFileManager.defaultManager attributesOfItemAtPath:log error:nil];\n'
                    '            unsigned long long sz = [at[NSFileSize] unsignedLongLongValue];\n'
                    '            if (sz <= 4800000) return;\n'
                    '            NSFileHandle *in = [NSFileHandle fileHandleForReadingAtPath:log];\n'
                    '            if (!in) return;\n'
                    '            [in seekToFileOffset:sz - 2400000];\n'
                    '            NSMutableData *tail = [[in readDataToEndOfFile] mutableCopy]; [in closeFile];\n'
                    '            const char *bytes = tail.bytes; NSUInteger cut = 0;\n'
                    '            while (cut < tail.length && cut < 65536 && bytes[cut] != 10) cut++;\n'
                    '            if (cut < tail.length && bytes[cut] == 10) [tail replaceBytesInRange:NSMakeRange(0, cut + 1) withBytes:NULL length:0];\n'
                    '            NSString *marker = [NSString stringWithFormat:@"[unified-log] rotated cap=5000000 keep=2400000 dropped=%llu crash-tail-preserved\\n", sz - tail.length];\n'
                    '            NSMutableData *out = [[marker dataUsingEncoding:NSUTF8StringEncoding] mutableCopy]; [out appendData:tail];\n'
                    '            NSString *tmp = [log stringByAppendingString:@".rotate"];\n'
                    '            if (![out writeToFile:tmp atomically:NO]) return;\n'
                    '            NSFileHandle *sync = [NSFileHandle fileHandleForWritingAtPath:tmp]; [sync synchronizeFile]; [sync closeFile];\n'
                    '            fflush(stderr);\n'
                    '            if (rename(tmp.fileSystemRepresentation, log.fileSystemRepresentation) != 0) return;\n'
                    '            if (freopen(log.fileSystemRepresentation, "a", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);\n'
                    '            fprintf(stderr, "[unified-log] rotation live cap=5000000 keep=2400000\\n"); fflush(stderr);\n'
                    '        }\n'
                    '    };\n'
                    '    ds_log_rotate();\n'
                    '    if (freopen(log.fileSystemRepresentation, "a", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);\n'
                    '    else NSLog(@"[RED] boot: cannot open Documents log (errno %d)", errno);\n'
                    '    fprintf(stderr, "\\n[unified-log] ===== session start %s build=hard-core-2-v31 overlay=31 bundle=%s version=%s ios=%s device=%s unified=Documents/log.txt cap=5000000-keep-2400000 =====\\n",\n'
                    '            [[NSDate date] description].UTF8String,\n'
                    '            NSBundle.mainBundle.bundleIdentifier.UTF8String ?: "?",\n'
                    '            [NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] ? [[NSBundle.mainBundle objectForInfoDictionaryKey:@"CFBundleShortVersionString"] UTF8String] : "?",\n'
                    '            UIDevice.currentDevice.systemVersion.UTF8String,\n'
                    '            UIDevice.currentDevice.model.UTF8String);\n'
                    '    fflush(stderr);\n'
                    '    dispatch_async(dispatch_get_global_queue(QOS_CLASS_BACKGROUND, 0), ^{ for (;;) { sleep(1); ds_log_rotate(); } });')

            # ---- overlay v22: safe TBDR split subset + pipeline LRU ----
            # Device proof (overlay21): gate complete, runtime_new=0,
            # attachment load/store 100-179MB/frame, thermal 2, resident
            # exact 26,444 + fill, footprint 1,812MB. Full TBDR set stays
            # OFF (bindless readers missed -> black risk). Undo:
            # v26 numbers proved load-elision cov=0 all session and
            # unwritten-store udc=3767 total (~0 MB/frame) while per-draw
            # wrote-scan ran every draw; both removed exactly. Only
            # on-demand depth/stencil attach omission stays (ds_attach
            # 329,940, ~17.5 passes/frame proven). DM_DS_TBDR_SAFE=0
            # restores exact old ds-attach behaviour. Store lookahead/
            # XV/same-target/hoist/fuse/zskip stay off.
            replace(legacy_renderer,
                    'int dm_nvn_ruler_truth(void) { tbdr_on(); return g_ruler_truth; }',
                    'int dm_nvn_ruler_truth(void) { tbdr_on(); return g_ruler_truth; }\n'
                    '_Atomic uint64_t g_ds_safe_cov_n, g_ds_safe_ds_n, g_ds_safe_udc_n;\n'
                    'static int ds_safe_tbdr_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_DS_TBDR_SAFE"); v = !(e && !strcmp(e, "0")); MLOG("[ds-gpu] safe-tbdr subset=%d (ds-attach only; cov/udc undone cov=0 udc~0; full TBDR off, bindless-safe; DM_DS_TBDR_SAFE=0 opt-out)", v); } return v && !tbdr_on(); }')
            replace(legacy_renderer,
                    'int need = g_enc || !tbdr_on() ? 3 : pass_ds_need(), mode = defer_q_draw ? 0 : need == 0 ? 2 : need == 2 ? 3 : need == 1 ? 4 : 0;',
                    'int need = g_enc || !(tbdr_on() || ds_safe_tbdr_on()) ? 3 : pass_ds_need(), mode = defer_q_draw ? 0 : need == 0 ? 2 : need == 2 ? 3 : need == 1 ? 4 : 0; if (mode && !tbdr_on()) atomic_fetch_add(&g_ds_safe_ds_n, 1);')
            # pipeline LRU touch on cache hit (dm_bake.inc defines it)
            replace(legacy_renderer,
                    'static void dm_bake_suspend_flush(void);',
                    'static void dm_bake_suspend_flush(void);\nstatic void dm_pso_touch(const void *k);')
            replace(legacy_renderer,
                    '    __unsafe_unretained id<MTLRenderPipelineState> cached = hm_get_id(&g_pso, &k);\n    if (cached) return cached;\n    pso_pend_harvest();\n    cached = hm_get_id(&g_pso, &k);\n    if (cached) return cached;',
                    '    __unsafe_unretained id<MTLRenderPipelineState> cached = hm_get_id(&g_pso, &k);\n    if (cached) { dm_pso_touch(&k); return cached; }\n    pso_pend_harvest();\n    cached = hm_get_id(&g_pso, &k);\n    if (cached) { dm_pso_touch(&k); return cached; }')

            # English pre-settings: every user-facing Chinese string in
            # the classic iOS front end, string by string. The launcher
            # dictionary values become their English keys (70 entries);
            # cloud-save, FPS label, alerts and pad labels translated.
            for old, new in (
                    ("\"Game\": \"游戏\"", "\"Game\": \"Game\""),
                    ("\"Frame generation\": \"插帧\"", "\"Frame generation\": \"Frame generation\""),
                    ("\"Off\": \"关闭\"", "\"Off\": \"Off\""),
                    ("\"Optical flow (experimental)\": \"光流插帧（实验性）\"", "\"Optical flow (experimental)\": \"Optical flow (experimental)\""),
                    ("\"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\": \"每两个真实帧之间生成一张中间画面。此模式使用图像光流，不是 Apple MetalFX 原生插帧；开启时真实目标最高 60 帧，争取 120Hz 显示。快速移动的文字、界面可能变形。\"", "\"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\": \"Generates one intermediate picture per real frame. Uses image optical flow, not the MetalFX frame interpolator. Real target is at most 60 for 120 Hz output; fast HUD motion may show artifacts.\""),
                    ("\"Controls\": \"操作\"", "\"Controls\": \"Controls\""),
                    ("\"Performance\": \"性能\"", "\"Performance\": \"Performance\""),
                    ("\"Version\": \"版本\"", "\"Version\": \"Version\""),
                    ("\"Play\": \"开始游戏\"", "\"Play\": \"Play\""),
                    ("\"Reset to tested defaults\": \"恢复已验证的默认设置\"", "\"Reset to tested defaults\": \"Reset to tested defaults\""),
                    ("\"Brings back all settings this game was tested with.\": \"恢复此游戏经过测试的默认设置。\"", "\"Brings back all settings this game was tested with.\": \"Brings back all settings this game was tested with.\""),
                    ("\"Memory available\": \"可用内存\"", "\"Memory available\": \"Memory available\""),
                    ("\"Set at launch\": \"由启动参数设定\"", "\"Set at launch\": \"Set at launch\""),
                    ("\"Set by an env file\": \"由配置文件设定\"", "\"Set by an env file\": \"Set by an env file\""),
                    ("\"Frame rate\": \"目标帧率\"", "\"Frame rate\": \"Frame rate\""),
                    ("\"30 fps\": \"30 帧/秒\"", "\"30 fps\": \"30 fps\""),
                    ("\"60 fps\": \"60 帧/秒\"", "\"60 fps\": \"60 fps\""),
                    ("\"120 fps\": \"120 帧/秒\"", "\"120 fps\": \"120 fps\""),
                    ("\"Experimental engine timing target; actual performance and game speed need device testing.\": \"实验性帧率目标；实际帧率和游戏速度需要实机测试。\"", "\"Experimental engine timing target; actual performance and game speed need device testing.\": \"Experimental engine timing target; actual performance and game speed need device testing.\""),
                    ("\"Original 30 fps\": \"原版 30 帧/秒\"", "\"Original 30 fps\": \"Original 30 fps\""),
                    ("\"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\": \"解除 30 帧限制，并按实际经过时间推进游戏。实际帧率取决于设备性能。\"", "\"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\": \"Removes the 30 fps limit with variable game timing. Actual frame rate depends on device performance.\""),
                    ("\"Unavailable pending shader fix\": \"等待着色器修复，暂不可用\"", "\"Unavailable pending shader fix\": \"Unavailable pending shader fix\""),
                    ("\"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\": \"此游戏的双源混合着色器仍需修复，暂时使用已能运行的标准渲染管线。\"", "\"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\": \"This game needs a dual-source shader variant before Metal 4 pipelines can be enabled.\""),
                    ("\"Dynamic resolution\": \"动态分辨率\"", "\"Dynamic resolution\": \"Dynamic resolution\""),
                    ("\"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\": \"根据负载在 70% 至 100% 之间调整分辨率。关闭后使用所选主机模式的完整分辨率。\"", "\"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\": \"Adjusts resolution between 70% and 100% under load. Turn off to keep full resolution for the selected console mode.\""),
                    ("\"Render scale\": \"内部渲染比例\"", "\"Render scale\": \"Render scale\""),
                    ("\"Console mode\": \"主机模式\"", "\"Console mode\": \"Console mode\""),
                    ("\"Docked\": \"底座模式\"", "\"Docked\": \"Docked\""),
                    ("\"Handheld\": \"掌机模式\"", "\"Handheld\": \"Handheld\""),
                    ("\"Upscaling\": \"超分辨率\"", "\"Upscaling\": \"Upscaling\""),
                    ("\"Standard\": \"标准缩放（关闭超分）\"", "\"Standard\": \"Standard\""),
                    ("\"MetalFX\": \"MetalFX 超分辨率\"", "\"MetalFX\": \"MetalFX\""),
                    ("\"Uses more GPU time and can increase heat.\": \"需要额外 GPU 运算，可能增加发热；是否更流畅取决于内部渲染分辨率和设备性能。\"", "\"Uses more GPU time and can increase heat.\": \"Uses more GPU time and can increase heat.\""),
                    ("\"Game language\": \"游戏语言\"", "\"Game language\": \"Game language\""),
                    ("\"Display mode\": \"显示模式\"", "\"Display mode\": \"Display mode\""),
                    ("\"Window\": \"窗口\"", "\"Window\": \"Window\""),
                    ("\"Fullscreen\": \"全屏\"", "\"Fullscreen\": \"Fullscreen\""),
                    ("\"Frame-rate counter\": \"显示实际帧率\"", "\"Frame-rate counter\": \"Frame-rate counter\""),
                    ("\"Touch feedback\": \"触控振动反馈\"", "\"Touch feedback\": \"Touch feedback\""),
                    ("\"Game rumble\": \"游戏振动\"", "\"Game rumble\": \"Game rumble\""),
                    ("\"Rumble strength\": \"振动强度\"", "\"Rumble strength\": \"Rumble strength\""),
                    ("\"Rumble cutoff\": \"振动过滤阈值\"", "\"Rumble cutoff\": \"Rumble cutoff\""),
                    ("\"Frame buffering\": \"帧缓冲\"", "\"Frame buffering\": \"Frame buffering\""),
                    ("\"Up to one frame more display latency.\": \"可能增加最多一帧的显示延迟。\"", "\"Up to one frame more display latency.\": \"Up to one frame more display latency.\""),
                    ("\"Metal 4 pipelines\": \"Metal 4 渲染管线\"", "\"Metal 4 pipelines\": \"Metal 4 pipelines\""),
                    ("\"Keeps a pipeline archive; uses more memory.\": \"保留渲染管线缓存，会占用更多内存。\"", "\"Keeps a pipeline archive; uses more memory.\": \"Keeps a pipeline archive; uses more memory.\""),
                    ("\"Pipeline prebuild\": \"预编译渲染管线\"", "\"Pipeline prebuild\": \"Pipeline prebuild\""),
                    ("\"The first start waits a few minutes for it, once.\": \"首次启动可能需要等待几分钟，完成后不必重复等待。\"", "\"The first start waits a few minutes for it, once.\": \"The first start waits a few minutes for it, once.\""),
                    ("\"Encode thread\": \"独立渲染编码线程\"", "\"Encode thread\": \"Encode thread\""),
                    ("\"Hold frames when late\": \"帧延迟时保持当前画面\"", "\"Hold frames when late\": \"Hold frames when late\""),
                    ("\"Performance HUD\": \"性能监测面板\"", "\"Performance HUD\": \"Performance HUD\""),
                    ("\"American English\": \"英语（美国）\"", "\"American English\": \"American English\""),
                    ("\"British English\": \"英语（英国）\"", "\"British English\": \"British English\""),
                    ("\"Japanese\": \"日语\"", "\"Japanese\": \"Japanese\""),
                    ("\"French\": \"法语\"", "\"French\": \"French\""),
                    ("\"German\": \"德语\"", "\"German\": \"German\""),
                    ("\"Latin American Spanish\": \"西班牙语（拉丁美洲）\"", "\"Latin American Spanish\": \"Latin American Spanish\""),
                    ("\"Spanish\": \"西班牙语\"", "\"Spanish\": \"Spanish\""),
                    ("\"Italian\": \"意大利语\"", "\"Italian\": \"Italian\""),
                    ("\"Dutch\": \"荷兰语\"", "\"Dutch\": \"Dutch\""),
                    ("\"Canadian French\": \"法语（加拿大）\"", "\"Canadian French\": \"Canadian French\""),
                    ("\"Portuguese\": \"葡萄牙语\"", "\"Portuguese\": \"Portuguese\""),
                    ("\"Russian\": \"俄语\"", "\"Russian\": \"Russian\""),
                    ("\"Korean\": \"韩语\"", "\"Korean\": \"Korean\""),
                    ("\"Traditional Chinese\": \"繁体中文\"", "\"Traditional Chinese\": \"Traditional Chinese\""),
                    ("\"Simplified Chinese\": \"简体中文\"", "\"Simplified Chinese\": \"Simplified Chinese\""),
                    ("\"Brazilian Portuguese\": \"葡萄牙语（巴西）\"", "\"Brazilian Portuguese\": \"Brazilian Portuguese\""),
                    ("\"Frame interpolation\": \"插帧\"", "\"Frame interpolation\": \"Frame interpolation\""),
                    ("\"Not available on this device\": \"此设备暂不支持\"", "\"Not available on this device\": \"Not available on this device\""),
                    ("\"Not implemented for this game\": \"此游戏暂未接入\"", "\"Not implemented for this game\": \"Not implemented for this game\""),
                    ):
                replace('dm/ios/Sources/LauncherSettings.swift', old, new)
            for rel, old, new in (
                    ('dm/ios/Sources/Launcher.swift', 'Locale(identifier: "zh_Hans_CN")', 'Locale(identifier: "en_US")'),
                    ('dm/ios/Sources/Launcher.swift', '"iCloud \u5b58\u6863"', '"iCloud saves"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u81ea\u52a8\u540c\u6b65"', '"Automatic sync"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5404\u8bbe\u5907\u4f7f\u7528\u540c\u4e00 iCloud \u8d26\u53f7\u3002\u8fdb\u5165\u6e38\u620f\u65f6\u8bfb\u53d6\u5b58\u6863\uff0c\u4fdd\u5b58\u540e\u81ea\u52a8\u540c\u6b65\u3002"', '"Use the same iCloud account on each device. Saves are read when the game starts and synced after saving."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u9009\u62e9 iCloud \u4e91\u76d8\u6587\u4ef6\u5939\u2026"', '"Choose iCloud Drive folder\u2026"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u9009\u62e9\u5176\u4ed6\u6587\u4ef6\u5939\u2026"', '"Choose another folder\u2026"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5df2\u4fdd\u5b58\u3002\u5f00\u59cb\u6e38\u620f\u540e\u5c06\u4f7f\u7528\u6b64\u6587\u4ef6\u5939\u3002"', '"Saved. This folder will be used when the game starts."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u65e0\u6cd5\u4fdd\u5b58\u6b64\u6587\u4ef6\u5939\uff0c\u8bf7\u9009\u62e9\u5176\u4ed6\u6587\u4ef6\u5939\u3002"', '"Could not save this folder. Please choose another folder."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5173\u95ed\u4e91\u5b58\u6863"', '"Turn off cloud saves"'),
                    ('dm/ios/Sources/Launcher.swift', '"\u8bf7\u9009\u62e9 iCloud \u4e91\u76d8\u6587\u4ef6\u5939\uff0c\u5e76\u5728 Mac \u7aef\u9009\u62e9\u540c\u4e00\u6587\u4ef6\u5939\u3002\u6e38\u620f\u542f\u52a8\u65f6\u8bfb\u53d6\u4e91\u5b58\u6863\uff0c\u4fdd\u5b58\u540e\u540c\u6b65\uff1b\u88ab\u66ff\u6362\u7684\u5b58\u6863\u4fdd\u7559\u5728 save-backups \u4e2d\u3002"', '"Choose an iCloud Drive folder, and choose the same folder on the Mac. Cloud saves are read when the game starts and synced after saving; replaced saves are kept in save-backups."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u4e4b\u524d\u9009\u62e9\u7684\u6587\u4ef6\u5939\u5df2\u65e0\u6cd5\u8bfb\u53d6\uff08\u5e94\u7528\u7b7e\u540d\u5df2\u6539\u53d8\uff09\uff0c\u8bf7\u91cd\u65b0\u9009\u62e9\u3002"', '"The folder chosen before can no longer be read (the app signature changed). Please choose it again."'),
                    ('dm/ios/Sources/Launcher.swift', '"\u5173\u95ed"', '"Off"'),
                    ('dm/ios/Sources/Launcher.swift', '\u4e91\u5b58\u6863', 'Cloud saves'),
                    ('dm/ios/Sources/front_ios.m', '@"\u6e32\u67d3 %.0f \u00b7 \u663e\u793a %.0f"', '@"render %.0f - display %.0f"'),
                    ('dm/ios/Sources/main.m', '@"\u5361\u5e26\u6682\u65f6\u65e0\u6cd5\u542f\u52a8"', '@"Game cannot start yet"'),
                    ('dm/ios/Sources/main.m', '@"\u8bf7\u68c0\u67e5\u8be5\u6e38\u620f\u7684\u8d44\u6e90\u662f\u5426\u5df2\u5b8c\u6574\u79fb\u5165\u6e38\u620f\u5323\u3002"', '@"Check that this game\'s files were fully moved into the game box."'),
                    ('dm/ios/Sources/main.m', '@"\u6e38\u620f\u81ea\u5e26\u5f15\u64ce\u672a\u80fd\u542f\u52a8\u3002"', '@"The game\'s built-in engine could not start."'),
                    ('dm/ios/Sources/main.m', '@"\u597d"', '@"OK"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5954\u8dd1"', '@"Run"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u7784\u51c6"', '@"Aim"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u6295\u63b7"', '@"Throw"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5df2\u9501\u6cb9\u95e8"', '@"Throttle locked"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u6cb9\u95e8\u9501"', '@"Throttle lock"'),
                    ('dm/ios/Sources/DmGamepad.m', '@"\u5239\u8f66"', '@"Brake"'),
                    ):
                replace_all(rel, old, new)

            # Direct launch + in-game SETTINGS button (overlay v14,
            # Hamza 2026-12-27: "IPA launch to game directly, first tab
            # becomes a SETTINGS button on in-game controls"; English
            # pre-settings above stay guarded). Build-script injection
            # only: dm_ds_touch.inc is NOT touched (camera work there
            # is concurrent), the button lives in front_ios.m above
            # the pad. Flow: viewDidAppear -> dm_show_launcher returns
            # false on the first call after apply() (the exact env +
            # saved choices Play used to set, logged per setting), so
            # startGame runs at once and the bake gate still holds the
            # guest boot (dm_bake_gate_then_boot in startGame). The
            # SETTINGS button calls dm_show_launcher again; the Swift
            # side then presents the same English settings screen over
            # the running game, and its Play button dismisses back to
            # the game (launcher_done -> startGame, which no-ops while
            # self.game exists). Settings changed in game are saved
            # and setenv-ed by apply(); ones the host reads only at
            # boot take effect next launch. Opt-outs: DM_DS_LAUNCHER=1
            # or DM_LAUNCHER=1 restores the old first-screen launcher
            # (button still added); DM_LAUNCHER=0 keeps its exact old
            # meaning (applySaved, no screen); DM_DS_SETTINGS_BTN=0
            # hides the button.
            replace('dm/ios/Sources/Launcher.swift',
                    '// Shows the launcher over the root view controller and calls done once the settings are in the environment; false (done is not called) when there is no launcher\n'
                    '@_cdecl("dm_show_launcher")',
                    '// Shows the launcher over the root view controller and calls done once the settings are in the environment; false (done is not called) when there is no launcher\n'
                    '// hard core 2: the first call boots straight into the game (below); the in-game SETTINGS button calls again and gets the screen.\n'
                    'private var dmDirectLaunchDone = false\n'
                    '@_cdecl("dm_show_launcher")')
            replace('dm/ios/Sources/Launcher.swift',
                    '    if ProcessInfo.processInfo.environment["DM_LAUNCHER"] == "0" { fputs("launcher: off (DM_LAUNCHER=0)\\n", stderr); LauncherModel(file.settings).applySaved(); return false }',
                    '    let dmEnv = ProcessInfo.processInfo.environment\n'
                    '    if dmEnv["DM_LAUNCHER"] == "0" && !dmDirectLaunchDone { dmDirectLaunchDone = true; fputs("launcher: off (DM_LAUNCHER=0)\\n", stderr); LauncherModel(file.settings).applySaved(); return false }   // first call only: the SETTINGS button still opens the screen\n'
                    '    if !dmDirectLaunchDone && dmEnv["DM_DS_LAUNCHER"] != "1" && dmEnv["DM_LAUNCHER"] != "1" {\n'
                    '        dmDirectLaunchDone = true   // direct launch: no first tab, settings behind the in-game SETTINGS button\n'
                    '        fputs("launcher: direct launch to game (English settings behind the in-game SETTINGS button; DM_DS_LAUNCHER=1 restores the first-screen launcher)\\n", stderr)\n'
                    '        LauncherModel(file.settings).apply()   // the exact env + saved choices Play set before\n'
                    '        return false\n'
                    '    }\n'
                    '    let dmReopen = dmDirectLaunchDone   // SETTINGS button over the running game, not first launch\n'
                    '    dmDirectLaunchDone = true')
            replace('dm/ios/Sources/Launcher.swift',
                    '    fputs("launcher: \\(file.settings.count) settings shown\\n", stderr)',
                    '    fputs("launcher: \\(file.settings.count) settings shown\\(dmReopen ? " (in-game SETTINGS; Play returns to the game, boot-read settings apply next launch)" : "")\\n", stderr)')
            replace('dm/ios/Sources/front_ios.m',
                    '@property (nonatomic, strong) UILabel *fps;',
                    '@property (nonatomic, strong) UILabel *fps;\n'
                    '@property (nonatomic, strong) UIButton *dsSettings;   // hard core 2 SETTINGS button over the controls (DM_DS_SETTINGS_BTN=0 hides it)')
            replace('dm/ios/Sources/front_ios.m',
                    '    self.fps = front_ios_fps_label();   // above the pad, which hides while a controller is connected\n'
                    '    if (self.fps) [self.view addSubview:self.fps];',
                    '    self.fps = front_ios_fps_label();   // above the pad, which hides while a controller is connected\n'
                    '    if (self.fps) [self.view addSubview:self.fps];\n'
                    '    if (!getenv("DM_DS_SETTINGS_BTN") || strcmp(getenv("DM_DS_SETTINGS_BTN"), "0")) {\n'
                    '        // SETTINGS replaces the old first launcher tab: top-centre pill above the pad (the top row keys sit at the corners), frame in viewDidLayoutSubviews.\n'
                    '        self.dsSettings = [UIButton buttonWithType:UIButtonTypeCustom];\n'
                    '        [self.dsSettings setTitle:@"SETTINGS" forState:UIControlStateNormal];\n'
                    '        [self.dsSettings setTitleColor:UIColor.whiteColor forState:UIControlStateNormal];\n'
                    '        self.dsSettings.titleLabel.font = [UIFont boldSystemFontOfSize:13];\n'
                    '        self.dsSettings.backgroundColor = [UIColor colorWithWhite:0 alpha:0.45];\n'
                    '        self.dsSettings.layer.cornerRadius = 17;\n'
                    '        self.dsSettings.layer.borderWidth = 1;\n'
                    '        self.dsSettings.layer.borderColor = [UIColor colorWithWhite:1 alpha:0.35].CGColor;\n'
                    '        [self.dsSettings addTarget:self action:@selector(dsOpenSettings) forControlEvents:UIControlEventTouchUpInside];\n'
                    '        [self.view addSubview:self.dsSettings];\n'
                    '        LOG("front end: SETTINGS button on the controls (English settings over the game; DM_DS_SETTINGS_BTN=0 hides it)");\n'
                    '    }')
            replace('dm/ios/Sources/front_ios.m',
                    '- (void)viewDidLayoutSubviews {\n'
                    '    [super viewDidLayoutSubviews];\n'
                    '    CGRect b = self.view.bounds; if (!self.game) return;',
                    '- (void)dsOpenSettings {   // SETTINGS button: the English settings screen over the running game; Play dismisses back (launcher_done -> startGame no-ops, the game view exists)\n'
                    '    if (self.presentedViewController) return;\n'
                    '    LOG("front end: SETTINGS button: opening English settings over the game");\n'
                    '    if (!dm_show_launcher((__bridge void *)self, launcher_done))\n'
                    '        LOG("[RED] front end: SETTINGS button: no settings screen available (dm/launcher.json missing or unreadable)");\n'
                    '}\n'
                    '- (void)viewDidLayoutSubviews {\n'
                    '    [super viewDidLayoutSubviews];\n'
                    '    CGRect b = self.view.bounds; if (!self.game) return;\n'
                    '    if (self.dsSettings) {   // top-centre, clear of minus/L3/2H (left) and MENU (right); u as in the fps row below\n'
                    '        CGRect s = UIEdgeInsetsInsetRect(b, self.view.safeAreaInsets); CGFloat u = MIN(b.size.height / 430.0, 1.3);\n'
                    '        CGFloat w = 118 * u, h = 34 * u;\n'
                    '        self.dsSettings.frame = CGRectMake(floor(CGRectGetMidX(b) - w / 2), floor(CGRectGetMinY(s) + 10 * u), w, h);\n'
                    '        self.dsSettings.titleLabel.font = [UIFont boldSystemFontOfSize:13 * u];\n'
                    '        self.dsSettings.layer.cornerRadius = h / 2;\n'
                    '        [self.view bringSubviewToFront:self.dsSettings];\n'
                    '    }')

            # ---- overlay v30: CoreHaptics stopped-engine guard ----
            # Hamza v29 crash: screenshot/background resign, audio
            # suspended, uncaught CHHapticEngine checkEngineRunning in
            # DmRumbleChannel stop from startEngine reset block. Pinned
            # classic haptics is unguarded (repo copy already guards, but
            # overlay never copied it). Backport guarded/stoppedEngine:
            # every apply/stop/pulse/delayed-stop entry catches the raise,
            # drops dead engine/players without calling them again,
            # backoff, next fresh effect recreates. Rumble unchanged live.
            hap = 'dm/host/haptics_apple.m'
            replace(hap,
                    '@implementation DmRumbleChannel\n- (void)stop {\n',
                    '@implementation DmRumbleChannel\n'
                    '// haptics-guard-v30: Core Haptics raises NSException, not NSError, when a player call reaches a stopped engine (checkEngineRunning), no running state to ask, stopped handler only queued. Guard every entry; a raise drops the dead engine.\n'
                    '- (void)guarded:(const char *)stage work:(void (^)(void))work { @try { work(); } @catch (NSException *x) { [self stoppedEngine:x stage:stage]; } }\n'
                    '- (void)stoppedEngine:(NSException *)x stage:(const char *)stage {\n'
                    '    if (++errors <= 8 || errors % 64 == 0) fprintf(stderr, "[RED] haptics: %s %s on a stopped engine (%s: %s)\\n", self.target.UTF8String, stage, x.name.UTF8String ?: "exception", x.reason.UTF8String ?: "no reason");\n'
                    '    self.generation++; self.silenceGeneration++;\n'
                    '    CHHapticEngine *dead = self.engine; self.engine = nil; self.pattern = nil; self.previous = nil; self.level = (dm_haptic_level){0, 0};\n'
                    '    @try { dead.stoppedHandler = ^(CHHapticEngineStoppedReason reason) { (void)reason; }; dead.resetHandler = ^{}; } @catch (NSException *ignored) { (void)ignored; }\n'
                    '    self.failures = MIN(self.failures + 1, 4u); self.retryAfter = now() + (1u << (self.failures - 1)); dm_haptics_clear(self.player);\n'
                    '}\n'
                    '- (void)stop { [self guarded:"stop" work:^{ [self halt]; }]; }\n'
                    '- (void)halt {\n')
            replace(hap,
                    '                [engine stopWithCompletionHandler:nil];\n',
                    '                @try { [engine stopWithCompletionHandler:nil]; } @catch (NSException *x) { if (c && c.engine == engine) [c stoppedEngine:x stage:"stop engine"]; }\n')
            replace(hap,
                    '        DmRumbleChannel *c = weak; NSError *e = nil;\n'
                    '        if (!c || c.generation != generation || c.pattern != next || c.level.intensity == 0) return;   // stopped, replaced or silent\n'
                    '        if (![c pulse:&e]) [c failed:e stage:"pulse"];\n',
                    '        DmRumbleChannel *c = weak;\n'
                    '        if (!c || c.generation != generation || c.pattern != next || c.level.intensity == 0) return;\n'
                    '        [c guarded:"pulse" work:^{ NSError *e = nil; if (![c pulse:&e]) [c failed:e stage:"pulse"]; }];\n')
            replace(hap,
                    '- (void)failed:(NSError *)error stage:(const char *)stage {\n'
                    '    report(error, self.target, stage);\n'
                    '    [self stop]; self.engine = nil;',
                    '- (void)failed:(NSError *)error stage:(const char *)stage {   // inside guarded work; halt raise is caught there\n'
                    '    report(error, self.target, stage);\n'
                    '    [self halt]; self.engine = nil;')
            replace(hap,
                    '- (void)apply:(dm_haptic_level)level {\n'
                    '    if ([self.target hasPrefix:@"controller"]) level.intensity = controller_level(level.intensity);',
                    '- (void)apply:(dm_haptic_level)level { [self guarded:"apply" work:^{ [self applyLevel:level]; }]; }\n'
                    '- (void)applyLevel:(dm_haptic_level)level {\n'
                    '    if ([self.target hasPrefix:@"controller"]) level.intensity = controller_level(level.intensity);')
            replace(hap,
                    '                [self stop]; self.engine = nil;\n'
                    '                // Without advanced players',
                    '                [self halt]; self.engine = nil;\n'
                    '                // Without advanced players')

            # ---- overlay v31: hot-set residency + archive hygiene +
            # predictive/texture watcher (dm_bake.inc / dm_ds_log.inc) ----
            # v30: frozen verify materialised nothing, exact PSO/shaders
            # recompiled sync first use; textures still wrong, class
            # unproven. Hot set (1024 LRU touched rows) background-
            # compiles after the gate, harvest on submit thread; no
            # preload-all (v28 undone), no alpha change (v28 undone),
            # texture watcher counters/samples only.
            replace(legacy_renderer,
                    '    k->blend_en = S.color.blend_en; k->chmask = S.chmask.mask; k->a2c = S.ms.a2c;',
                    '    k->blend_en = S.color.blend_en; k->chmask = S.chmask.mask; k->a2c = S.ms.a2c; dm_ds_watch_a2c(S.ms.a2c, S.ms.a2c_dither, samples);   // v31 a2c+samples watcher')
            # Texture view watcher at creation (tex_by_id slow path):
            # base_level/nlevels/layers/format/target + base MTL dims/
            # levels/array/pf + flags/stride/pkg/swz. No clamp added.
            replace(legacy_renderer,
                    '        if (!v) { RED_ONCE(11, "贴图视图建不出 id %d", tid); v = base; }',
                    '        int ds_view_ok = v != nil;\n'
                    '        if (!v) { RED_ONCE(11, "贴图视图建不出 id %d", tid); v = base; }\n'
                    '        dm_ds_watch_view(tid, r.t.serial, r.t.d.format, r.t.d.width, r.t.d.height, r.t.d.depth, r.t.d.levels, r.t.d.target, r.t.d.flags, r.t.d.stride, rp->view_pkg, r.t.swz, r.has_v, r.v.base_level, r.v.nlevels, r.v.min_layer, r.v.nlayers, r.v.format, r.v.target, (unsigned)base.width, (unsigned)base.height, (unsigned)base.mipmapLevelCount, (unsigned)base.arrayLength, (unsigned)base.pixelFormat, (unsigned)base.textureType, (unsigned)l0, (unsigned)nl, (unsigned)s0, (unsigned)ns, (unsigned)tt, pf, need_sw, ds_view_ok);   // v31 watcher only')
            # Sampler watcher at creation: lod_bias dropped, logged.
            replace(legacy_renderer,
                    '    if (s) { g_sview[sid] = (void *)CFBridgingRetain(s); g_srid[sid] = legacy_sampler_rid(s); }',
                    '    dm_ds_watch_sampler(sid, p.minf, p.magf, p.ws, p.wt, p.wr, p.lod_min, p.lod_max, p.lod_bias, p.aniso, p.cmp_mode, p.reduction, p.border[0]);   // v31 watcher only, lod_bias still dropped\n'
                    '    if (s) { g_sview[sid] = (void *)CFBridgingRetain(s); g_srid[sid] = legacy_sampler_rid(s); }')
            # Predictive counters only: pend_full / taken_wait /
            # harvested+expired_untaken / scan_truncated / sync_reason.
            replace(legacy_renderer,
                    '    if (at >= 0 || slot < 0) return;',
                    '    if (at < 0 && slot < 0) dm_ds_pred_note(0, 0);   // v31 pend_full\n'
                    '    if (at >= 0 || slot < 0) return;')
            replace(legacy_renderer,
                    'static id<MTLRenderPipelineState> pso_pend_take(const pso_key *k) {',
                    'static _Atomic int g_pp_last_take_state;   // v31: 0 absent 1 taken 2 present-but-failed\n'
                    'static id<MTLRenderPipelineState> pso_pend_take(const pso_key *k) {')
            replace(legacy_renderer,
                    '    if (at >= 0) { while (!g_pp[at].done) pthread_cond_wait(&g_pp_cv, &g_pp_mu); ps = g_pp[at].ps; g_pp[at].ps = nil; g_pp[at].used = 0; }',
                    '    atomic_store(&g_pp_last_take_state, at < 0 ? 0 : 1);\n'
                    '    if (at >= 0) { uint64_t ds_w0 = g_pp[at].done ? 0 : bp_now(); while (!g_pp[at].done) pthread_cond_wait(&g_pp_cv, &g_pp_mu); if (ds_w0) dm_ds_pred_note(4, bp_now() - ds_w0); ps = g_pp[at].ps; if (!ps) atomic_store(&g_pp_last_take_state, 2); g_pp[at].ps = nil; g_pp[at].used = 0; }   // v31 taken_wait')
            replace(legacy_renderer,
                    '            if (ps) {\n                pthread_mutex_unlock(&g_pp_mu);',
                    '            if (ps) { dm_ds_pred_note(2, 0); dm_ds_pred_note(3, 0);   // v31 harvested = expired_untaken (done, never taken)\n'
                    '                pthread_mutex_unlock(&g_pp_mu);')
            replace(legacy_renderer,
                    '    for (int guard = 0; guard < 200000 && na < QN; guard++) {',
                    '    int guard; for (guard = 0; guard < 200000 && na < QN; guard++) {')
            replace(legacy_renderer,
                    '    for (int i = 0; i < na; i++) pso_pend_kick(&qa[i].k, (__bridge NvShader *)qa[i].vs, (__bridge NvShader *)qa[i].fs);',
                    '    if (guard >= 200000 || na >= QN) dm_ds_pred_note(1, 0);   // v31 scan_truncated\n'
                    '    for (int i = 0; i < na; i++) pso_pend_kick(&qa[i].k, (__bridge NvShader *)qa[i].vs, (__bridge NvShader *)qa[i].fs);')
            # Sync-compile reason + hot miss classification.
            replace(legacy_renderer,
                    '    else {\n'
                    '        if (pso_parallel_on() && g_pp_submit_mark != g_sub_serial) { g_pp_submit_mark = g_sub_serial; pso_predict_rest(); }   // First miss in this submission: first kick the later ones out to compile in parallel, then synchronously compile the one at hand\n',
                    '    else {\n'
                    '        int ds_reason = g_pso_lmap ? 0 : (ms_fn || min_fn) ? 1 : atomic_load(&g_pp_last_take_state) == 2 ? 3 : !pso_parallel_on() ? 4 : g_pp_submit_mark == g_sub_serial ? 5 : 2;   // v31 sync_reason lmap/variant/pend_miss/pend_failed/parallel_off/already_predicted\n'
                    '        dm_ds_pred_note(10 + ds_reason, 0); dm_bake_hot_miss_note(&k);\n'
                    '        if (pso_parallel_on() && g_pp_submit_mark != g_sub_serial) { g_pp_submit_mark = g_sub_serial; pso_predict_rest(); }   // First miss in this submission: first kick the later ones out to compile in parallel, then synchronously compile the one at hand\n')
            # Hot harvest on the submit thread at submission begin.
            replace(legacy_renderer,
                    '    warm_claim();\n    if (g_cb) MDIE("提交重入");',
                    '    warm_claim();\n    dm_bake_hot_harvest();   // v31 hot-set claim, submit thread\n'
                    '    if (g_cb) MDIE("提交重入");')
            # Archive hygiene: forced init export + bypass classes in
            # the cache status (no_archive/fn_const/specialized/add_failed).
            replace('dm/gfx/nvn/nvn_pipeline_cache.h',
                    '    uint64_t hits, misses, bypassed, added, saved;',
                    '    uint64_t hits, misses, bypassed, added, saved;\n'
                    '    uint64_t bypass_cls[4];   // v31: no_archive, fn_const, specialized_oldos, add_failed')
            replace('dm/gfx/nvn/nvn_pipeline_cache.h',
                    'id<MTLRenderPipelineState> nvn_cached_render(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, NSError **error);',
                    'void nvn_cache_init_now(id<MTLDevice> device);   // v31: force init before census snapshot\n'
                    'id<MTLRenderPipelineState> nvn_cached_render(id<MTLDevice> device, MTLRenderPipelineDescriptor *desc, NSError **error);')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    'static BOOL can_archive(id<MTLFunction> function) {',
                    'void nvn_cache_init_now(id<MTLDevice> device) {   // v31 honest loaded/hits\n'
                    '    if (!device) return;\n'
                    '    pthread_mutex_lock(&cache_mu); cache_init(device); pthread_mutex_unlock(&cache_mu);\n'
                    '}\n'
                    'static BOOL can_archive(id<MTLFunction> function) {')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    BOOL eligible = archive && can_archive(desc.vertexFunction) && can_archive(desc.fragmentFunction);\n'
                    '    if (specialized) {\n'
                    '        if (@available(iOS 18.0, macOS 15.0, *)) { /* Device serialization supported. */ }\n'
                    '        else eligible = NO;\n'
                    '    }',
                    '    BOOL eligible = archive && can_archive(desc.vertexFunction) && can_archive(desc.fragmentFunction);\n'
                    '    int bypass_cls = !archive ? 0 : 1;\n'
                    '    if (specialized) {\n'
                    '        if (@available(iOS 18.0, macOS 15.0, *)) { /* Device serialization supported. */ }\n'
                    '        else { eligible = NO; bypass_cls = 2; }\n'
                    '    }')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    } else stats.bypassed++;\n'
                    '    pthread_mutex_unlock(&cache_mu);\n'
                    '    if (result) { if (error) *error = nil; return result; }\n'
                    '    // Ordinary compilation stays outside the archive mutex',
                    '    } else { stats.bypassed++; stats.bypass_cls[bypass_cls]++; }\n'
                    '    pthread_mutex_unlock(&cache_mu);\n'
                    '    if (result) { if (error) *error = nil; return result; }\n'
                    '    // Ordinary compilation stays outside the archive mutex')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '        else { stats.bypassed++; if (stats.bypassed < 5) PCLOG("render archive fallback: %s", add_error.localizedDescription.UTF8String); }',
                    '        else { stats.bypassed++; stats.bypass_cls[3]++; if (stats.bypassed < 5) PCLOG("render archive fallback: %s", add_error.localizedDescription.UTF8String); }')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '    } else stats.bypassed++;\n'
                    '    pthread_mutex_unlock(&cache_mu);\n'
                    '    if (result) { if (error) *error = nil; return result; }\n'
                    '    result = [device newComputePipelineStateWithFunction:function error:error];',
                    '    } else { stats.bypassed++; stats.bypass_cls[archive ? 1 : 0]++; }\n'
                    '    pthread_mutex_unlock(&cache_mu);\n'
                    '    if (result) { if (error) *error = nil; return result; }\n'
                    '    result = [device newComputePipelineStateWithFunction:function error:error];')
            replace('dm/gfx/nvn/nvn_pipeline_cache.m',
                    '        else { stats.bypassed++; if (stats.bypassed < 5) PCLOG("compute archive fallback: %s", add_error.localizedDescription.UTF8String); }',
                    '        else { stats.bypassed++; stats.bypass_cls[3]++; if (stats.bypassed < 5) PCLOG("compute archive fallback: %s", add_error.localizedDescription.UTF8String); }')

            pairs = (
                ('dm/gfx/tools/dmsh_legacy_atomic.py', 'dm/gfx/tools/dmsh_legacy_atomic.py'),
                ('dm/gfx/nvn/legacy/nvn_atomic_image_record.h', 'dm/gfx/nvn/nvn_atomic_image_record.h'),
                ('dm/gfx/nvn/legacy/nvn_zero_image_shadow.h', 'dm/gfx/nvn/nvn_zero_image_shadow.h'),
                ('dm/gfx/nvn/legacy/nvn_zero_image_runtime.h', 'dm/gfx/nvn/nvn_zero_image_runtime.h'),
            )
            for rel, dest in pairs:
                shutil.copyfile(REPO / rel, engine / dest)
                additions.append(engine / dest)
            replace('dm/gfx/nvn/nvn_zero_image_runtime.h',
                    "id<MTLTexture> texture = nil; (void)tex_fast_rid(tid, &texture);",
                    "void *view = NULL; (void)tex_fast_rid(tid, &view); id<MTLTexture> texture = (__bridge id<MTLTexture>)view;")
            replace('dm/gfx/nvn/nvn_refl.m', '[k isEqualToString:@"img_atomic_2d"])',
                    '[k isEqualToString:@"img_atomic_2d"] || [k isEqualToString:@"img_atomic_2d_array"])')
            replace('dm/gfx/nvn/nvn_refl.m', 'r->dtt = MTLTextureType2D; r->dpf = NVN_DPF_UINT;',
                    'r->dtt = [k isEqualToString:@"img_atomic_2d_array"] ? MTLTextureType2DArray : MTLTextureType2D; r->dpf = NVN_DPF_UINT;')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    '        o->zero_image_variant = 3; o->zero_image_aid',
                    '        o->zero_image_variant = [proof[@"kind"] isEqual:@"fragment-uint-max-2d-array-v1"] ? 4 : 3;\n        o->zero_image_aid')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    'if (j[@"legacy_image_atomic"]) {\n        NSData *bytes = [NSData dataWithContentsOfFile:lp options:NSDataReadingMappedIfSafe error:nil];',
                    'if (j[@"legacy_image_atomic"]) {\n        NSData *bytes = nvn_shader_data(g_msl_dir, lp);')
            replace('dm/gfx/nvn/nvn_mtl_legacy.inc',
                    'if (record && [manifest[@"schema"] isEqual:@1] && [manifest[@"chain"] isEqual:@DMSH_CHAIN]) {\n            NSData *bytes = [NSData dataWithContentsOfFile:lp options:NSDataReadingMappedIfSafe error:nil];',
                    'if (record && [manifest[@"schema"] isEqual:@1] && [manifest[@"chain"] isEqual:@DMSH_CHAIN]) {\n            NSData *bytes = nvn_shader_data(g_msl_dir, lp);')
            replace('dm/ios/tools/prepare_legacy_resources.py',
                    "b.get('kind') == 'img_atomic_2d'", "b.get('kind') in ('img_atomic_2d', 'img_atomic_2d_array')")
            # The current build page accepts NUP alongside NSP and dump folders.
            # Backport only its validated reader; all classic build stages remain pinned.
            for rel in ('scripts/pack_nup.py', 'dm/tools/romfs_image.py', 'dm/ios/tools/validate_shader_companions.py'):
                shutil.copyfile(REPO / rel, engine / rel)
                additions.append(engine / rel)
            pipeline = 'scripts/build_ipa_from_nsp.py'
            replace(pipeline, 'import pack_dump   # a folder of a game\'s files instead of NSPs',
                    'import pack_dump   # a folder of a game\'s files instead of NSPs\nimport pack_nup')
            replace(pipeline, "    if not nsp_dir.is_dir(): raise BuildError(f'not a folder: {nsp_dir}')\n    dump = dump_folder(nsp_dir)",
                    "    nup = nsp_dir if nsp_dir.is_file() and nsp_dir.suffix.lower() == '.nup' else None\n"
                    "    if nup is None and nsp_dir.is_dir():\n"
                    "        packages = [p for p in nsp_dir.iterdir() if p.is_file() and not p.name.startswith('._')]\n"
                    "        nups = [p for p in packages if p.suffix.lower() == '.nup']\n"
                    "        if nups and not any(p.suffix.lower() in ('.nsp', '.xci', '.nsz', '.xcz') for p in packages):\n"
                    "            if len(nups) != 1: raise BuildError('Select one NUP file')\n"
                    "            nup = nups[0]\n"
                    "    if not nsp_dir.is_dir() and nup is None: raise BuildError(f'not a folder or NUP: {nsp_dir}')\n"
                    "    if nup: nsp_dir = nup.parent\n"
                    "    dump = bool(nup) or dump_folder(nsp_dir)")
            replace(pipeline, '    if dump:\n        app, fam = scan_dump(nsp_dir, int(want, 16) if want else None)',
                    "    if nup:\n"
                    "        try:\n"
                    "            n = pack_nup.Nup(nup)\n"
                    "            app, base, updates, add_ons = pack_nup.scan(n)\n"
                    "        except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "        if base is None: raise BuildError('Classic NUP builds need the base package')\n"
                    "        if want and int(want, 16) != app: raise BuildError('Selected title does not match the NUP')\n"
                    "        fam = dict(base=base, updates=sorted(updates.items()), dlc=[(tid, None, package) for tid, package in add_ons.items()], nup=n)\n"
                    "        say(f'NUP: {app:016X}, {len(updates)} update(s), {len(add_ons)} DLC')\n"
                    "    elif dump:\n        app, fam = scan_dump(nsp_dir, int(want, 16) if want else None)")
            replace(pipeline, "gb = (sum(tree_size((u or b) / 'romfs')[1] for b, u in picks.values()) if dump else extract_bytes(picks, False))",
                    "gb = (sum(n.tree_bytes(pack_nup.romfs_of(u or b, b)) for b, u in picks.values()) if nup else sum(tree_size((u or b) / 'romfs')[1] for b, u in picks.values()) if dump else extract_bytes(picks, False))")
            replace(pipeline, "        dirs[ver] = extract_dump(ex, ver, u or b, app) if dump else extract(nx, keys, ex, ver, b, u, None, logs, g, app)",
                    "        if nup:\n"
                    "            PROG.stage(f'unpack {ver}')\n"
                    "            dirs[ver] = ex / ver\n"
                    "            try: how = pack_nup.pack_version(n, u or b, b, app, dirs[ver], say=say)\n"
                    "            except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "            PROG.end(how)\n"
                    "        else: dirs[ver] = extract_dump(ex, ver, u or b, app) if dump else extract(nx, keys, ex, ver, b, u, None, logs, g, app)")
            replace(pipeline, "    if not fam['dlc']: return None\n    if fam.get('dump'):",
                    "    if not fam['dlc']: return None\n"
                    "    if fam.get('nup'):\n"
                    "        PROG.stage('pack DLC')\n"
                    "        try: pack_nup.pack_dlc(fam['nup'], app, {t: k for t, _, k in fam['dlc']}, work / 'aoc', say=say)\n"
                    "        except pack_nup.Error as e: raise BuildError(str(e)) from e\n"
                    "        PROG.end()\n        return work / 'aoc'\n"
                    "    if fam.get('dump'):")
            subprocess.run([sys.executable, str(engine / 'dm/gfx/tools/dmsh_chain.py'), '--header'], check=True, cwd=engine)
            additions.append(engine / 'dm/gfx/nvn/dmsh_chain.h')
            overlays = {str(p.relative_to(engine)): hashlib.sha256(p.read_bytes()).hexdigest()
                        for p in (gen, pack, fixture, *additions)}
            (engine / '.tonton-engine.json').write_text(json.dumps(
                dict(commit=CLASSIC, overlays=overlays, overlay_version=OVERLAY_VERSION), indent=2) + '\n')
            engine.rename(target)
    return target


def version(text):
    return tuple(int(x) for x in text.split('.')) + (0,) * (3 - len(text.split('.')))


def macho_minimum(header):
    """Read LC_BUILD_VERSION / LC_VERSION_MIN_IPHONEOS from an arm64 Mach-O."""
    if header[:4] != b'\xcf\xfa\xed\xfe':
        return None
    if len(header) < 32:
        raise ValueError('Truncated Mach-O header')
    _, cpu, _, kind, count, size, _, _ = struct.unpack_from('<8I', header)
    if cpu != 0x100000C or kind not in (2, 6, 8):
        return None
    if 32 + size > len(header):
        raise ValueError('Truncated Mach-O load commands')
    offset = 32
    for _ in range(count):
        command, length = struct.unpack_from('<II', header, offset)
        if length < 8 or offset + length > 32 + size:
            raise ValueError('Invalid Mach-O load command')
        if command == 0x32:
            platform, minimum = struct.unpack_from('<II', header, offset + 8)
            if platform != 2:
                raise ValueError(f'Not an iOS device binary (platform {platform})')
            return f'{minimum >> 16}.{minimum >> 8 & 255}.{minimum & 255}'
        if command == 0x25:
            minimum = struct.unpack_from('<I', header, offset + 8)[0]
            return f'{minimum >> 16}.{minimum >> 8 & 255}.{minimum & 255}'
        offset += length
    raise ValueError('iOS binary has no minimum deployment command')


def binary_minima(entry):
    """Inspect a device image or all slices of a universal executable."""
    def thin(offset):
        entry.seek(offset)
        base = entry.read(32)
        if base[:4] != b'\xcf\xfa\xed\xfe' or len(base) != 32:
            raise ValueError('Expected a 64-bit Mach-O slice')
        commands = struct.unpack_from('<I', base, 20)[0]
        if commands > 16 * 1024 * 1024:
            raise ValueError('Invalid Mach-O load command size')
        return macho_minimum(base + entry.read(commands))

    magic = entry.read(4)
    if magic == b'\xcf\xfa\xed\xfe':
        minimum = thin(0)
        return [minimum] if minimum else []
    if magic not in (b'\xca\xfe\xba\xbe', b'\xca\xfe\xba\xbf'):
        return []
    count, = struct.unpack('>I', entry.read(4))
    if not 1 <= count <= 16:
        raise ValueError('Invalid Mach-O universal slice count')
    wide = magic.endswith(b'\xbf')
    size = 32 if wide else 20
    offsets = []
    for _ in range(count):
        row = entry.read(size)
        cpu, = struct.unpack_from('>I', row)
        if cpu == 0x100000C:
            offsets.append(struct.unpack_from('>Q' if wide else '>I', row, 8)[0])
    return [minimum for offset in offsets if (minimum := thin(offset))]


def verify_ipa(ipa, minimum):
    """Check both bundle metadata and every embedded arm64 binary, not just plist."""
    with zipfile.ZipFile(ipa) as archive:
        names = archive.namelist()
        plists = [n for n in names if n.startswith('Payload/') and n.count('/') == 2 and n.endswith('/Info.plist')]
        if len(plists) != 1:
            raise ValueError('Expected exactly one top-level iOS application')
        info = plistlib.loads(archive.read(plists[0]))
        if version(info.get('MinimumOSVersion', '0')) != version(minimum):
            raise ValueError(f'MinimumOSVersion is {info.get("MinimumOSVersion")}, expected {minimum}')
        prefix = plists[0].removesuffix('Info.plist')
        binaries = {}
        for name in names:
            if name.endswith('/') or not name.startswith(prefix):
                continue
            with archive.open(name) as entry:
                minima = binary_minima(entry)
            if minima:
                deployed = max(minima, key=version)
                if version(deployed) > version(minimum):
                    raise ValueError(f'{name} needs iOS {deployed}, above selected {minimum}')
                binaries[name] = deployed
        main = prefix + info['CFBundleExecutable']
        if main not in binaries or version(binaries[main]) != version(minimum):
            raise ValueError('Main executable deployment target does not match selection')
        return dict(minimum_ios=minimum, bundle_id=info['CFBundleIdentifier'], binaries=binaries)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--minimum-ios', choices=TARGETS, required=True)
    parser.add_argument('--engine-cache', type=Path)
    parser.add_argument('--legacy-target', choices=('a10x', 'm2'), default='a10x')
    parser.add_argument('--smoke-output', type=Path, help='compile/link fixture only; no game data or playable game')
    parser.add_argument('--existing-gamebox', type=Path, help='sign and update an existing TonTon library using this local device configuration')
    args, forwarded = parser.parse_known_args()
    # Validate before exporting a source tree or doing any long compilation.
    if args.smoke_output:
        if args.existing_gamebox:
            parser.error('smoke builds do not update devices')
        work = args.smoke_output.resolve()
    else:
        if '--work-dir' not in forwarded or '-o' not in forwarded:
            parser.error('complete IPA builds require --work-dir and -o')
        work = Path(forwarded[forwarded.index('--work-dir') + 1]).resolve()
        if '--shell-framework' in forwarded or '--framework' in forwarded:
            parser.error('use --existing-gamebox to install via the TonTon independent-host ABI')
    if args.existing_gamebox:
        from tonton_compatible_install import load_config
        retained = load_config(args.existing_gamebox)
        if 'retained_kart' in retained:
            from tonton_retained_kart import TITLE, deliver
            from tonton_compatible_install import preflight
            if (args.minimum_ios != '16.1' or args.legacy_target != 'm2'
                    or '--title-id' not in forwarded
                    or forwarded[forwarded.index('--title-id') + 1].upper() != TITLE
                    or any(flag.split('=', 1)[0] in ('--update', '--dlc', '--romfs', '--base')
                           for flag in forwarded)):
                parser.error('the retained Kart configuration only builds the installed v0 cartridge for M2 / iPadOS 16.1')
            preflight(retained, args.minimum_ios, args.legacy_target)
            work.mkdir(parents=True, exist_ok=True)
            with (work / 'install.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                deliver(retained, work, Path(forwarded[forwarded.index('-o') + 1]))
            return 0
    cache = args.engine_cache or work.parent / '.tonton-engines'
    engine = REPO if args.minimum_ios == '26.0' else classic_engine(cache.resolve())
    renderer = 'metal4' if args.minimum_ios == '26.0' else 'legacy'
    env = dict(os.environ, DM_IOS_RENDERER=renderer, DM_IOS_DEPLOYMENT_TARGET=args.minimum_ios,
               DM_FULL_ROMFS='1', DM_COPY_ROMFS='YES', DM_LEGACY_TARGET=args.legacy_target, PYTHONUNBUFFERED='1')
    # A previously exported engine cannot silently change halfway through a resume.
    identity = dict(engine=CLASSIC if renderer == 'legacy' else str(engine), minimum_ios=args.minimum_ios,
                    renderer=renderer, legacy_target=args.legacy_target, overlay_version=OVERLAY_VERSION)
    conf = None
    if args.existing_gamebox:
        if renderer != 'legacy':
            parser.error('shared compatibility installation is for iOS 16.1 and 17')
        from tonton_compatible_install import load_config, preflight
        conf = load_config(args.existing_gamebox)
        preflight(conf, args.minimum_ios, args.legacy_target)
        if '--romfs' in forwarded:
            parser.error('--existing-gamebox already selects a separate RomFS')
        # Do not include the game body a second time in the intermediate IPA.
        if '--keep-extracted' not in forwarded:
            forwarded.append('--keep-extracted')
        forwarded += ['--romfs', 'separate']
        env.update(TONTON_SHARED_HOOK=str(REPO / 'scripts/tonton_compatible_install.py'),
                   TONTON_SHARED_PYTHON=sys.executable, DM_PACK_SHADER_IMAGE='1')
    if not args.smoke_output:
        work.mkdir(parents=True, exist_ok=True)
        stamp = work / 'tonton-ios-target.json'
        if stamp.exists():
            old = json.loads(stamp.read_text())
            if old.get('overlay_version') in (2, 3, 4, 5, 7):
                old['overlay_version'] = OVERLAY_VERSION  # Reuse work; chain and MSL cache keys control shader invalidation.
            if old != identity:
                raise ValueError('Build target changed; select a separate work directory')
        stamp.write_text(json.dumps(identity, indent=2) + '\n')
    say(f'iOS {args.minimum_ios}: {renderer}; engine {engine}; isolated work {work}')
    if args.smoke_output:
        command = [sys.executable, '-u', str(engine / 'dm/ios/tools/build_smoke.py'), '--output', str(work)]
    else:
        if renderer == 'legacy' and '--gpu' not in forwarded:
            forwarded += ['--gpu', 'none']
        command = [sys.executable, '-u', str(engine / 'scripts/build_ipa_from_nsp.py'), *forwarded]
    # Profile headers, built-in shaders and Xcode's generated source live in
    # the engine tree; serialize only jobs sharing that classic engine.
    if renderer == 'legacy':
        with (engine / '.tonton-build.lock').open('a') as lock:
            try:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            except BlockingIOError:
                say('Waiting for the active build using this compatibility engine')
                fcntl.flock(lock, fcntl.LOCK_EX)
            result = subprocess.run(command, cwd=engine, env=env)
    else:
        result = subprocess.run(command, cwd=engine, env=env)
    if result.returncode:
        return result.returncode
    if not args.smoke_output:
        ipa = Path(forwarded[forwarded.index('-o') + 1])
        report = verify_ipa(ipa, args.minimum_ios)
        report.update(identity, ipa=str(ipa.resolve()), game_runtime_tested=False)
        if conf:
            from tonton_compatible_install import load_built_framework, prepare_shader_resources, install, stage_signed_update
            framework, romfs_sha = load_built_framework(work)
            delivery = work / 'tonton-shared-install'
            delivery.mkdir(exist_ok=True)
            with (delivery / 'install.lock').open('a') as lock:
                fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
                signed = stage_signed_update(framework, conf, delivery, args.minimum_ios)
                resources = prepare_shader_resources(ipa, framework, delivery, romfs_sha)
                report['library_install'] = install(signed, resources, conf, delivery)
                say(f"TonTon gamebox updated and verified: {report['library_install']['app_version']}")
        ipa.with_suffix('.build-report.json').write_text(json.dumps(report, indent=2) + '\n')
        say(f'Verified iOS {args.minimum_ios} IPA and embedded binaries: {ipa}')
    return 0


if __name__ == '__main__':
    try:
        sys.exit(main())
    except (ValueError, OSError, KeyError, RuntimeError, struct.error, subprocess.CalledProcessError, zipfile.BadZipFile) as error:
        print(f'[RED] {error}', file=sys.stderr)
        sys.exit(1)
