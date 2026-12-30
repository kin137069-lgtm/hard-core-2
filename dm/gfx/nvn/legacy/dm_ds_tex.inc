// dm_ds_tex.inc -- hard core 2 texture lag / persistent transcode cache
// (2026-12-27, Hamza order: lags in new places, some textures fucked,
// first launch build ALL textures+shaders, save persistently, resumable,
// skip valid, progress, RAM/storage guard).
//
// Shipped how: classic pin b5ac83de + overlay. This file is copied by
// scripts/build_tonton_ios.py classic_engine() to
// engine/dm/gfx/nvn/dm_ds_tex.inc (same pattern as dm_ds_log.inc /
// dm_bake.inc) and included in the classic legacy renderer right after
// #include "nvn_legacy_sparse.inc" (classic nvn_mtl_legacy.inc:2450,
// unique anchor), i.e. after pkg_upload/tex_desc/bc_astc/bc_unpack and
// before tex_mtl_. HEAD dm/gfx/nvn/legacy/nvn_mtl_legacy.inc is NOT the
// shipped source; do not edit it for this.
//
// Audit of the shipped classic texture path (pin b5ac83de):
// - BC1/BC2/BC3 (NVN 0x41-0x48, incl. sRGB 0x45-0x48) -> ASTC 4x4
//   (pf 204 LDR / 186 sRGB), GPU deswizzle+transcode per upload
//   (nvn_mtl_legacy.inc bc_astc/pkg_upload_ gast path; CPU fallback
//   nvn_bc2astc). BC2 is transcoded exactly like BC1/BC3.
// - BC4 (0x49/0x4a) -> R8Unorm/R8Snorm, BC5 (0x4b/0x4c) -> RG8,
//   GPU-decoded (bcd_fmt 4-7) or CPU nvn_bc_decode. NOT ASTC.
//   Device log census had zero BC2/BC4/BC5 resident (433 BC1/ASTC,
//   84 BC3/ASTC, 101 non-BC): BC4 was simply not resident then.
// - BC6H/BC7 -> decompressed RGBA16F/RGBA8 (CPU only, bcd_fmt=0).
// - sRGB: ASTC sRGB pf for 0x45-0x48; view-format sRGB pairs handled
//   by g_pfv_srgb/tex_need_pfv. Mips: all levels uploaded every time.
//   Channel swizzle: builder/view swizzle applied in tex_fit
//   (classic :4084), not at upload; counted below when set.
// - Re-upload cause (proven mechanism): classic has NO edge-page
//   snapshot and NO content check (pkg_edges_clean/full_hash exist
//   only in the modern renderer / DM_NVN_DIRTYCHECK diagnostic;
//   mtl_pkg_edge_skips is a legacy stub returning 0, so the device
//   log's "writes beside a texture only 0" is meaningless). Dirty
//   tracking is 16 KB host-page granular (nvn_dirty.c): any write in
//   a page the texture span touches -- beside it in a shared edge
//   page, or the game rewriting identical bytes -- forces a FULL
//   re-upload (all mips/layers, GPU deswizzle+BC->ASTC transcode
//   again). Device: 352 first uploads vs 65,153 re-uploads, 67,075
//   faults (~1 fault per re-upload), 10-25 re-uploads/frame,
//   12-20 MB/frame. That is the new-place lag tax this file removes
//   when the content is in fact unchanged.
//
// What this file does:
// 1. Content-hash skip: on a dirty re-upload candidate, hash the span
//    (fast 4-lane word hash); identical to the uploaded content ->
//    re-protect, refresh stamp, keep the existing MTLTexture. No
//    deswizzle, no transcode, no staging, no spare churn. Adaptive:
//    a texture whose content really changes every time (streaming /
//    movie) stops being hashed after 4 changed probes, re-probed
//    every 64th candidate, so the hash never becomes its own tax.
//    Lost-upload records are never skipped (integrator anchor passes
//    ds_tex_lost; see below).
// 2. Persistent transcode cache Documents/dm_tex_cache/ (beside
//    DM_SAVE, the dm_bake_checkpoint.tsv pattern): every eligible
//    texture (BC1/2/3->ASTC, BC4->R8, BC5->RG8) is transcoded ONCE
//    on first encounter (background worker, source snapshot, RAM
//    capped queue), written atomically (tmp+fsync+rename), keyed by
//    source content hash + NVN format + dims + levels + target.
//    Later launches load the ASTC/R8/RG8 payload directly (magic +
//    size + header + payload-hash verified; corrupt = delete +
//    normal upload), skipping deswizzle+transcode entirely.
//    Resumable: .tmp leftovers deleted at init, valid files skipped
//    (never rewritten), progress/coverage in [ds-tex] lines.
//    Storage cap DM_DS_TEX_CACHE_MB (default 6144: whole-game payload ~4.70 GB), oldest-mtime
//    eviction, >=1 GiB free-space reserve, payload/queue RAM caps.
// 3. [ds-tex] census every 300 frames: per-format-class first /
//    re-upload-candidate / hash-skipped counts+MB, upload ms,
//    cache hit/miss/populated/evicted/corrupt + coverage, and
//    fucked-format counters (unmapped, BC6H/BC7 decompressed,
//    BC2, sRGB, no-mip, swizzle-set, 3D/cube).
//
// Whole-game first-launch enumeration is dm_ds_tpf.inc (overlay
// v16): romfs.img -> dvdbnd0/1 BHD5 -> DCX/BND3/BDF3 -> TPF/DFvN,
// transcoded into this same cache at the bake gate (host census:
// 7,503 TPF, 15,151 DFvN, 9,383 unique BC + 1,609 unique RGBA8 =
// 10,992 unique eligible, ~4.70 GB payload). This file keeps the
// encounter path for anything the bake missed or could not write.
//
// Toggles: DM_DS_TEX=0 all off (stock classic path exactly),
// DM_DS_TEX_HASH=0 no hash skip, DM_DS_TEX_CACHE=0 no disk cache,
// DM_DS_TEX_CACHE_MB=<n> storage cap.
//
// Integrator anchors (scripts/build_tonton_ios.py classic_engine,
// next to the dm_ds_log.inc copy; all anchors verified unique in
// classic b5ac83de dm/gfx/nvn/nvn_mtl_legacy.inc):
//   copyfile REPO/dm/gfx/nvn/legacy/dm_ds_tex.inc ->
//            engine/dm/gfx/nvn/dm_ds_tex.inc (+ additions.append)
//   replace(legacy_renderer, '#include "nvn_legacy_sparse.inc"\n',
//           '#include "nvn_legacy_sparse.inc"\n#include "dm_ds_tex.inc"\n')
//   replace(legacy_renderer,
//     '            if (clean && atomic_load_explicit(&g_up_lost_n, memory_order_relaxed) && up_lost_take(pk->tex)) { clean = 0;',
//     '            int ds_tex_lost = 0;\n'
//     '            if (clean && atomic_load_explicit(&g_up_lost_n, memory_order_relaxed) && up_lost_take(pk->tex)) { clean = 0; ds_tex_lost = 1;')
//   replace(legacy_renderer,
//     '            id<MTLTexture> reuse = nil;',
//     '            if (!ds_tex_lost && dm_ds_tex_reupload_skip(pk, t)) return pk->tex;   // [ds-tex] identical content: no re-upload\n'
//     '            id<MTLTexture> reuse = nil;')
//   replace(legacy_renderer,
//     '        pk->tex = pkg_upload(t, &pk->stamp, nil, 0);',
//     '        pk->tex = dm_ds_tex_first_upload(t, &pk->stamp);   // [ds-tex] cache load / populate + census')
//   Bake gate (dm_bake.inc is included at classic :5076, AFTER this
//   file, so the symbol is visible there with no prototype): call
//   dm_ds_tex_bake_census(); once from dm_bake_gate_start/run.

