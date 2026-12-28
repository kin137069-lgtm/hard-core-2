// dm_ds_tpf.inc -- hard core 2 whole-game texture bake (overlay v16,
// Hamza standing order: first launch build ALL textures+shaders,
// save persistently, resumable, skip valid, progress).
//
// Included right after dm_ds_tex.inc (same classic overlay anchor),
// so it writes the identical dm_tex_cache files through the shared
// ds_tex_transcode_write; dm_bake_run calls dm_ds_tpf_bake() as a
// sequential phase of the bake gate. Failures log and continue:
// nothing here can block boot. DM_DS_TPF_BAKE=0 = encounter-only
// cache exactly as v15.
//
// Enumeration (host census of inputs/romfs.img, 2026-12-27):
// romfs.img -> dvdbnd0/dvdbnd1 (.bdt+.bhd5) -> 6,005 top entries
// (5,184 DCX DFLT, 821 raw) -> BND3 recursion (3,562 fmt 0x7c,
// 13 fmt 0x78, 3 fmt 0x5c) + BDF3 strict DCX scan (140 BDF3,
// 7,824 DCX) + BHF3 headers (140, census only: their members live
// in the paired BDF3) -> 7,503 TPF / 15,151 DFvN textures
// (BC1 12,258, BC3 956, BC2 4, RGBA8 1,745, 0x6d 174, 0x3c 14;
// targets 2D 13,229 + cubemap 1,922) + 37 top-level DFvN and 37
// top-level DDS (skipped, logged). Unique eligible after content
// dedupe: 9,383 BC (~4.66 GB payload) + 1,609 RGBA8 = 10,992,
// ~4.70 GB payload. DFvN: desc at +0x40 (w,h,depth,target,fmt,
// levels,layer_storage), total storage u32 at +0x34, packaged
// block-height byte at +0xa0 (pkg_block_h = byte+1), storage at
// +512, 60-byte trailer; every texture is validated against
// nvn_tex_layout (size and layer_size) before it is trusted.
//
// Resumable: each cache file is atomic (tmp+fsync+rename) and
// skip-valid is header-verified, so a kill mid-bake resumes where
// it stopped. Documents/dm_tpf_manifest.tsv (romfs size + index
// hash identity) makes later launches skip the scan entirely when
// the cache still holds the full set. Free-space preflight:
// estimated remaining payload + 1 GiB reserve, else logged
// fallback to encounter-only. Two transcode workers, bounded
// queue; progress through g_prepare_total/done (estimate 10,992,
// corrected to the exact unique count at scan end).

#if defined(__APPLE__)
#include <compression.h>
#else
#include <stddef.h>
#include <stdint.h>
size_t compression_decode_buffer(uint8_t *, size_t, const uint8_t *,
                                 size_t, void *, int);
#define COMPRESSION_ZLIB 0x205
#endif
#ifndef IMG_ENT_DAMAGED
#include "romfs_image.h"   // copy shipped beside this file by the overlay
#endif

enum { DS_TPF_EST_UNIQUE = 10992 };
#define DS_TPF_EST_PAYLOAD 4703680352ull   // host census, BC+RGBA8
enum { DS_TPF_QUEUE_CAP = 192 << 20, DS_TPF_RAW_CAP = 512 << 20 };

typedef struct {
    _Atomic uint64_t top_entries, top_dcx, top_raw, dcx_fail;
    _Atomic uint64_t bnd3, bnd3_members, bdf3, bdf3_dcx, bhf3;
    _Atomic uint64_t tpf, tpf_textures, top_dfvn, dds_skip;
    _Atomic uint64_t dfvn_bad, layout_mismatch, ineligible;
    _Atomic uint64_t unique, dup, skipped_valid, transcoded, failed;
    _Atomic uint64_t payload_bytes, stored_bytes, raw_bytes;
    double t_scan_ms, t_total_ms;
    _Atomic int gate_complete; _Atomic uint64_t gate_ms, gate_unique, gate_built, gate_skipped, gate_failed;
} ds_tpf_census;
static ds_tpf_census g_tpf;

// ---- bounded job queue (producer = scan, 2 workers) --------------------
typedef struct ds_tpf_job {
    struct ds_tpf_job *next;
    nvn_texdesc d; uint64_t src_hash, src_len; size_t payload_len;
    int astc, ubpp, raw; uint32_t pf; char path[1280];
    uint8_t src[];
} ds_tpf_job;
static pthread_mutex_t g_tpf_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_tpf_cv_work = PTHREAD_COND_INITIALIZER;
static pthread_cond_t g_tpf_cv_room = PTHREAD_COND_INITIALIZER;
static ds_tpf_job *g_tpf_head, *g_tpf_tail;
static uint64_t g_tpf_pending_bytes;
static int g_tpf_queue_closed;

