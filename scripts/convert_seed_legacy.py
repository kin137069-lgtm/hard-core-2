#!/usr/bin/env python3
"""Convert the profile pso_manifest seed (modern pso_skey rows, Mac
captures) to legacy 448-byte rows the classic engine parses, so the
hard core 2 gate can stage real recorded pairs (789) instead of only
this device's recorded rows (236 pairs).

Layout (proven from dm/gfx/nvn/nvn_pso_skey.h vs legacy/nvn_pso_skey.h):
both share the first 440 bytes (vs/fs keys, stages, fz_desc, cfmt,
dfmt/sfmt, samples@144, blend, attr, stream, lmap@416, atest/logic
@432/436). Modern appends attr_hi/border/early fields (dropped);
legacy has topology@424 where modern has the fsfn pointer (zero in
rows) -- set triangle (3); fill variants cover point/line. Old
440-byte rows pad with zeros. Samples>1 rows are Mac MSAA captures:
handheld draws are samples=1, so they are dropped, not rewritten
(a rewritten key would claim a state never recorded).
Norm-dedupe mirrors pso_key_norm (blend/mask bits for absent
attachments, ds pairing) so the staged count is the unique count.
"""
import gzip
import struct
import sys
from pathlib import Path

def norm(b: bytearray) -> bytes:
    cfmt = struct.unpack_from("<8I", b, 104)
    dfmt, sfmt = struct.unpack_from("<2I", b, 136)
    if not dfmt and sfmt == 260:
        dfmt = 260
    if not sfmt and dfmt == 260:
        sfmt = 260
    struct.pack_into("<2I", b, 136, dfmt, sfmt)
    blend_en, chmask = struct.unpack_from("<2I", b, 148)
    for i in range(8):
        if not cfmt[i]:
            blend_en &= ~(1 << i)
            chmask &= ~(0xF << (4 * i))
        if not (blend_en >> i) & 1:
            b[164 + i * 8:172 + i * 8] = b"\0" * 8
    struct.pack_into("<2I", b, 148, blend_en, chmask)
    return bytes(b)

def convert(src: Path, dst: Path) -> dict:
    rows = gzip.open(src, "rt").read().splitlines()
    seen, out = set(), []
    stats = dict(rows=0, samples_dropped=0, bad=0, dup=0, kept=0, pairs=0)
    pairs = set()
    for line in rows:
        parts = line.split("\t")
        if len(parts) < 2 or parts[0] not in ("R", "T"):
            continue
        stats["rows"] += 1
        try:
            raw = bytes.fromhex(parts[1])
        except ValueError:
            stats["bad"] += 1
            continue
        if len(raw) < 440:
            raw = raw + b"\0" * (440 - len(raw))
        b = bytearray(raw[:440] + b"\0" * 8)
        samples = struct.unpack_from("<I", b, 144)[0]
        if samples > 1:
            stats["samples_dropped"] += 1
            continue
        if samples == 0:
            struct.pack_into("<I", b, 144, 1)
        b[424] = 3  # MTLPrimitiveTopologyClassTriangle
        key = norm(b)
        if key in seen:
            stats["dup"] += 1
            continue
        seen.add(key)
        pairs.add((key[:24].split(b"\0")[0], key[24:48].split(b"\0")[0]))
        out.append(f"{parts[0]}\t{key.hex()}")
        stats["kept"] += 1
    stats["pairs"] = len(pairs)
    dst.write_text(
        "# legacy-converted seed (scripts/convert_seed_legacy.py): "
        f"kept={stats['kept']} pairs={stats['pairs']} "
        f"samples_dropped={stats['samples_dropped']} dup={stats['dup']}\n"
        + "\n".join(out) + "\n")
    return stats

if __name__ == "__main__":
    print(convert(Path(sys.argv[1]), Path(sys.argv[2])))