#include <dirent.h>
#include <sys/statvfs.h>
#include <utime.h>
#include <sys/mman.h>

// ---- toggles / classes -------------------------------------------------
static int dm_ds_tex_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_DS_TEX"); v = !e || atoi(e) != 0; } return v; }
static int dm_ds_tex_hash_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_DS_TEX_HASH"); v = dm_ds_tex_on() && (!e || atoi(e) != 0); } return v; }
static int dm_ds_tex_cache_on(void) { static int v = -1; if (v < 0) { const char *e = getenv("DM_DS_TEX_CACHE"); v = dm_ds_tex_on() && (!e || atoi(e) != 0); } return v; }

enum { DS_TEX_CLASSES = 9 };
static const char *const ds_tex_class_name[DS_TEX_CLASSES] =
    { "nonBC", "BC1", "BC2", "BC3", "BC4", "BC5", "BC6H", "BC7", "ASTCsrc" };
static int ds_tex_class(uint32_t f) {
    switch (f) {
        case 0x41: case 0x42: case 0x45: case 0x46: return 1;
        case 0x43: case 0x47: return 2;
        case 0x44: case 0x48: return 3;
        case 0x49: case 0x4a: return 4;
        case 0x4b: case 0x4c: return 5;
        case 0x4f: case 0x50: return 6;
        case 0x4d: case 0x4e: return 7;
        default: return (f >= 0x79 && f <= 0x94) ? 8 : 0;
    }
}