static void *ds_tpf_worker(void *unused) {
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&g_tpf_mu);
        while (!g_tpf_head && !g_tpf_queue_closed)
            pthread_cond_wait(&g_tpf_cv_work, &g_tpf_mu);
        if (!g_tpf_head) { pthread_mutex_unlock(&g_tpf_mu); return NULL; }
        ds_tpf_job *j = g_tpf_head;
        g_tpf_head = j->next; if (!g_tpf_head) g_tpf_tail = NULL;
        g_tpf_pending_bytes -= j->src_len + j->payload_len;
        pthread_cond_signal(&g_tpf_cv_room);
        pthread_mutex_unlock(&g_tpf_mu);
        int ok = ds_tex_transcode_write(&j->d, j->src, j->src_len, j->path,
                                        j->src_hash, j->pf, j->astc,
                                        j->ubpp, j->raw, j->payload_len);
        atomic_fetch_add(ok ? &g_tpf.transcoded : &g_tpf.failed, 1);
        atomic_fetch_add(&g_prepare_done, 1);
        free(j);
    }
}
static void ds_tpf_enqueue(ds_tpf_job *j) {
    pthread_mutex_lock(&g_tpf_mu);
    while (g_tpf_pending_bytes + j->src_len + j->payload_len >
           (uint64_t)DS_TPF_QUEUE_CAP && g_tpf_head)
        pthread_cond_wait(&g_tpf_cv_room, &g_tpf_mu);
    if (g_tpf_tail) g_tpf_tail->next = j; else g_tpf_head = j;
    g_tpf_tail = j;
    g_tpf_pending_bytes += j->src_len + j->payload_len;
    pthread_cond_signal(&g_tpf_cv_work);
    pthread_mutex_unlock(&g_tpf_mu);
}

// ---- dedupe set ---------------------------------------------------------
typedef struct {
    uint64_t hash; uint32_t fmt, w, h, depth, levels, target, pkg;
    uint8_t used;
} ds_tpf_seen;
enum { DS_TPF_SEEN_CAP = 32768 };
static ds_tpf_seen g_tpf_seen[DS_TPF_SEEN_CAP];
static int ds_tpf_seen_insert(const nvn_texdesc *d, uint64_t hash) {
    uint64_t k = ds_tex_mix(hash, ((uint64_t)(uint32_t)d->format << 32) |
                                  (uint32_t)d->target);
    k = ds_tex_mix(k, ((uint64_t)d->width << 32) | d->height);
    k = ds_tex_mix(k, ((uint64_t)ds_tex_norm_depth(d) << 32) | d->levels);
    k = ds_tex_mix(k, (uint32_t)d->pkg_block_h);
    for (unsigned i = 0; i < DS_TPF_SEEN_CAP; i++) {
        ds_tpf_seen *e = &g_tpf_seen[(k + i) & (DS_TPF_SEEN_CAP - 1)];
        if (!e->used) {
            e->used = 1; e->hash = hash; e->fmt = (uint32_t)d->format;
            e->w = d->width; e->h = d->height;
            e->depth = ds_tex_norm_depth(d); e->levels = d->levels;
            e->target = (uint32_t)d->target;
            e->pkg = (uint32_t)d->pkg_block_h;
            return 1;
        }
        if (e->hash == hash && e->fmt == (uint32_t)d->format &&
            e->w == d->width && e->h == d->height &&
            e->depth == ds_tex_norm_depth(d) && e->levels == d->levels &&
            e->target == (uint32_t)d->target &&
            e->pkg == (uint32_t)d->pkg_block_h)
            return 0;
    }
    return 1;   // table full (cannot happen at 10,992): treat as new
}

// ---- little/big-endian readers ------------------------------------------
static uint32_t ds_tpf_le32(const uint8_t *p) {
    uint32_t v; memcpy(&v, p, 4); return v;
}
static uint64_t ds_tpf_le64(const uint8_t *p) {
    uint64_t v; memcpy(&v, p, 8); return v;
}
static uint32_t ds_tpf_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

