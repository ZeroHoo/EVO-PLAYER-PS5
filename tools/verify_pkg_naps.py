#!/usr/bin/env python3
"""Deep PS5 hardware NAPS / Kraken / inner-PFS structural verifier for .pkg builds.

ps5-pkgkit's built-in `verify` command only checks outer FIH and CNT container
headers; it never parses `naps_pkg_layout.dat`, inner PFS inodes, or Kraken
bitstreams. This verifier validates all hardware NAPS & Oodle Kraken invariants
required by PS5 FW 13.60 (sceNaps + kstuff):

  1. NAPS 16-record group header rule: every record at idx % 16 == 0 has
     PositionBit (bit 18) == 1, no two PositionBit records are adjacent, and
     the end-of-mount sentinel never lands at idx % 16 == 0.
  2. Module storage & flags: eboot.bin and sce_module/*.prx carry FLAGS_MODULE
     (0x40), start on 64 KiB stored boundaries, and are stored uncompressed
     (raw) for kernel mmap; userland SysV .so assets (libevo_lsfg.so) carry
     FLAGS_BLOB (0x20), never FLAGS_MODULE.
  3. 4 KiB page-boundary rule: no 2-byte Huffman stream split straddles a 4 KiB
     page border (offset % 4096 == 4095).
  4. Oodle hardware/SIMD Kraken rules: every compressed half decodes cleanly,
     keeps >= 8 trailing literals (LiteralsAtEnd), starts no match in the last
     16 bytes (NoStartAtEnd), uses no uncompressed delta-literal array, avoids
     slot 0 on command 0 at offset 0, and saves >= 1/16 at the block level.
"""
from __future__ import annotations

import hashlib
import os
import struct
import subprocess
import sys
from pathlib import Path

BLOCK = 0x10000
HALF = 0x20000
UBLOCK = 0x40000
INODE_LEN = 0xA8
INODES_PER_BLOCK = 390
FLAGS_BLOB = 0x20
FLAGS_MODULE = 0x40


def _huff_split_rel(kraken_mod, body: bytes) -> int | None:
    rd = kraken_mod.BitReader(body, 0, len(body), False)
    if rd.get(1) != 0:
        return None
    if rd.get(1) == 1:
        forced = rd.get(2)
        skip = rd.get(1) == 1
        sym = 0
        while sym != 256:
            if skip:
                skip = False
            else:
                sym += kraken_mod._get_gamma(rd)
                if sym >= 256:
                    break
            run = kraken_mod._get_gamma(rd)
            for _ in range(run):
                bits = rd.bits & 0xFFFFFFFF
                lead = 32 - bits.bit_length() if bits else 32
                rd.get(lead + 1)
                rd.get(forced)
                sym += 1
        return rd.seam()
    total = rd.get(8)
    if total <= 1:
        return None
    bits = rd.get(3)
    for _ in range(total):
        rd.get(8)
        rd.get(bits)
    return rd.seam()


def find_pkgkit_site() -> str | None:
    root = Path(__file__).resolve().parent.parent
    venv_py = root / ".deps" / "ps5-pkgkit" / ".venv-linux" / "bin" / "python"
    if venv_py.is_file() and os.access(venv_py, os.X_OK):
        out = subprocess.check_output(
            [str(venv_py), "-c", "import pathlib, ps5_pkgkit; print(pathlib.Path(ps5_pkgkit.__file__).resolve().parent.parent)"],
            text=True,
        ).strip()
        return out
    return None