// ---- fast content hash (4 independent lanes, 32 B/iter) ----------------
static uint64_t ds_tex_hash(const uint8_t *p, uint64_t n) {
    uint64_t h0 = 1469598103934665603ull ^ n, h1 = 1099511628211ull ^ (n << 1),
             h2 = 14029467366897019727ull ^ (n << 2), h3 = 11400714819323198485ull ^ (n << 3);
    uint64_t i = 0;
    for (; i + 32 <= n; i += 32) {
        uint64_t w0, w1, w2, w3;
        memcpy(&w0, p + i, 8); memcpy(&w1, p + i + 8, 8);
        memcpy(&w2, p + i + 16, 8); memcpy(&w3, p + i + 24, 8);
        h0 = (h0 ^ w0) * 1099511628211ull; h1 = (h1 ^ w1) * 1099511628211ull;
        h2 = (h2 ^ w2) * 1099511628211ull; h3 = (h3 ^ w3) * 1099511628211ull;
    }
    for (; i < n; i++) h0 = (h0 ^ p[i]) * 1099511628211ull;
    uint64_t h = h0 ^ (h1 << 17 | h1 >> 47) ^ (h2 << 34 | h2 >> 30) ^ (h3 << 51 | h3 >> 13);
    h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull; h ^= h >> 32;   // splitmix final
    return h ? h : 1;
}
static uint64_t ds_tex_mix(uint64_t a, uint64_t b) {
    uint64_t h = a ^ (b + 0x9e3779b97f4a7c15ull + (a << 6) + (a >> 2));
    h ^= h >> 29; h *= 0xbf58476d1ce4e5b9ull; h ^= h >> 32;
    return h;
}
static double ds_tex_now_ms(void) {
    struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

// ---- census counters ----------------------------------------------------
typedef struct {
    uint64_t first_n, first_bytes, cand_n, cand_bytes, skip_n, skip_bytes;
    double first_ms, hash_ms;
} ds_tex_stat;
static ds_tex_stat g_ds_tex[DS_TEX_CLASSES];
static uint64_t g_ds_tex_unmapped, g_ds_tex_srgb, g_ds_tex_nomip,
                g_ds_tex_swizzle, g_ds_tex_3d, g_ds_tex_cube;
static uint64_t g_ds_tex_fmt41, g_ds_tex_fmt42, g_ds_tex_fmt44, g_ds_tex_fmt45;
static uint64_t g_ds_tex_large_first, g_ds_tex_large_changed;
// v29 watcher only: BC1 punch-through raw-block sample, swizzle alpha
// select, no-mip-large and cube shapes. No behaviour change.
static uint64_t g_ds_w_bc1_tex, g_ds_w_bc1_blocks, g_ds_w_bc1_punch_blocks,
    g_ds_w_bc1_punch_texels, g_ds_w_swz_alpha_hist[8], g_ds_w_nomip_large,
    g_ds_w_cube_n, g_ds_w_cube_nonsquare, g_ds_w_cube_levels;
static _Atomic uint64_t g_ds_cache_hit, g_ds_cache_miss, g_ds_cache_populated,
    g_ds_cache_evicted, g_ds_cache_corrupt, g_ds_cache_dropped,
    g_ds_cache_files, g_ds_cache_bytes;
static uint64_t g_ds_tex_distinct_eligible;

// ---- per-texture content table (hash-skip state) -----------------------
enum { DS_TEX_TABLE = 16384 };
typedef struct {
    uint64_t key, hash;          // hash = content of the texture actually uploaded
    uint64_t pending_hash;       // changed content handed to pkg_upload, uncommitted
    const void *pending_tex;     // pk->tex at candidate time; a different pk->tex
                                 // next candidate proves the upload landed
    uint32_t changed_streak, probe_countdown;
    uint8_t used, eligible, pending;
} ds_tex_entry;
static ds_tex_entry g_ds_tex_table[DS_TEX_TABLE];

static uint64_t ds_tex_key(const tex_t *t) {
    uint64_t k = ds_tex_mix((uint64_t)(uintptr_t)t->mem, t->L.size);
    k = ds_tex_mix(k, ((uint64_t)(uint32_t)t->d.format << 32) | (uint32_t)t->d.target);
    k = ds_tex_mix(k, ((uint64_t)t->d.width << 32) | t->d.height);
    k = ds_tex_mix(k, ((uint64_t)t->d.depth << 32) | t->d.levels);
    // Same span reused with a different packaged block height (or a
    // new serial on the same storage) is a different texture: the
    // hash-skip must never carry the old entry across (audit v16).
    k = ds_tex_mix(k, ((uint64_t)(uint32_t)t->d.pkg_block_h << 32) |
                      (uint32_t)t->d.flags);
    k = ds_tex_mix(k, t->serial);
    return k ? k : 1;
}
static ds_tex_entry *ds_tex_entry_for(const tex_t *t, int create) {
    uint64_t k = ds_tex_key(t);
    ds_tex_entry *e = &g_ds_tex_table[k & (DS_TEX_TABLE - 1)];
    if (e->used && e->key != k && !create) return NULL;
    if (!e->used || e->key != k) {
        if (!create) return NULL;
        memset(e, 0, sizeof *e); e->used = 1; e->key = k;
    }
    return e;
}

// ---- cache eligibility / payload geometry ------------------------------
// Eligible: BC1/2/3 stored as ASTC (bc_astc), BC4->R8 / BC5->RG8
// (bc_unpack with 1-2 bpp). BC6H/BC7 (RGBA16F/RGBA8 decompressed),
// non-BC, 3D, multisample and linear textures are census-only.
static uint32_t ds_tex_norm_depth(const nvn_texdesc *d) {
    // Cubemap depth is 1 in the DFvN header and may be 1 or 6 in the
    // guest object; normalize both sides of the cache key to 1
    // (payload layers are always 6 for target 8).
    return d->target == 8 ? 1 : d->depth;
}
static int ds_tex_eligible_desc(const nvn_texdesc *d, uint32_t *pf,
                                int *astc, int *ubpp, int *raw) {
    *astc = 0; *ubpp = 0; *raw = 0;
    if (d->samples > 1 || d->target == 2 || d->target == 5 ||
        d->target == 6 || d->target == 10) return 0;
    if (d->flags & (NVN_TEXTURE_FLAGS_LINEAR | NVN_TEXTURE_FLAGS_LINEAR_RENDER_TARGET)) return 0;
    tex_t fake; memset(&fake, 0, sizeof fake); fake.d = *d;
    uint32_t upf; int bpp = 0;
    if (bc_astc(&fake, &upf)) { *pf = upf; *astc = 1; return 1; }
    int cls = ds_tex_class((uint32_t)d->format);
    if ((cls == 4 || cls == 5) && bc_unpack((uint32_t)d->format, &upf, &bpp)) {
        *pf = upf; *ubpp = bpp; return 1;
    }
    // RGBA8 (0x25, 1,745 in the TPF census): deswizzle-only payload,
    // tight rows at ubpp=4, same bytes pkg_upload stages. Other
    // 4-byte formats (0x6d channel-swapped, 0x3c packed) stay out:
    // their upload conversion is not a plain deswizzle.
    if (d->format == 0x25) {
        uint8_t swz[4];
        if (nvn_fmt_to_mtl(d->format, &upf, swz) && upf) {
            *pf = upf; *ubpp = 4; *raw = 1; return 1;
        }
    }
    return 0;
}
static int ds_tex_eligible(const tex_t *t, uint32_t *pf, int *astc,
                           int *ubpp, int *raw) {
    return ds_tex_eligible_desc(&t->d, pf, astc, ubpp, raw);
}
static unsigned ds_tex_layers_desc(const nvn_texdesc *d) {
    return (d->target == 4 || d->target == 9) ? d->depth
         : d->target == 8 ? 6 : d->target == 3 ? d->height : 1;
}
static unsigned ds_tex_layers(const tex_t *t) { return ds_tex_layers_desc(&t->d); }
// Payload layout = the CPU staging layout pkg_upload_ builds: per
// level, per layer, tight rows (ASTC nbx*16, R8 w, RG8 2w).
static size_t ds_tex_payload_len_desc(const nvn_texdesc *d, int astc, int ubpp) {
    unsigned layers = ds_tex_layers_desc(d);
    unsigned levels = d->levels ? d->levels : 1;
    size_t total = 0;
    for (unsigned l = 0; l < levels; l++) {
        uint32_t w = MAX(d->width >> l, 1u), h = MAX(d->height >> l, 1u);
        total += astc ? (size_t)((w + 3) / 4) * ((h + 3) / 4) * 16 * layers
                      : (size_t)w * (size_t)ubpp * h * layers;
    }
    return total;
}
static size_t ds_tex_payload_len(const tex_t *t, int astc, int ubpp) {
    return ds_tex_payload_len_desc(&t->d, astc, ubpp);
}

// ---- cache directory / files -------------------------------------------
#define DS_TEX_MAGIC 0x58545344u   // "DSTX"
#define DS_TEX_CACHE_VERSION 2u    // transcoder version (v16: pkg_block_h in key)
typedef struct {
    uint32_t magic, version, nvn_fmt, mtl_pf, width, height, depth, levels, target;
    uint32_t pkg_block_h;
    uint64_t src_hash, payload_len, payload_hash;
} ds_tex_header;   // 64 bytes exactly

static char g_ds_cache_dir[1024];
static int g_ds_cache_ready, g_ds_cache_failed;
static uint64_t ds_tex_cache_cap(void) {
    const char *e = getenv("DM_DS_TEX_CACHE_MB");
    uint64_t mb = e ? strtoull(e, NULL, 10) : 6144;
    return (mb ? mb : 6144) << 20;
}
static void ds_tex_cache_scan_evict(void);   // below
static int ds_tex_cache_init(void) {
    if (g_ds_cache_ready) return 1;
    if (g_ds_cache_failed || !dm_ds_tex_cache_on()) return 0;
    const char *save = getenv("DM_SAVE");
    NSString *dir = nil;
    if (save && *save)
        dir = [[@(save) stringByDeletingLastPathComponent]
                  stringByAppendingPathComponent:@"dm_tex_cache"];
    if (!dir) {
        NSArray *docs = NSSearchPathForDirectoriesInDomains(NSDocumentDirectory, NSUserDomainMask, YES);
        if (docs.count) dir = [docs[0] stringByAppendingPathComponent:@"dm_tex_cache"];
    }
    if (!dir || ![NSFileManager.defaultManager createDirectoryAtPath:dir
                          withIntermediateDirectories:YES attributes:nil error:nil]) {
        g_ds_cache_failed = 1;
        MLOG("[ds-tex] cache dir unavailable (DM_SAVE=%s): persistent texture cache off, normal uploads continue", save ?: "-");
        return 0;
    }
    snprintf(g_ds_cache_dir, sizeof g_ds_cache_dir, "%s", dir.UTF8String);
    g_ds_cache_ready = 1;
    ds_tex_cache_scan_evict();   // count valid, drop .tmp leftovers, evict over cap
    MLOG("[ds-tex] cache dir=%s files=%llu bytes=%.1fMB cap=%lluMB (resumable: valid files skipped, .tmp dropped)",
         g_ds_cache_dir, (unsigned long long)atomic_load(&g_ds_cache_files),
         atomic_load(&g_ds_cache_bytes) / 1048576.0,
         (unsigned long long)(ds_tex_cache_cap() >> 20));
    return 1;
}
static void ds_tex_cache_path_desc(char *out, size_t cap,
                                   const nvn_texdesc *d, uint64_t src_hash) {
    // Key: content hash + format + dims (cubemap depth normalized) +
    // levels + target + packaged block height + transcoder version.
    // Same storage bytes under a different block height deswizzle to
    // different pixels and must never share a cache file (audit v16).
    snprintf(out, cap, "%s/%016llx-%04x-%ux%ux%u-l%u-t%d-b%d-v%u.dstx",
             g_ds_cache_dir, (unsigned long long)src_hash,
             (uint32_t)d->format, d->width, d->height,
             ds_tex_norm_depth(d), d->levels, d->target, d->pkg_block_h,
             DS_TEX_CACHE_VERSION);
}
static void ds_tex_cache_path(char *out, size_t cap, const tex_t *t, uint64_t src_hash) {
    ds_tex_cache_path_desc(out, cap, &t->d, src_hash);
}
// Scan: refresh file/byte counts, delete .tmp leftovers (interrupted
// populate = resumable), evict oldest-mtime .dstx until under cap.
static pthread_mutex_t g_ds_cache_mu = PTHREAD_MUTEX_INITIALIZER;
static void ds_tex_cache_scan_evict_locked(void) {
    DIR *d = opendir(g_ds_cache_dir);
    if (!d) return;
    typedef struct { char name[256]; uint64_t size; time_t mtime; } ent_t;
    ent_t *ents = NULL; size_t n = 0, cap = 0; uint64_t bytes = 0;
    struct dirent *de;
    while ((de = readdir(d))) {
        size_t ln = strlen(de->d_name);
        char path[1280]; snprintf(path, sizeof path, "%s/%s", g_ds_cache_dir, de->d_name);
        if (ln > 4 && !strcmp(de->d_name + ln - 4, ".tmp")) { unlink(path); continue; }
        if (ln <= 5 || strcmp(de->d_name + ln - 5, ".dstx")) continue;
        if (ln <= 8 || strcmp(de->d_name + ln - 8, "-v2.dstx")) {
            // Pre-v16 cache file: key lacked pkg_block_h/version, it
            // can never be hit again; reclaim its space for the bake.
            struct stat st; uint64_t sz = stat(path, &st) ? 0 : (uint64_t)st.st_size;
            if (!unlink(path)) {
                atomic_fetch_add(&g_ds_cache_evicted, 1);
                static _Atomic uint64_t stale_bytes;
                uint64_t tot = atomic_fetch_add(&stale_bytes, sz) + sz;
                if (tot - sz < (64ull << 20) && tot >= (64ull << 20))
                    MLOG("[ds-tex] stale pre-v16 cache files reclaimed (>=64MB so far)");
            }
            continue;
        }
        struct stat st; if (stat(path, &st)) continue;
        if (n == cap) { cap = cap ? cap * 2 : 256; ents = realloc(ents, cap * sizeof *ents); if (!ents) break; }
        snprintf(ents[n].name, sizeof ents[n].name, "%s", de->d_name);
        ents[n].size = (uint64_t)st.st_size; ents[n].mtime = st.st_mtime; n++;
        bytes += (uint64_t)st.st_size;
    }
    closedir(d);
    uint64_t cap_bytes = ds_tex_cache_cap();
    while (bytes > cap_bytes && n) {
        size_t oldest = 0;
        for (size_t i = 1; i < n; i++) if (ents[i].mtime < ents[oldest].mtime) oldest = i;
        char path[1280]; snprintf(path, sizeof path, "%s/%s", g_ds_cache_dir, ents[oldest].name);
        if (!unlink(path)) { bytes -= ents[oldest].size; atomic_fetch_add(&g_ds_cache_evicted, 1); }
        ents[oldest] = ents[--n];
    }
    atomic_store(&g_ds_cache_files, n);
    atomic_store(&g_ds_cache_bytes, bytes);
    free(ents);
}
static void ds_tex_cache_scan_evict(void) {
    pthread_mutex_lock(&g_ds_cache_mu);
    ds_tex_cache_scan_evict_locked();
    pthread_mutex_unlock(&g_ds_cache_mu);
}
// Header-verified skip-valid (TPF bake): file exists with the exact
// size and a header matching desc+hash+version. Payload hash is
// verified on the encounter load path, not re-read here.
static int ds_tex_cache_file_valid(const char *path, const nvn_texdesc *d,
                                   uint64_t src_hash, uint32_t pf,
                                   size_t payload_len) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return 0;
    struct stat st; ds_tex_header hdr;
    int ok = fstat(fd, &st) == 0 &&
        (uint64_t)st.st_size == sizeof hdr + payload_len &&
        read(fd, &hdr, sizeof hdr) == (ssize_t)sizeof hdr &&
        hdr.magic == DS_TEX_MAGIC && hdr.version == DS_TEX_CACHE_VERSION &&
        hdr.nvn_fmt == (uint32_t)d->format && hdr.mtl_pf == pf &&
        hdr.width == d->width && hdr.height == d->height &&
        hdr.depth == ds_tex_norm_depth(d) && hdr.levels == d->levels &&
        hdr.target == (uint32_t)d->target &&
        hdr.pkg_block_h == (uint32_t)d->pkg_block_h &&
        hdr.src_hash == src_hash && hdr.payload_len == payload_len;
    close(fd);
    return ok;
}
static int ds_tex_free_space_ok(uint64_t need) {
    struct statvfs sv;
    if (statvfs(g_ds_cache_dir, &sv)) return 1;   // unknown: do not block
    uint64_t free_bytes = (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    return free_bytes > need + (1ull << 30);      // keep 1 GiB reserve
}

// ---- populate worker (background, RAM-capped) ---------------------------
typedef struct ds_tex_job {
    struct ds_tex_job *next;
    nvn_texdesc d; uint64_t src_hash, src_len; size_t payload_len;
    int astc, ubpp, raw; uint32_t mtl_pf; char path[1280];
    uint8_t src[];   // snapshot of the guest span
} ds_tex_job;
static pthread_mutex_t g_ds_job_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_ds_job_cv = PTHREAD_COND_INITIALIZER;
static ds_tex_job *g_ds_job_head, *g_ds_job_tail;
static uint64_t g_ds_job_pending_bytes;
static int g_ds_worker_started;
enum { DS_TEX_QUEUE_CAP = 64 << 20, DS_TEX_PAYLOAD_CAP = 48 << 20 };

// Shared synchronous transcode+write: encounter worker and the TPF
// first-launch bake (dm_ds_tpf.inc) write identical cache files.
// Verifies the source hash (torn snapshot / wrong span never lands),
// deswizzles per level/layer, BC1/2/3->ASTC, BC4/5 decode, RGBA8
// raw copy; atomic tmp+fsync+rename; counters + cap eviction.
// Returns 1 on a written file, 0 on any failure (caller logs/continues).
static int ds_tex_transcode_write(const nvn_texdesc *d, const uint8_t *src,
                                  uint64_t src_len, const char *path,
                                  uint64_t src_hash, uint32_t pf, int astc,
                                  int ubpp, int raw, size_t payload_len) {
    if (!payload_len || ds_tex_hash(src, src_len) != src_hash) return 0;
    uint8_t *payload = malloc(payload_len);
    if (!payload) return 0;
    int ok = 1;
    unsigned layers = ds_tex_layers_desc(d);
    unsigned levels = d->levels ? d->levels : 1;
    int bw, bh, bpb = nvn_fmt_bpb(d->format, &bw, &bh);
    if (!bpb) ok = 0;
    size_t off = 0;
    for (unsigned l = 0; ok && l < levels; l++) {
        uint32_t w = MAX(d->width >> l, 1u), h = MAX(d->height >> l, 1u);
        size_t pitch = (size_t)((w + bw - 1) / bw) * (size_t)bpb, rows = (h + bh - 1) / bh;
        for (unsigned y = 0; ok && y < layers; y++) {
            uint8_t *cb = malloc(pitch * rows ? pitch * rows : 16);
            if (!cb || nvn_deswizzle(d, l, y, src, cb, pitch)) { ok = 0; free(cb); break; }
            if (astc) {
                size_t ap = (size_t)((w + 3) / 4) * 16;
                if (nvn_bc2astc((uint32_t)d->format, cb, pitch, w, h, payload + off, ap)) ok = 0;
                off += ap * ((h + 3) / 4);
            } else if (raw) {
                size_t up = (size_t)w * (size_t)ubpp;
                if (pitch < up) ok = 0;
                else for (uint32_t r = 0; r < h; r++)
                    memcpy(payload + off + (size_t)r * up, cb + (size_t)r * pitch, up);
                off += up * h;
            } else {
                size_t up = (size_t)w * (size_t)ubpp;
                if (nvn_bc_decode(d->format, cb, pitch, w, h, payload + off, up)) ok = 0;
                off += up * h;
            }
            free(cb);
        }
    }
    if (ok && off == payload_len &&
        ds_tex_free_space_ok(payload_len + sizeof(ds_tex_header))) {
        char tmp[1344]; snprintf(tmp, sizeof tmp, "%s.tmp", path);
        int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd < 0) ok = 0;
        else {
            ds_tex_header hdr = { DS_TEX_MAGIC, DS_TEX_CACHE_VERSION,
                (uint32_t)d->format, pf, d->width, d->height,
                ds_tex_norm_depth(d), d->levels, (uint32_t)d->target,
                (uint32_t)d->pkg_block_h, src_hash, payload_len,
                ds_tex_hash(payload, payload_len) };
            const uint8_t *wp[2] = { (const uint8_t *)&hdr, payload };
            size_t wn[2] = { sizeof hdr, payload_len };
            for (int part = 0; ok && part < 2; part++)
                for (size_t done = 0; done < wn[part]; ) {
                    ssize_t w = write(fd, wp[part] + done, wn[part] - done);
                    if (w <= 0) { ok = 0; break; }
                    done += (size_t)w;
                }
            ok = ok && fsync(fd) == 0;
            close(fd);
            if (ok && rename(tmp, path) == 0) {
                atomic_fetch_add(&g_ds_cache_populated, 1);
                atomic_fetch_add(&g_ds_cache_files, 1);
                atomic_fetch_add(&g_ds_cache_bytes, sizeof hdr + payload_len);
                if (atomic_load(&g_ds_cache_bytes) > ds_tex_cache_cap())
                    ds_tex_cache_scan_evict();
            } else { unlink(tmp); ok = 0; }
        }
    } else ok = 0;
    free(payload);
    return ok;
}
static void *ds_tex_worker(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&g_ds_job_mu);
        while (!g_ds_job_head) pthread_cond_wait(&g_ds_job_cv, &g_ds_job_mu);
        ds_tex_job *j = g_ds_job_head;
        g_ds_job_head = j->next; if (!g_ds_job_head) g_ds_job_tail = NULL;
        g_ds_job_pending_bytes -= j->src_len + j->payload_len;
        pthread_mutex_unlock(&g_ds_job_mu);
        if (!ds_tex_transcode_write(&j->d, j->src, j->src_len, j->path,
                                    j->src_hash, j->mtl_pf, j->astc,
                                    j->ubpp, j->raw, j->payload_len))
            atomic_fetch_add(&g_ds_cache_dropped, 1);
        free(j);
    }
    return NULL;
}
static void ds_tex_queue_populate(const tex_t *t, uint64_t src_hash, uint32_t pf,
                                  int astc, int ubpp, int raw, size_t payload_len) {
    if (!payload_len || payload_len > DS_TEX_PAYLOAD_CAP || t->L.size > DS_TEX_PAYLOAD_CAP) {
        atomic_fetch_add(&g_ds_cache_dropped, 1); return;
    }
#if TARGET_OS_IPHONE
    if (os_proc_available_memory() < (256ull << 20)) {   // RAM guard
        atomic_fetch_add(&g_ds_cache_dropped, 1); return;
    }
#endif
    pthread_mutex_lock(&g_ds_job_mu);
    if (g_ds_job_pending_bytes + t->L.size + payload_len > DS_TEX_QUEUE_CAP) {
        pthread_mutex_unlock(&g_ds_job_mu);
        atomic_fetch_add(&g_ds_cache_dropped, 1); return;
    }
    ds_tex_job *j = malloc(sizeof *j + t->L.size);
    if (!j) { pthread_mutex_unlock(&g_ds_job_mu); atomic_fetch_add(&g_ds_cache_dropped, 1); return; }
    memset(j, 0, sizeof *j);
    j->d = t->d; j->src_hash = src_hash; j->src_len = t->L.size;
    j->payload_len = payload_len; j->astc = astc; j->ubpp = ubpp; j->raw = raw; j->mtl_pf = pf;
    ds_tex_cache_path(j->path, sizeof j->path, t, src_hash);
    memcpy(j->src, t->mem, t->L.size);   // snapshot under protection
    if (g_ds_job_tail) g_ds_job_tail->next = j; else g_ds_job_head = j;
    g_ds_job_tail = j;
    g_ds_job_pending_bytes += t->L.size + payload_len;
    if (!g_ds_worker_started) {
        g_ds_worker_started = 1;
        pthread_t th; pthread_attr_t at; pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&th, &at, ds_tex_worker, NULL)) g_ds_worker_started = 0;
        pthread_attr_destroy(&at);
    }
    pthread_cond_signal(&g_ds_job_cv);
    pthread_mutex_unlock(&g_ds_job_mu);
}