// DCX DFLT: header 0x4c, big-endian raw/compressed sizes at +0x1c,
// "DFLT" at +0x28, "DCA\0" at +0x44, zlib stream at +0x4c.
// COMPRESSION_ZLIB is raw deflate (RFC 1951), so the 2-byte zlib
// header and 4-byte Adler-32 trailer are stripped and validated.
static uint8_t *ds_tpf_undcx(const uint8_t *d, size_t len, size_t *out_len) {
    if (len < 0x4c + 6 || memcmp(d, "DCX\0", 4) ||
        memcmp(d + 0x28, "DFLT", 4) || memcmp(d + 0x44, "DCA\0", 4))
        return NULL;
    uint32_t raw = ds_tpf_be32(d + 0x1c), csz = ds_tpf_be32(d + 0x20);
    if (!raw || raw > DS_TPF_RAW_CAP || (uint64_t)0x4c + csz > len || csz < 6)
        return NULL;
    const uint8_t *z = d + 0x4c;
    if ((z[0] & 0x0f) != 8 || ((z[0] << 8) + z[1]) % 31 != 0) return NULL;
    uint8_t *out = malloc(raw);
    if (!out) return NULL;
    size_t got = compression_decode_buffer(out, raw, z + 2, csz - 6,
                                           NULL, COMPRESSION_ZLIB);
    if (got != raw) { free(out); return NULL; }
    *out_len = raw;
    return out;
}

// ---- one DFvN texture ----------------------------------------------------
static void ds_tpf_dfvn(const uint8_t *d, size_t len) {
    if (len < 512 + 60 || memcmp(d, "DFvN", 4)) {
        atomic_fetch_add(&g_tpf.dfvn_bad, 1); return;
    }
    uint32_t total = ds_tpf_le32(d + 0x34);
    nvn_texdesc desc; memset(&desc, 0, sizeof desc);
    desc.width = ds_tpf_le32(d + 0x40);
    desc.height = ds_tpf_le32(d + 0x44);
    desc.depth = ds_tpf_le32(d + 0x48);
    desc.target = (int)ds_tpf_le32(d + 0x4c);
    desc.format = (int)ds_tpf_le32(d + 0x50);
    desc.levels = ds_tpf_le32(d + 0x54);
    uint32_t layer_storage = ds_tpf_le32(d + 0x58);
    desc.pkg_block_h = d[0xa0] + 1;
    if ((uint64_t)512 + total + 60 != len || !total ||
        !desc.width || desc.width > 16384 ||
        !desc.height || desc.height > 16384 ||
        !desc.levels || desc.levels > 15) {
        atomic_fetch_add(&g_tpf.dfvn_bad, 1); return;
    }
    if (desc.target == 8) desc.depth = 1;   // cubemap normalize
    nvn_texlayout lay; nvn_tex_layout(&desc, &lay);
    if (lay.size != total || lay.layer_size != layer_storage) {
        atomic_fetch_add(&g_tpf.layout_mismatch, 1);
        static _Atomic int noted;
        if (atomic_fetch_add(&noted, 1) < 4)
            MLOG("[ds-tex] tpf layout mismatch fmt=%#x %ux%ux%u l%u t%d pkg=%d "
                 "layout=%llu/%llu dfvn=%u/%u: skipped, encounter path owns it",
                 desc.format, desc.width, desc.height, desc.depth,
                 desc.levels, desc.target, desc.pkg_block_h,
                 (unsigned long long)lay.size,
                 (unsigned long long)lay.layer_size, total, layer_storage);
        return;
    }
    uint32_t pf = 0; int astc = 0, ubpp = 0, raw = 0;
    if (!ds_tex_eligible_desc(&desc, &pf, &astc, &ubpp, &raw)) {
        atomic_fetch_add(&g_tpf.ineligible, 1); return;
    }
    const uint8_t *storage = d + 512;
    uint64_t hash = ds_tex_hash(storage, total);
    if (!ds_tpf_seen_insert(&desc, hash)) {
        atomic_fetch_add(&g_tpf.dup, 1); return;
    }
    size_t payload_len = ds_tex_payload_len_desc(&desc, astc, ubpp);
    atomic_fetch_add(&g_tpf.unique, 1);
    atomic_fetch_add(&g_tpf.payload_bytes, payload_len);
    char path[1280];
    ds_tex_cache_path_desc(path, sizeof path, &desc, hash);
    if (ds_tex_cache_file_valid(path, &desc, hash, pf, payload_len)) {
        atomic_fetch_add(&g_tpf.skipped_valid, 1);
        atomic_fetch_add(&g_prepare_done, 1);
        return;
    }
    ds_tpf_job *j = malloc(sizeof *j + total);
    if (!j) {
        atomic_fetch_add(&g_tpf.failed, 1);
        atomic_fetch_add(&g_prepare_done, 1);
        return;
    }
    memset(j, 0, sizeof *j);
    j->d = desc; j->src_hash = hash; j->src_len = total;
    j->payload_len = payload_len; j->astc = astc; j->ubpp = ubpp;
    j->raw = raw; j->pf = pf;
    snprintf(j->path, sizeof j->path, "%s", path);
    memcpy(j->src, storage, total);
    ds_tpf_enqueue(j);
    uint64_t uniq = atomic_load(&g_tpf.unique);
    if (uniq % 1000 == 0)
        MLOG("[ds-tex] tpf progress unique=%llu transcoded=%llu skipped_valid=%llu "
             "failed=%llu payload=%.2fGB cache_files=%llu cache=%.2fGB",
             (unsigned long long)uniq,
             (unsigned long long)atomic_load(&g_tpf.transcoded),
             (unsigned long long)atomic_load(&g_tpf.skipped_valid),
             (unsigned long long)atomic_load(&g_tpf.failed),
             atomic_load(&g_tpf.payload_bytes) / 1073741824.0,
             (unsigned long long)atomic_load(&g_ds_cache_files),
             atomic_load(&g_ds_cache_bytes) / 1073741824.0);
}