def verify_naps_and_kraken(pkg_path: Path) -> None:
    try:
        from ps5_pkgkit.format import kraken, kraken_image
    except ImportError:
        site = find_pkgkit_site()
        if site:
            sys.path.insert(0, site)
        from ps5_pkgkit.format import kraken, kraken_image

    data = pkg_path.read_bytes()
    if len(data) < 0x30000 or data[:4] != b"\x7fFIH":
        raise ValueError("not a finalized PS5 .pkg (missing FIH header)")

    fih = data[:BLOCK]
    outer_off, outer_sz = struct.unpack_from("<QQ", fih, 0x10)
    inner_blocks, = struct.unpack_from("<I", fih, 0x90)
    inner_size, naps_len = struct.unpack_from("<QQ", fih, 0xA0)
    naps_sha3 = fih[0xB0:0xD0]

    if outer_off != BLOCK or outer_off + outer_sz > len(data):
        raise ValueError(f"invalid outer image range ({outer_off:#x} + {outer_sz:#x})")

    inner_end = BLOCK + inner_blocks * BLOCK
    naps_blob = data[inner_end:inner_end + naps_len]
    if hashlib.sha3_256(naps_blob).digest() != naps_sha3:
        raise ValueError("naps_pkg_layout.dat SHA3-256 mismatch against FIH")

    inner_img = data[BLOCK:inner_end]

    # 1. Validate ProsperoNapsLayout 16-record group invariants
    first, second = struct.unpack_from("<QQ", naps_blob, 0)
    starts = (first & 0xFFFFFF) + 1
    patterns = (first >> 28) & 0xF
    units = (first >> 32) & 0xFFFFFF
    image_blocks = second & 0xFFFFFF
    records = ((second >> 24) & 0xFFFFFF) + 2

    if image_blocks != inner_blocks:
        raise ValueError(f"NAPS imageBlocks ({image_blocks}) != FIH inner_blocks ({inner_blocks})")

    starts_at = 16 + (image_blocks + patterns) * 8
    index_at = starts_at + starts * 6
    records_at = (index_at + ((units // 8) + 1) * 10 + 7) & ~7
    if records_at + records * 9 > len(naps_blob):
        raise ValueError("NAPS records overrun naps_pkg_layout.dat")

    def read_rec(num: int) -> int:
        return int.from_bytes(naps_blob[records_at + num * 9:records_at + (num + 1) * 9], "little")

    r0 = read_rec(0)
    rlast = read_rec(records - 1)
    if (r0 & 0x7FFFFFFFFFFF) != (1 << 18):
        raise ValueError(f"NAPS rec[0] invalid initial RunBase: {r0:#x}")
    if ((rlast >> 18) & 3) != 2:
        raise ValueError(f"NAPS rec[{records - 1}] invalid end-of-mount sentinel: {rlast:#x}")
    if (records - 1) % 16 == 0:
        raise ValueError(f"NAPS sentinel landed on 16-record group header rec[{records - 1}] (% 16 == 0)")

    prev_pos = False
    prospero_spans: list[tuple[int, int]] = []
    offset = 0
    for i in range(records - 1):
        bits = read_rec(i)
        nxt = read_rec(i + 1)
        is_pos = ((bits >> 18) & 1) != 0
        if i % 16 == 0 and not is_pos:
            raise ValueError(f"NAPS rec[{i}] (% 16 == 0) lacks PositionBit (bit 18): {bits:#x}")
        if is_pos and prev_pos:
            raise ValueError(f"NAPS consecutive PositionBit records at rec[{i - 1}] and rec[{i}]")
        prev_pos = is_pos
        if is_pos:
            offset = (((bits >> 19) & 0xFFFFFFE) << 15) | (nxt & 0xFFFF)
            continue
        packed_sz = (nxt - bits) & 0x3FFFF
        if packed_sz == 0:
            packed_sz = UBLOCK
        prospero_spans.append((offset, packed_sz))
        offset += packed_sz

    # Validate u2c lookup entries
    for g in range((units // 8) + 1):
        raw = naps_blob[index_at + g * 10:index_at + (g + 1) * 10]
        base = int.from_bytes(raw[:3], "little")
        for s in range(8):
            rec_idx = base if s == 0 else base + raw[2 + s]
            if rec_idx >= records:
                raise ValueError(f"NAPS u2c group {g} slot {s} -> record {rec_idx} >= {records}")

    described = kraken_image.describe(naps_blob)
    if len(described) != len(prospero_spans):
        raise ValueError(f"NAPS block count mismatch ({len(described)} vs {len(prospero_spans)})")
    for bi, (b, (poff, psz)) in enumerate(zip(described, prospero_spans)):
        if b.stored_at != poff or b.stored_len != psz:
            raise ValueError(f"NAPS block {bi} span mismatch: {b} vs ({poff:#x}, {psz:#x})")

    # 2. Decode metadata & validate module flags / alignment / raw storage
    fidx = [
        int.from_bytes(naps_blob[starts_at + i * 6:starts_at + i * 6 + 5], "little")
        for i in range(starts)
    ]
    meta_base = fidx[-2]
    if meta_base % BLOCK != 0:
        raise ValueError(f"inner metadata base {meta_base:#x} is not 64 KiB aligned")

    meta_buf = bytearray(inner_size - meta_base)
    first_meta_stored: int | None = None
    for b in described:
        dec = kraken_image.decode_described(inner_img, b)
        if len(dec) != b.length:
            raise ValueError(f"block at logical {b.logical:#x} decoded to {len(dec)} != {b.length}")
        if b.logical >= meta_base:
            if first_meta_stored is None:
                first_meta_stored = b.stored_at
            off = b.logical - meta_base
            meta_buf[off:off + len(dec)] = dec

    if first_meta_stored is None or first_meta_stored % BLOCK != 0:
        raise ValueError(f"stored metadata table start {first_meta_stored} is not 64 KiB aligned")

    inode_cnt, = struct.unpack_from("<q", meta_buf, 0x30)
    table_blk, = struct.unpack_from("<q", meta_buf, 0xD8)
    table_off = table_blk * BLOCK - meta_base

    inodes = []
    for idx in range(inode_cnt):
        at = table_off + (idx // INODES_PER_BLOCK) * BLOCK + (idx % INODES_PER_BLOCK) * INODE_LEN
        mode, _nlink, flags, sz = struct.unpack_from("<HHIQ", meta_buf, at)
        log_off, = struct.unpack_from("<Q", meta_buf, at + 0x60)
        inodes.append((idx, mode, flags, sz, log_off))

    # PS5 PFS dirent layout: <IIII (ino, type, namelen, entsize) = 16-byte header + name
    ino_paths = {4: ""}
    for idx, mode, _flags, sz, log_off in inodes:
        if idx >= 4 and (mode & 0x4000):
            dbytes = meta_buf[log_off - meta_base:log_off - meta_base + sz]
            pos = 0
            while pos + 16 <= len(dbytes):
                dino, _dtype, namelen, entsz = struct.unpack_from("<IIII", dbytes, pos)
                if entsz == 0:
                    break
                if dino != 0 and namelen > 0:
                    nm = dbytes[pos + 16:pos + 16 + namelen].decode("utf-8", "replace")
                    if nm not in (".", ".."):
                        parent = ino_paths.get(idx, "")
                        ino_paths[dino] = f"{parent}/{nm}" if parent else nm
                pos += entsz

    by_logical = {b.logical: b for b in described}
    module_ranges: list[tuple[int, int, str]] = []
    found_paths: dict[str, tuple[int, int, int]] = {}
    for idx, mode, flags, sz, log_off in inodes:
        if idx >= 4 and not (mode & 0x4000):
            path = ino_paths.get(idx, f"ino{idx}")
            found_paths[path] = (flags, sz, log_off)
            if path.endswith(".so"):
                if flags & FLAGS_MODULE:
                    raise ValueError(f"userland shared object {path} must not carry FLAGS_MODULE ({flags:#x})")
                if not (flags & FLAGS_BLOB):
                    raise ValueError(f"userland shared object {path} missing FLAGS_BLOB ({flags:#x})")
            if flags & FLAGS_MODULE:
                module_ranges.append((log_off, log_off + sz, path))
                first_blk = by_logical.get(log_off)
                if first_blk is None or first_blk.stored_at % BLOCK != 0:
                    raise ValueError(f"module {path} is not 64 KiB-aligned in pfs_image.dat")

    for req_mod in ("eboot.bin", "sce_module/libc.prx"):
        if req_mod not in found_paths or not (found_paths[req_mod][0] & FLAGS_MODULE):
            raise ValueError(f"required module {req_mod} missing or lacks FLAGS_MODULE")

    def in_module(logical: int) -> str | None:
        for s, e, nm in module_ranges:
            if s <= logical < e:
                return nm
        return None

    # 3. Validate every block's Kraken streams (4 KiB page straddles + Oodle SIMD invariants)
    for bi, b in enumerate(described):
        mod_owner = in_module(b.logical)
        if mod_owner is not None:
            if b.even_lz or b.odd_lz or b.stored_len != b.length:
                raise ValueError(f"module {mod_owner} block {bi} at {b.logical:#x} is compressed (must be raw)")

        if b.even_lz or b.odd_lz:
            even_log = min(b.length, HALF)
            odd_log = max(b.length - HALF, 0)
            odd_stored = b.stored_len - b.even_len
            extra = 5 + (3 if (b.even_lz or b.even_len == even_log) else 0)
            if odd_log > 0:
                extra += 3 if (b.odd_lz or odd_stored == odd_log) else 0
            if b.stored_len + extra > (b.length * 15) >> 4:
                raise ValueError(f"block {bi} violates 15/16 Kraken worthwhile threshold ({b.stored_len}+{extra} vs {b.length})")

        src_blk = inner_img[b.stored_at:b.stored_at + b.stored_len]
        even_log = min(b.length, HALF)
        odd_log = max(b.length - HALF, 0)
        halves = [(0, src_blk[:b.even_len], b.stored_at, 0, even_log, b.even_lz, bool(b.mode_bits & 1))]
        if odd_log > 0:
            halves.append((1, src_blk[b.even_len:], b.stored_at + b.even_len, HALF, odd_log, b.odd_lz, bool(b.mode_bits & 8)))

        for hi, src, sbase, at_blk, hlen, is_lz, is_delta in halves:
            if not is_lz:
                if len(src) < hlen:
                    hdr = 3 if src[0] >= 0x80 else 5
                    rel = _huff_split_rel(kraken, src[hdr:])
                    if rel is not None and (sbase + hdr + rel) % 4096 == 4095:
                        raise ValueError(f"block {bi} entropy half {hi} straddles 4 KiB page at {sbase + hdr + rel:#x}")
                continue
            p = 8 if at_blk == 0 else 0
            flag = src[p]
            p += 1
            excess = flag & 0x3F
            if excess > 0x1F:
                excess += src[p] * 0x20
                p += 1
            main_end = len(src) - excess
            arrs = []
            for arr_idx in range(4):
                if arr_idx == 2 and src[p] == 0x80:
                    p += 1
                first = src[p]
                kind = (first >> 4) & 7
                if kind == 0 and is_delta and arr_idx == 0:
                    raise ValueError(f"block {bi} half {hi} uses raw uncompressed delta-literal array")
                if kind == 2:
                    hdr = 3 if first >= 0x80 else 5
                    val = int.from_bytes(src[p + 1:p + 5], "big") if hdr == 5 else ((first << 16) | (src[p + 1] << 8) | src[p + 2])
                    ssz = (val & 0x3FFFF) if hdr == 5 else (val & 0x3FF)
                    body = src[p + hdr:p + hdr + ssz]
                    rel = _huff_split_rel(kraken, body)
                    if rel is not None and (sbase + p + hdr + rel) % 4096 == 4095:
                        raise ValueError(f"block {bi} half {hi} arr {arr_idx} straddles 4 KiB page at {sbase + p + hdr + rel:#x}")
                dec_arr, used = kraken.get_array(src, p, main_end, hlen)
                arrs.append(dec_arr)
                p += used

            _lits, cmds, _off_codes, rlens = arrs
            escapes = sum(1 for v in rlens if v == 255)
            ef = kraken.BitReader(src, main_end, len(src), False)
            eb = kraken.BitReader(src, main_end, len(src), True)
            evals = [ef.get_length() if i % 2 == 0 else eb.get_length() for i in range(escapes)]
            if escapes > 0 and ef.seam() != eb.seam():
                raise ValueError(f"block {bi} half {hi} escape bitstream seam mismatch")
            eiter = iter(evals)
            liter = iter(rlens)

            def lval(r: int) -> int:
                return 3 + (255 + next(eiter) if r == 255 else r)

            dst = 8 if at_blk == 0 else 0
            last_mstart = -1
            for ci, cmd in enumerate(cmds):
                lr = cmd & 3
                if lr == 3:
                    lr = lval(next(liter))
                if ci == 0 and lr == 0 and (cmd >> 6) == 0:
                    raise ValueError(f"block {bi} half {hi} command 0 uses slot 0 at half start")
                dst += lr
                last_mstart = dst
                code = (cmd >> 2) & 0xF
                ml = (14 + lval(next(liter))) if code == 15 else (code + 2)
                dst += ml
            if hlen - dst < 8:
                raise ValueError(f"block {bi} half {hi} has {hlen - dst} < 8 trailing literals (LiteralsAtEnd)")
            if last_mstart >= 0 and hlen - last_mstart < 16:
                raise ValueError(f"block {bi} half {hi} starts match {hlen - last_mstart} < 16 bytes from end (NoStartAtEnd)")

    print(
        f"  ok NAPS/Kraken hardware verification: {len(described)} blocks, "
        f"{records} NAPS records (sentinel@{records - 1}, %16={(records - 1) % 16}), "
        f"{len(module_ranges)} raw 64K-aligned modules, 0 page straddles"
    )


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <package.pkg>", file=sys.stderr)
        return 2
    pkg = Path(sys.argv[1])
    try:
        verify_naps_and_kraken(pkg)
    except Exception as exc:
        print(f"ERROR [verify_pkg_naps.py]: {pkg}: {exc}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