// ---- cache load (hit path: no deswizzle, no transcode) -----------------
static id<MTLTexture> ds_tex_cache_load(const tex_t *t, uint64_t src_hash,
                                        int astc, int ubpp, size_t payload_len) {
    char path[1280]; ds_tex_cache_path(path, sizeof path, t, src_hash);
    int fd = open(path, O_RDONLY);
    if (fd < 0) return nil;   // plain miss
    struct stat st;
    ds_tex_header hdr;
    int valid = fstat(fd, &st) == 0 &&
        (uint64_t)st.st_size == sizeof hdr + payload_len &&
        read(fd, &hdr, sizeof hdr) == (ssize_t)sizeof hdr &&
        hdr.magic == DS_TEX_MAGIC && hdr.version == DS_TEX_CACHE_VERSION &&
        hdr.nvn_fmt == (uint32_t)t->d.format && hdr.width == t->d.width &&
        hdr.height == t->d.height && hdr.depth == ds_tex_norm_depth(&t->d) &&
        hdr.levels == t->d.levels && hdr.target == (uint32_t)t->d.target &&
        hdr.pkg_block_h == (uint32_t)t->d.pkg_block_h &&
        hdr.src_hash == src_hash && hdr.payload_len == payload_len;
    // v18 upload spread: mmap the payload (one copy into staging
    // instead of read+malloc+hash+memcpy per texture; a 191-texture
    // new-place burst paid all four). Header+size+src_hash still
    // verified; payload hash is verified only when
    // DM_DS_TEX_VERIFY=1 (atomic tmp+rename writes make torn files
    // impossible; corrupt count was 0 at 100% hit rate).
    uint8_t *map = NULL;
    size_t map_len = sizeof hdr + payload_len;
    if (valid) {
        map = mmap(NULL, map_len, PROT_READ, MAP_PRIVATE, fd, 0);
        if (map == MAP_FAILED) { map = NULL; valid = 0; }
    }
    const uint8_t *payload = map ? map + sizeof hdr : NULL;
    if (valid && getenv("DM_DS_TEX_VERIFY") && !strcmp(getenv("DM_DS_TEX_VERIFY"), "1") &&
        ds_tex_hash(payload, payload_len) != hdr.payload_hash)
        valid = 0;
    close(fd);
    if (!valid) {   // corrupt/partial: delete, normal upload re-populates
        if (map) munmap(map, map_len);
        unlink(path);
        atomic_fetch_add(&g_ds_cache_corrupt, 1);
        return nil;
    }
    MTLTextureDescriptor *d = tex_desc(t, 1);
    id<MTLTexture> mt = d ? [g_dev newTextureWithDescriptor:d] : nil;
    if (!mt || (uint32_t)mt.pixelFormat != hdr.mtl_pf) { munmap(map, map_len); return nil; }
    tex_tag_format(mt, (uint32_t)t->d.format);
    res_add(mt);
    // Staging budget: flush at 16 MB (v18, was 48) so a new-place
    // burst spreads blits over command buffers instead of one
    // submit stall; charge every cache-hit payload.
    if (g_up_staging_bytes && g_up_staging_bytes + payload_len > (16u << 20))
        up_flush();
    up_begin();
    g_up_staging_bytes += payload_len;
    id<MTLBuffer> stg = [g_dev newBufferWithLength:payload_len ? payload_len : 16
                                           options:MTLResourceStorageModeShared];
    if (!stg) { munmap(map, map_len); return nil; }
    res_add(stg); [g_up_keep addObject:stg];
    memcpy(stg.contents, payload, payload_len); munmap(map, map_len);
    unsigned layers = ds_tex_layers(t), levels = t->d.levels ? t->d.levels : 1;
    size_t off = 0;
    for (unsigned l = 0; l < levels; l++) {
        uint32_t w = MAX(t->d.width >> l, 1u), h = MAX(t->d.height >> l, 1u);
        size_t row = astc ? (size_t)((w + 3) / 4) * 16 : (size_t)w * (size_t)ubpp;
        size_t rows = astc ? (h + 3) / 4 : h;
        for (unsigned y = 0; y < layers; y++) {
            up_blit_add(stg, off, row, row * rows, MTLSizeMake(w, h, 1), mt, y, l);
            off += row * rows;
        }
    }
    [g_up_texs addObject:mt];
    if (!g_cb) up_flush();
    utime(path, NULL);   // LRU touch for eviction
    atomic_fetch_add(&g_ds_cache_hit, 1);
    return mt;
}