static void ds_tpf_handle(const uint8_t *d, size_t len, int depth);

static void ds_tpf_parse_tpf(const uint8_t *d, size_t len) {
    if (len < 16 || memcmp(d, "TPF\0", 4)) return;
    int32_t cnt = (int32_t)ds_tpf_le32(d + 8);
    if (cnt < 0 || cnt > 10000 || 16 + (size_t)cnt * 20 > len) {
        atomic_fetch_add(&g_tpf.dfvn_bad, 1); return;
    }
    atomic_fetch_add(&g_tpf.tpf, 1);
    atomic_fetch_add(&g_tpf.tpf_textures, (uint64_t)cnt);
    for (int32_t i = 0; i < cnt; i++) {
        const uint8_t *e = d + 16 + (size_t)i * 20;
        int32_t off = (int32_t)ds_tpf_le32(e);
        int32_t size = (int32_t)ds_tpf_le32(e + 4);
        if (off < 0 || size <= 0 || (uint64_t)off + (uint64_t)size > len) {
            atomic_fetch_add(&g_tpf.dfvn_bad, 1); continue;
        }
        const uint8_t *t = d + off;
        if (size >= 4 && !memcmp(t, "DDS ", 4)) {
            atomic_fetch_add(&g_tpf.dds_skip, 1); continue;
        }
        ds_tpf_dfvn(t, (size_t)size);
    }
}

static void ds_tpf_parse_bnd3(const uint8_t *d, size_t len, int depth) {
    if (len < 0x20) return;
    uint8_t fmtb = d[12];
    int32_t cnt = (int32_t)ds_tpf_le32(d + 0x10);
    size_t esz = (fmtb & 0x04) ? 28 : 24;   // 0x7c/0x5c: 28, 0x78: 24
    if (cnt < 0 || cnt > 100000 || 0x20 + (size_t)cnt * esz > len) return;
    atomic_fetch_add(&g_tpf.bnd3, 1);
    for (int32_t i = 0; i < cnt; i++) {
        const uint8_t *e = d + 0x20 + (size_t)i * esz;
        int32_t size = (int32_t)ds_tpf_le32(e + 4);
        uint64_t off = ds_tpf_le64(e + 8);
        atomic_fetch_add(&g_tpf.bnd3_members, 1);
        if (size < 0 || off > len || (uint64_t)size > len - off) continue;
        ds_tpf_handle(d + off, (size_t)size, depth + 1);
    }
}

static void ds_tpf_parse_bdf3(const uint8_t *d, size_t len, int depth) {
    atomic_fetch_add(&g_tpf.bdf3, 1);
    size_t pos = 16;
    while (pos + 4 <= len) {
        const uint8_t *hit = NULL;
        for (size_t i = pos; i + 4 <= len; i++)
            if (!memcmp(d + i, "DCX\0", 4)) { hit = d + i; break; }
        if (!hit) break;
        size_t p = (size_t)(hit - d);
        int strict = p + 0x4c <= len &&
                     !memcmp(d + p + 0x28, "DFLT", 4) &&
                     !memcmp(d + p + 0x44, "DCA\0", 4);
        if (strict) {
            uint32_t csz = ds_tpf_be32(d + p + 0x20);
            if ((uint64_t)0x4c + csz <= len - p) {
                atomic_fetch_add(&g_tpf.bdf3_dcx, 1);
                size_t raw_len = 0;
                uint8_t *raw = ds_tpf_undcx(d + p, 0x4c + csz, &raw_len);
                if (raw) {
                    atomic_fetch_add(&g_tpf.raw_bytes, raw_len);
                    ds_tpf_handle(raw, raw_len, depth + 1);
                    free(raw);
                } else atomic_fetch_add(&g_tpf.dcx_fail, 1);
                pos = p + 0x4c + csz;
                continue;
            }
        }
        pos = p + 4;
    }
}

static void ds_tpf_handle(const uint8_t *d, size_t len, int depth) {
    if (len < 4 || depth > 5) return;
    if (!memcmp(d, "DCX\0", 4)) {
        size_t raw_len = 0;
        uint8_t *raw = ds_tpf_undcx(d, len, &raw_len);
        if (!raw) { atomic_fetch_add(&g_tpf.dcx_fail, 1); return; }
        atomic_fetch_add(&g_tpf.raw_bytes, raw_len);
        ds_tpf_handle(raw, raw_len, depth + 1);
        free(raw);
    } else if (!memcmp(d, "BND3", 4)) ds_tpf_parse_bnd3(d, len, depth);
    else if (!memcmp(d, "BHF3", 4)) atomic_fetch_add(&g_tpf.bhf3, 1);
    else if (!memcmp(d, "BDF3", 4)) ds_tpf_parse_bdf3(d, len, depth);
    else if (!memcmp(d, "TPF\0", 4)) ds_tpf_parse_tpf(d, len);
    else if (!memcmp(d, "DFvN", 4)) {
        atomic_fetch_add(&g_tpf.top_dfvn, 1);
        ds_tpf_dfvn(d, len);
    } else if (!memcmp(d, "DDS ", 4)) atomic_fetch_add(&g_tpf.dds_skip, 1);
}

// ---- romfs / dvdbnd location ---------------------------------------------
static int ds_tpf_find_file(romfs_img *m, const char *name,
                            uint64_t *off, uint64_t *size) {
    size_t want = strlen(name);
    for (uint64_t i = 0; i < m->n; i++) {
        const img_ent *e = &m->e[i];
        if (e->type == 1 && e->nlen == want &&
            !memcmp(m->names + e->name, name, want)) {
            *off = e->a; *size = e->b; return 1;
        }
    }
    return 0;
}
static uint8_t *ds_tpf_read_at(int fd, uint64_t off, uint64_t size) {
    if (!size || size > DS_TPF_RAW_CAP) return NULL;
    uint8_t *buf = malloc((size_t)size);
    if (!buf) return NULL;
    if (!romfs_image_read(fd, buf, (size_t)size, (off_t)off)) {
        free(buf); return NULL;
    }
    return buf;
}
static void ds_tpf_scan_archive(romfs_img *m, int arc) {
    char bdt_name[32], bhd_name[32];
    snprintf(bdt_name, sizeof bdt_name, "dvdbnd%d.bdt", arc);
    snprintf(bhd_name, sizeof bhd_name, "dvdbnd%d.bhd5", arc);
    uint64_t bdt_off, bdt_size, bhd_off, bhd_size;
    if (!ds_tpf_find_file(m, bdt_name, &bdt_off, &bdt_size) ||
        !ds_tpf_find_file(m, bhd_name, &bhd_off, &bhd_size)) {
        MLOG("[RED] [ds-tex] tpf: %s/%s not in romfs image, archive skipped",
             bdt_name, bhd_name);
        return;
    }
    uint8_t *bhd = ds_tpf_read_at(m->fd, bhd_off, bhd_size);
    if (!bhd || bhd_size < 0x20 || memcmp(bhd, "BHD5", 4)) {
        MLOG("[RED] [ds-tex] tpf: %s unreadable/not BHD5, archive skipped",
             bhd_name);
        free(bhd); return;
    }
    uint32_t buckets = ds_tpf_le32(bhd + 0x10);
    uint64_t table = ds_tpf_le64(bhd + 0x18);
    uint64_t entries = 0;
    for (uint32_t b = 0; b < buckets; b++) {
        if (table + (uint64_t)b * 16 + 16 > bhd_size) break;
        uint32_t cnt = ds_tpf_le32(bhd + table + (uint64_t)b * 16);
        uint64_t at = ds_tpf_le64(bhd + table + (uint64_t)b * 16 + 8);
        for (uint32_t i = 0; i < cnt; i++) {
            uint64_t eoff = at + (uint64_t)i * 16;
            if (eoff + 16 > bhd_size) break;
            uint32_t size = ds_tpf_le32(bhd + eoff + 4);
            uint64_t off = ds_tpf_le64(bhd + eoff + 8);
            entries++;
            atomic_fetch_add(&g_tpf.top_entries, 1);
            atomic_fetch_add(&g_tpf.stored_bytes, size);
            if (off > bdt_size || (uint64_t)size > bdt_size - off) {
                atomic_fetch_add(&g_tpf.dcx_fail, 1); continue;
            }
            uint8_t *stored = ds_tpf_read_at(m->fd, bdt_off + off, size);
            if (!stored) { atomic_fetch_add(&g_tpf.dcx_fail, 1); continue; }
            if (size >= 4 && !memcmp(stored, "DCX\0", 4))
                atomic_fetch_add(&g_tpf.top_dcx, 1);
            else atomic_fetch_add(&g_tpf.top_raw, 1);
            ds_tpf_handle(stored, size, 0);
            free(stored);
        }
    }
    MLOG("[ds-tex] tpf archive dvdbnd%d entries=%llu bdt=%.1fMB",
         arc, (unsigned long long)entries, bdt_size / 1048576.0);
    free(bhd);
}