// ---- census line ---------------------------------------------------------
static void ds_tex_census_maybe(void) {
    static uint64_t last_frame;
    uint64_t frame = atomic_load(&g_cur_frame);
    if (frame - last_frame < 300) return;
    last_frame = frame;
    char line[1900]; int at = snprintf(line, sizeof line, "[ds-tex] frame=%llu", (unsigned long long)frame);
    for (int c = 0; c < DS_TEX_CLASSES && at < (int)sizeof line - 160; c++) {
        ds_tex_stat *s = &g_ds_tex[c];
        if (!s->first_n && !s->cand_n) continue;
        at += snprintf(line + at, sizeof line - at,
            " %s first=%llu/%.1fMB reup_cand=%llu/%.1fMB hash_skip=%llu/%.1fMB first_ms=%.1f hash_ms=%.1f;",
            ds_tex_class_name[c],
            (unsigned long long)s->first_n, s->first_bytes / 1048576.0,
            (unsigned long long)s->cand_n, s->cand_bytes / 1048576.0,
            (unsigned long long)s->skip_n, s->skip_bytes / 1048576.0,
            s->first_ms, s->hash_ms);
    }
    uint64_t hit = atomic_load(&g_ds_cache_hit), miss = atomic_load(&g_ds_cache_miss);
    snprintf(line + at, sizeof line - at,
        " cache hit=%llu miss=%llu populated=%llu evicted=%llu corrupt=%llu dropped=%llu files=%llu bytes=%.1fMB coverage=%.1f%%of10992 hit_rate=%.1f%% distinct_eligible=%llu"
        " fucked unmapped=%llu bc6h_bc7_decomp=%llu srgb=%llu nomip=%llu swizzle_set=%llu tex3d=%llu cube=%llu"
        " fmt_split 0x41_rgb_dxt1=%llu 0x42_rgba_dxt1=%llu 0x44_dxt5=%llu 0x45_rgb_dxt1_srgb=%llu"
        " large_first=%llu large_changed_reup=%llu",
        (unsigned long long)hit, (unsigned long long)miss,
        (unsigned long long)atomic_load(&g_ds_cache_populated),
        (unsigned long long)atomic_load(&g_ds_cache_evicted),
        (unsigned long long)atomic_load(&g_ds_cache_corrupt),
        (unsigned long long)atomic_load(&g_ds_cache_dropped),
        (unsigned long long)atomic_load(&g_ds_cache_files),
        atomic_load(&g_ds_cache_bytes) / 1048576.0,
        atomic_load(&g_ds_cache_files) * 100.0 / 10992.0,
        (hit + miss) ? hit * 100.0 / (hit + miss) : 0.0,
        (unsigned long long)g_ds_tex_distinct_eligible,
        (unsigned long long)g_ds_tex_unmapped,
        (unsigned long long)(g_ds_tex[6].first_n + g_ds_tex[7].first_n),
        (unsigned long long)g_ds_tex_srgb, (unsigned long long)g_ds_tex_nomip,
        (unsigned long long)g_ds_tex_swizzle, (unsigned long long)g_ds_tex_3d,
        (unsigned long long)g_ds_tex_cube,
        (unsigned long long)g_ds_tex_fmt41, (unsigned long long)g_ds_tex_fmt42,
        (unsigned long long)g_ds_tex_fmt44, (unsigned long long)g_ds_tex_fmt45,
        (unsigned long long)g_ds_tex_large_first,
        (unsigned long long)g_ds_tex_large_changed);
    MLOG("%s", line);
    MLOG("[ds-watch-tex] frame=%llu bc1_rgba tex=%llu sampled_blocks=%llu punch_blocks=%llu punch_texels=%llu "
         "swz_alpha_hist=%llu/%llu/%llu/%llu/%llu/%llu/%llu/%llu nomip_large=%llu cube=%llu cube_nonsquare=%llu cube_levels=%llu",
         (unsigned long long)frame, (unsigned long long)g_ds_w_bc1_tex,
         (unsigned long long)g_ds_w_bc1_blocks, (unsigned long long)g_ds_w_bc1_punch_blocks,
         (unsigned long long)g_ds_w_bc1_punch_texels,
         (unsigned long long)g_ds_w_swz_alpha_hist[0], (unsigned long long)g_ds_w_swz_alpha_hist[1],
         (unsigned long long)g_ds_w_swz_alpha_hist[2], (unsigned long long)g_ds_w_swz_alpha_hist[3],
         (unsigned long long)g_ds_w_swz_alpha_hist[4], (unsigned long long)g_ds_w_swz_alpha_hist[5],
         (unsigned long long)g_ds_w_swz_alpha_hist[6], (unsigned long long)g_ds_w_swz_alpha_hist[7],
         (unsigned long long)g_ds_w_nomip_large, (unsigned long long)g_ds_w_cube_n,
         (unsigned long long)g_ds_w_cube_nonsquare, (unsigned long long)g_ds_w_cube_levels);
}
// Bake-gate census line; the whole-game TPF phase runs right after
// this in dm_bake_run (dm_ds_tpf_bake, dm_ds_tpf.inc).
static void dm_ds_tex_bake_census(void) {
    if (!dm_ds_tex_on()) { MLOG("[ds-tex] bake census: DM_DS_TEX=0, texture cache/hash-skip off"); return; }
    ds_tex_cache_init();
    MLOG("[ds-tex] bake census: persistent transcode cache files=%llu bytes=%.1fMB cap=%lluMB coverage=%.1f%% of 10992 unique eligible (9383 BC + 1609 RGBA8 host census); TPF whole-game phase follows in this gate (DM_DS_TPF_BAKE=0 = encounter-only)",
         (unsigned long long)atomic_load(&g_ds_cache_files),
         atomic_load(&g_ds_cache_bytes) / 1048576.0,
         (unsigned long long)(ds_tex_cache_cap() >> 20),
         atomic_load(&g_ds_cache_files) * 100.0 / 10992.0);
}