// ---- manifest -------------------------------------------------------------
static void ds_tpf_manifest_path(char *out, size_t cap) {
    // Documents/dm_tpf_manifest.tsv: cache dir is Documents/dm_tex_cache.
    snprintf(out, cap, "%s", g_ds_cache_dir);
    char *slash = strrchr(out, '/');
    if (slash) *slash = 0;
    strncat(out, "/dm_tpf_manifest.tsv", cap - strlen(out) - 1);
}
static int ds_tpf_manifest_read(uint64_t romfs_size, uint64_t index_hash,
                                uint64_t *unique, uint64_t *payload) {
    char path[1280]; ds_tpf_manifest_path(path, sizeof path);
    FILE *f = fopen(path, "r");
    if (!f) return 0;
    char line[256]; uint64_t size = 0, ih = 0, uniq = 0, pay = 0;
    int version = 0, complete = 0;
    while (fgets(line, sizeof line, f)) {
        char key[64]; unsigned long long v;
        if (sscanf(line, "%63[^\t]\t%llu", key, &v) != 2) continue;
        if (!strcmp(key, "version")) version = (int)v;
        else if (!strcmp(key, "romfs_size")) size = v;
        else if (!strcmp(key, "index_hash")) ih = v;
        else if (!strcmp(key, "unique")) uniq = v;
        else if (!strcmp(key, "payload_bytes")) pay = v;
        else if (!strcmp(key, "complete")) complete = (int)v;
    }
    fclose(f);
    if (version != (int)DS_TEX_CACHE_VERSION || !complete ||
        size != romfs_size || ih != index_hash || !uniq)
        return 0;
    *unique = uniq; *payload = pay;
    return 1;
}
static void ds_tpf_manifest_write(uint64_t romfs_size, uint64_t index_hash) {
    char path[1280], tmp[1344];
    ds_tpf_manifest_path(path, sizeof path);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "w");
    if (!f) return;
    fprintf(f, "version\t%u\nromfs_size\t%llu\nindex_hash\t%llu\n"
               "unique\t%llu\npayload_bytes\t%llu\ncomplete\t1\n",
            DS_TEX_CACHE_VERSION,
            (unsigned long long)romfs_size,
            (unsigned long long)index_hash,
            (unsigned long long)atomic_load(&g_tpf.unique),
            (unsigned long long)atomic_load(&g_tpf.payload_bytes));
    int ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    fclose(f);
    if (!ok || rename(tmp, path)) unlink(tmp);
}

// ---- entry point (dm_bake_run sequential phase) ---------------------------
static void dm_ds_tpf_bake(void) {
    const char *e = getenv("DM_DS_TPF_BAKE");
    if (e && !strcmp(e, "0")) {
        MLOG("[ds-tex] tpf bake off (DM_DS_TPF_BAKE=0): encounter-only cache");
        return;
    }
    if (!dm_ds_tex_on() || !dm_ds_tex_cache_on()) {
        MLOG("[ds-tex] tpf bake skipped: texture cache off");
        return;
    }
    if (!ds_tex_cache_init()) {
        MLOG("[RED] [ds-tex] tpf bake skipped: cache dir unavailable");
        return;
    }
    double t0 = ds_tex_now_ms();
    // Locate romfs.img: DM_ROMFS (set by main.m before the gate),
    // else beside the cache dir (Documents/romfs.img).
    char romfs_path[1280] = {0};
    const char *env_romfs = getenv("DM_ROMFS");
    if (env_romfs && *env_romfs)
        snprintf(romfs_path, sizeof romfs_path, "%s", env_romfs);
    else {
        snprintf(romfs_path, sizeof romfs_path, "%s", g_ds_cache_dir);
        char *slash = strrchr(romfs_path, '/');
        if (slash) *slash = 0;
        strncat(romfs_path, "/romfs.img", sizeof romfs_path - strlen(romfs_path) - 1);
    }
    romfs_img *img = romfs_image_open(romfs_path);
    if (!img) {
        MLOG("[RED] [ds-tex] tpf bake skipped: romfs image not openable at %s "
             "(encounter-only cache continues)", romfs_path);
        return;
    }
    struct stat st;
    uint64_t romfs_size = fstat(img->fd, &st) ? 0 : (uint64_t)st.st_size;
    uint64_t pool_end = 0;
    for (uint64_t i = 0; i < img->n; i++) {
        uint64_t end = (uint64_t)img->e[i].name + img->e[i].nlen;
        if (end > pool_end) pool_end = end;
    }
    uint64_t index_hash = ds_tex_mix(
        ds_tex_hash((const uint8_t *)img->e, img->n * sizeof(img_ent)),
        ds_tex_hash((const uint8_t *)img->names, pool_end));
    // Manifest fast path: same romfs identity and the cache still
    // holds the full set -> no scan at all this launch.
    uint64_t man_unique = 0, man_payload = 0;
    if (ds_tpf_manifest_read(romfs_size, index_hash, &man_unique, &man_payload) &&
        atomic_load(&g_ds_cache_files) >= man_unique) {
        atomic_fetch_add(&g_prepare_total, (uint32_t)man_unique);
        atomic_fetch_add(&g_prepare_done, (uint32_t)man_unique);
        atomic_fetch_add(&g_prepare_skipped, (uint32_t)man_unique);
        MLOG("[ds-tex] tpf bake manifest skip: romfs_size=%llu index=%016llx "
             "unique=%llu payload=%.2fGB cache_files=%llu cache=%.2fGB "
             "(whole-game textures already built, scan skipped) %.1fms",
             (unsigned long long)romfs_size,
             (unsigned long long)index_hash,
             (unsigned long long)man_unique, man_payload / 1073741824.0,
             (unsigned long long)atomic_load(&g_ds_cache_files),
             atomic_load(&g_ds_cache_bytes) / 1073741824.0,
             ds_tex_now_ms() - t0);
        atomic_store(&g_tpf.gate_complete, 1);
        atomic_store(&g_tpf.gate_unique, man_unique);
        atomic_store(&g_tpf.gate_built, 0);
        atomic_store(&g_tpf.gate_skipped, man_unique);
        atomic_store(&g_tpf.gate_failed, 0);
        atomic_store(&g_tpf.gate_ms, (uint64_t)(ds_tex_now_ms() - t0));
        romfs_image_close(img);
        return;
    }
    // Free-space preflight: remaining payload estimate + 1 GiB
    // reserve. Not enough room = logged encounter-only fallback,
    // never a half-written cache or a blocked boot.
    uint64_t cached = atomic_load(&g_ds_cache_bytes);
    uint64_t remaining = DS_TPF_EST_PAYLOAD > cached
                       ? DS_TPF_EST_PAYLOAD - cached : 0;
    struct statvfs sv;
    uint64_t free_bytes = statvfs(g_ds_cache_dir, &sv) ? UINT64_MAX
                        : (uint64_t)sv.f_bavail * (uint64_t)sv.f_frsize;
    if (free_bytes < remaining + (1ull << 30)) {
        MLOG("[RED] [ds-tex] tpf bake fallback encounter-only: free=%.2fGB "
             "remaining_payload_est=%.2fGB + 1GiB reserve does not fit",
             free_bytes / 1073741824.0, remaining / 1073741824.0);
        romfs_image_close(img);
        return;
    }
    MLOG("[ds-tex] tpf bake start romfs=%s size=%llu index=%016llx "
         "cache_files=%llu cache=%.2fGB free=%.2fGB est_unique=%d "
         "est_payload=%.2fGB workers=2 (kill-resumable, skip-valid)",
         romfs_path, (unsigned long long)romfs_size,
         (unsigned long long)index_hash,
         (unsigned long long)atomic_load(&g_ds_cache_files),
         cached / 1073741824.0, free_bytes / 1073741824.0,
         DS_TPF_EST_UNIQUE, DS_TPF_EST_PAYLOAD / 1073741824.0);
    atomic_fetch_add(&g_prepare_total, DS_TPF_EST_UNIQUE);
    // Hard-gate retry: census counters are per attempt, never cumulative
    // (a first-attempt failure must not poison a successful retry).
    atomic_store(&g_tpf.unique, 0); atomic_store(&g_tpf.dup, 0);
    atomic_store(&g_tpf.skipped_valid, 0); atomic_store(&g_tpf.transcoded, 0);
    atomic_store(&g_tpf.failed, 0); atomic_store(&g_tpf.gate_complete, 0);
    memset(g_tpf_seen, 0, sizeof g_tpf_seen);
    pthread_t workers[2];
    int started = 0;
    for (int i = 0; i < 2; i++)
        if (!pthread_create(&workers[i], NULL, ds_tpf_worker, NULL))
            started++;
    if (!started) {   // no workers: still scan-count, jobs would stall
        MLOG("[RED] [ds-tex] tpf bake: worker create failed, encounter-only");
        atomic_fetch_add(&g_prepare_total, (uint32_t)-DS_TPF_EST_UNIQUE);
        romfs_image_close(img);
        return;
    }
    double t_scan = ds_tex_now_ms();
    ds_tpf_scan_archive(img, 0);
    ds_tpf_scan_archive(img, 1);
    g_tpf.t_scan_ms = ds_tex_now_ms() - t_scan;
    pthread_mutex_lock(&g_tpf_mu);
    g_tpf_queue_closed = 1;
    pthread_cond_broadcast(&g_tpf_cv_work);
    pthread_mutex_unlock(&g_tpf_mu);
    for (int i = 0; i < started; i++) pthread_join(workers[i], NULL);
    romfs_image_close(img);
    // Correct the progress estimate to the exact unique count.
    int64_t delta = (int64_t)atomic_load(&g_tpf.unique) - DS_TPF_EST_UNIQUE;
    if (delta) atomic_fetch_add(&g_prepare_total, (uint32_t)delta);
    g_tpf.t_total_ms = ds_tex_now_ms() - t0;
    if (!atomic_load(&g_tpf.failed) && atomic_load(&g_tpf.unique))
        ds_tpf_manifest_write(romfs_size, index_hash);
    atomic_store(&g_tpf.gate_complete,
        !atomic_load(&g_tpf.failed) && atomic_load(&g_tpf.unique) > 0);
    atomic_store(&g_tpf.gate_unique, atomic_load(&g_tpf.unique));
    atomic_store(&g_tpf.gate_built, atomic_load(&g_tpf.transcoded));
    atomic_store(&g_tpf.gate_skipped, atomic_load(&g_tpf.skipped_valid));
    atomic_store(&g_tpf.gate_failed, atomic_load(&g_tpf.failed));
    atomic_store(&g_tpf.gate_ms, (uint64_t)g_tpf.t_total_ms);
    ds_tex_cache_scan_evict();
    MLOG("[ds-tex] tpf bake done top=%llu dcx=%llu raw=%llu dcx_fail=%llu "
         "bnd3=%llu members=%llu bdf3=%llu bdf3_dcx=%llu bhf3=%llu "
         "tpf=%llu tpf_textures=%llu top_dfvn=%llu dds_skip=%llu "
         "dfvn_bad=%llu layout_mismatch=%llu ineligible=%llu dup=%llu "
         "unique=%llu transcoded=%llu skipped_valid=%llu failed=%llu "
         "payload=%.2fGB stored=%.2fGB inflated=%.2fGB "
         "cache_files=%llu cache=%.2fGB scan=%.1fs total=%.1fs",
         (unsigned long long)atomic_load(&g_tpf.top_entries),
         (unsigned long long)atomic_load(&g_tpf.top_dcx),
         (unsigned long long)atomic_load(&g_tpf.top_raw),
         (unsigned long long)atomic_load(&g_tpf.dcx_fail),
         (unsigned long long)atomic_load(&g_tpf.bnd3),
         (unsigned long long)atomic_load(&g_tpf.bnd3_members),
         (unsigned long long)atomic_load(&g_tpf.bdf3),
         (unsigned long long)atomic_load(&g_tpf.bdf3_dcx),
         (unsigned long long)atomic_load(&g_tpf.bhf3),
         (unsigned long long)atomic_load(&g_tpf.tpf),
         (unsigned long long)atomic_load(&g_tpf.tpf_textures),
         (unsigned long long)atomic_load(&g_tpf.top_dfvn),
         (unsigned long long)atomic_load(&g_tpf.dds_skip),
         (unsigned long long)atomic_load(&g_tpf.dfvn_bad),
         (unsigned long long)atomic_load(&g_tpf.layout_mismatch),
         (unsigned long long)atomic_load(&g_tpf.ineligible),
         (unsigned long long)atomic_load(&g_tpf.dup),
         (unsigned long long)atomic_load(&g_tpf.unique),
         (unsigned long long)atomic_load(&g_tpf.transcoded),
         (unsigned long long)atomic_load(&g_tpf.skipped_valid),
         (unsigned long long)atomic_load(&g_tpf.failed),
         atomic_load(&g_tpf.payload_bytes) / 1073741824.0,
         atomic_load(&g_tpf.stored_bytes) / 1073741824.0,
         atomic_load(&g_tpf.raw_bytes) / 1073741824.0,
         (unsigned long long)atomic_load(&g_ds_cache_files),
         atomic_load(&g_ds_cache_bytes) / 1073741824.0,
         g_tpf.t_scan_ms / 1000.0, g_tpf.t_total_ms / 1000.0);
}