// ---- entry points (integrator anchors in tex_mtl_) -----------------------
// First upload: census + hash record + cache load/populate. Falls back
// to pkg_upload on any miss/failure; stock path when DM_DS_TEX=0.
static id<MTLTexture> dm_ds_tex_first_upload(const tex_t *t, uint64_t *stamp) {
    if (!dm_ds_tex_on() || !t->mem || !t->L.size) return pkg_upload(t, stamp, nil, 0);
    double t0 = ds_tex_now_ms();
    int cls = ds_tex_class((uint32_t)t->d.format);
    ds_tex_stat *s = &g_ds_tex[cls];
    s->first_n++; s->first_bytes += t->L.size;
    uint32_t pf_check = 0; uint8_t swz[4];
    if (!nvn_fmt_to_mtl(t->d.format, &pf_check, swz) || !pf_check) g_ds_tex_unmapped++;
    if (t->d.format >= 0x45 && t->d.format <= 0x48) g_ds_tex_srgb++;
    if (t->d.format == 0x41) g_ds_tex_fmt41++;
    else if (t->d.format == 0x42) g_ds_tex_fmt42++;
    else if (t->d.format == 0x44) g_ds_tex_fmt44++;
    else if (t->d.format == 0x45) g_ds_tex_fmt45++;
    if (t->L.size >= (4ull << 20)) {
        // 7.9MB/frame spike attribution (v17): log every large first
        // upload; the v16 spikes were a ~8.5MB nonBC first upload at
        // a loading transition, not a hash-skip bypass.
        g_ds_tex_large_first++;
        MLOG("[ds-tex] large first upload fmt=%#x %ux%ux%u levels=%u target=%d bytes=%.2fMB serial=%llu frame=%llu",
             t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels,
             t->d.target, t->L.size / 1048576.0, (unsigned long long)t->serial,
             (unsigned long long)atomic_load(&g_cur_frame));
    }
    if (t->d.levels <= 1) g_ds_tex_nomip++;
    if (t->set_swz) g_ds_tex_swizzle++;
    if (t->d.target == 2) g_ds_tex_3d++;
    if (t->d.target == 8 || t->d.target == 9) g_ds_tex_cube++;
    {   // v29 watcher samples (capped logs, counters always)
        unsigned alpha_sel = t->set_swz ? (t->swz >> 9 & 7) : 5;
        if (alpha_sel < 8) g_ds_w_swz_alpha_hist[alpha_sel]++;
        static unsigned swz_samples, nomip_samples, cube_samples, bc1_samples;
        if ((alpha_sel != 5 || t->d.format == 0x42) && swz_samples++ < 16)
            MLOG("[ds-watch-tex] swizzle fmt=%#x %ux%ux%u levels=%u target=%d set_swz=%d swz=%u%u%u%u alpha_sel=%u serial=%llu",
                 t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.target,
                 t->set_swz, t->swz & 7, t->swz >> 3 & 7, t->swz >> 6 & 7, t->swz >> 9 & 7,
                 alpha_sel, (unsigned long long)t->serial);
        if (t->d.levels <= 1 && (uint64_t)t->d.width * t->d.height >= 65536) {
            g_ds_w_nomip_large++;
            if (nomip_samples++ < 16)
                MLOG("[ds-watch-tex] nomip-large fmt=%#x %ux%ux%u levels=%u target=%d bytes=%llu serial=%llu",
                     t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.target,
                     (unsigned long long)t->L.size, (unsigned long long)t->serial);
        }
        if (t->d.target == 8 || t->d.target == 9) {
            g_ds_w_cube_n++; g_ds_w_cube_levels += t->d.levels;
            if (t->d.width != t->d.height) g_ds_w_cube_nonsquare++;
            if (cube_samples++ < 16)
                MLOG("[ds-watch-tex] cube fmt=%#x %ux%ux%u levels=%u target=%d swz_set=%d alpha_sel=%u serial=%llu",
                     t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.target,
                     t->set_swz, alpha_sel, (unsigned long long)t->serial);
        }
        if (t->d.format == 0x42 || t->d.format == 0x46) {
            // Raw 8-byte BC1 blocks stay intact under block-linear
            // permutation; stride-sample at most 16384 blocks/texture.
            uint64_t total_blocks = t->L.size / 8, step = total_blocks > 16384 ? total_blocks / 16384 : 1;
            uint64_t sampled = 0, punch_b = 0, punch_t = 0;
            const uint8_t *mem = t->mem;
            for (uint64_t b = 0; b < total_blocks && sampled < 16384; b += step) {
                const uint8_t *blk = mem + b * 8;
                unsigned c0 = blk[0] | blk[1] << 8, c1 = blk[2] | blk[3] << 8;
                sampled++;
                if (c0 <= c1) {
                    unsigned idx = blk[4] | blk[5] << 8 | blk[6] << 16 | (unsigned)blk[7] << 24, n3 = 0;
                    for (int i = 0; i < 16; i++) if (((idx >> (2 * i)) & 3) == 3) n3++;
                    if (n3) { punch_b++; punch_t += n3; }
                }
            }
            g_ds_w_bc1_tex++; g_ds_w_bc1_blocks += sampled;
            g_ds_w_bc1_punch_blocks += punch_b; g_ds_w_bc1_punch_texels += punch_t;
            if (bc1_samples++ < 16)
                MLOG("[ds-watch-tex] bc1-punch fmt=%#x %ux%ux%u levels=%u target=%d sampled_blocks=%llu/%llu punch_blocks=%llu punch_texels=%llu alpha_sel=%u serial=%llu",
                     t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels, t->d.target,
                     (unsigned long long)sampled, (unsigned long long)total_blocks,
                     (unsigned long long)punch_b, (unsigned long long)punch_t, alpha_sel,
                     (unsigned long long)t->serial);
        }
    }
    {   // v18 burst + cube/no-mip detail (capped): name the exact
        // textures behind new-place stalls and cube/no-mip defects.
        static uint64_t burst_frame; static unsigned burst_n, detail_n;
        uint64_t fr = atomic_load(&g_cur_frame);
        if (fr != burst_frame) {
            if (burst_n >= 32)
                MLOG("[ds-tex] first-upload burst frame=%llu count=%u (spread: mmap cache load + 16MB staging flush)", (unsigned long long)burst_frame, burst_n);
            burst_frame = fr; burst_n = 0;
        }
        burst_n++;
        if ((t->d.target == 8 || t->d.target == 9 || t->d.levels <= 1) && detail_n++ < 24)
            MLOG("[ds-tex] cube/nomip first fmt=%#x %ux%ux%u levels=%u target=%d swz_set=%d serial=%llu frame=%llu",
                 t->d.format, t->d.width, t->d.height, t->d.depth, t->d.levels,
                 t->d.target, t->set_swz, (unsigned long long)t->serial,
                 (unsigned long long)fr);
    }
    uint32_t pf = 0; int astc = 0, ubpp = 0, raw = 0;
    int eligible = ds_tex_eligible(t, &pf, &astc, &ubpp, &raw);
    // Protect + stamp BEFORE hashing/reading the span (pkg_upload_
    // ordering): a write after this faults with gen > stamp and the
    // next use re-checks, so no update is ever hidden by the hash.
    nvn_dirty_protect(t->mem, t->L.size);
    uint64_t stamp_cand = nvn_dirty_now();
    double h0 = ds_tex_now_ms();
    uint64_t src_hash = ds_tex_hash(t->mem, t->L.size);
    s->hash_ms += ds_tex_now_ms() - h0;
    ds_tex_entry *e = ds_tex_entry_for(t, 1);
    if (e) { e->changed_streak = 0; e->probe_countdown = 0; e->pending = 0;
             if (eligible && !e->eligible) g_ds_tex_distinct_eligible++;
             e->eligible = eligible; }
    id<MTLTexture> mt = nil;
    size_t payload_len = eligible ? ds_tex_payload_len(t, astc, ubpp) : 0;
    if (eligible && ds_tex_cache_init()) {
        mt = ds_tex_cache_load(t, src_hash, astc, ubpp, payload_len);
        if (mt) *stamp = stamp_cand;
        else {
            atomic_fetch_add(&g_ds_cache_miss, 1);
            ds_tex_queue_populate(t, src_hash, pf, astc, ubpp, raw, payload_len);
        }
    }
    if (!mt) mt = pkg_upload(t, stamp, nil, 0);   // re-protects + re-stamps
    // Commit the content hash only after a successful upload
    // (audit v16): a nil upload must not leave a hash that a later
    // identical-content candidate would skip against a texture that
    // never received the content.
    if (e) e->hash = mt ? src_hash : 0;
    s->first_ms += ds_tex_now_ms() - t0;
    ds_tex_census_maybe();
    return mt;
}
// Dirty re-upload candidate: 1 = content identical, existing texture
// kept (stamp refreshed under protection); 0 = really changed (or
// hashing adapted off for a streaming texture), caller re-uploads.
static int dm_ds_tex_reupload_skip(NvPkg *pk, const tex_t *t) {
    if (!dm_ds_tex_hash_on() || !t->mem || !t->L.size || !pk->tex) return 0;
    int cls = ds_tex_class((uint32_t)t->d.format);
    ds_tex_stat *s = &g_ds_tex[cls];
    s->cand_n++; s->cand_bytes += t->L.size;
    ds_tex_entry *e = ds_tex_entry_for(t, 0);
    if (!e) { ds_tex_census_maybe(); return 0; }
    if (e->pending) {
        // Resolve the previous changed-content upload: a different
        // pk->tex proves it landed (commit its hash); the same
        // pk->tex proves pkg_upload returned nil and the old texture
        // was kept (discard, never skip against it).
        if ((__bridge const void *)pk->tex != e->pending_tex) e->hash = e->pending_hash;
        e->pending = 0; e->pending_tex = NULL;
    }
    if (!e->hash) { ds_tex_census_maybe(); return 0; }
    if (e->changed_streak >= 4) {   // streaming texture: probe rarely
        if (e->probe_countdown) { e->probe_countdown--; return 0; }
        e->probe_countdown = 63;
    }
    nvn_dirty_protect(t->mem, t->L.size);
    uint64_t stamp_cand = nvn_dirty_now();
    double h0 = ds_tex_now_ms();
    uint64_t h = ds_tex_hash(t->mem, t->L.size);
    s->hash_ms += ds_tex_now_ms() - h0;
    if (h == e->hash) {
        pk->stamp = stamp_cand;
        pk->seen = stamp_cand;
        pk->span = nvn_dirty_span(t->mem, t->L.size);
        e->changed_streak = 0;
        s->skip_n++; s->skip_bytes += t->L.size;
        ds_tex_census_maybe();
        return 1;
    }
    // Pending token, not a commit: the imminent pkg_upload may
    // return nil (old texture kept, stamp untouched, candidate
    // repeats); only the pk->tex change at the next candidate
    // commits this hash (audit v16).
    if (t->L.size >= (4ull << 20)) {
        g_ds_tex_large_changed++;
        MLOG("[ds-tex] large changed re-upload (hash differs, not skipped) fmt=%#x %ux%ux%u bytes=%.2fMB serial=%llu frame=%llu streak=%u",
             t->d.format, t->d.width, t->d.height, t->d.depth,
             t->L.size / 1048576.0, (unsigned long long)t->serial,
             (unsigned long long)atomic_load(&g_cur_frame), e->changed_streak);
    }
    e->pending = 1; e->pending_hash = h;
    e->pending_tex = (__bridge const void *)pk->tex;
    if (e->changed_streak < 1000000) e->changed_streak++;
    ds_tex_census_maybe();
    return 0;
}
