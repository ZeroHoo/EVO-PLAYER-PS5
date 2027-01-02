#!/usr/bin/env python3
"""Patch ps5-pkgkit 0.3.0 in its isolated venv for PS5 hardware NAPS/Kraken safety.

Why this exists:
1. NAPS 16-record group boundary bug (direct trigger in commit 96b1152):
   In PS5's naps_pkg_layout.dat, every 16th record (idx % 16 == 0) MUST be a
   RunBase/position record (bit 18 == 1), two position records may never be
   adjacent, and the table ends with [terminator RunBase, sentinel Block].
   ps5-pkgkit 0.3.0 implemented _needs_run() in naps.py (flat --stored path)
   but omitted MakeRoom in kraken_compress.py:layout(). Whenever total inner
   blocks % 15 == 14 (such as 494 blocks in 96b1152 after libevo_lsfg.so grew
   past 15 MiB), the terminator RunBase landed at rec[527] (527 % 16 == 15) and
   pushed the non-RunBase sentinel (bit 18 == 0) onto rec[528] (528 % 16 == 0),
   causing PS5 kernel sceNaps mount failure ("Can't start the game or app. The
   data is corrupted.") and kstuff/NAPS kernel hangs on FW 13.60.
2. Module classification & storage:
   - Unsigned userland SysV shared objects (e.g. assets/lsfg/libevo_lsfg.so,
     e_type == ET_DYN == 3) must keep FLAGS_BLOB (0x20), not kernel
     FLAGS_MODULE (0x40).
   - Real PS5 SELF modules (eboot.bin, sce_module/libc.prx) must be stored
     uncompressed (raw) and 64 KiB-aligned, with separate 64 KiB-aligned areas
     for modules, regular files, empty gap, and inner PFS metadata tables.
3. 4 KiB page-straddle guard (BytesInFront):
   Two-byte Huffman stream split fields must never straddle a 4 KiB page border
   (offset % 4096 == 4095); pad 1 zero byte before the block when needed.
4. Oodle hardware/SIMD Kraken rules:
   Enforce LiteralsAtEnd >= 8, NoStartAtEnd >= 16, slot != 0 on initial command
   at offset 0, no uncompressed delta-literal arrays, and the 15/16 block
   compression worthwhile threshold.
"""
from __future__ import annotations

import subprocess
import sys
from pathlib import Path

PATCH_MARKER = "# EVO_PS5_NAPS_KRAKEN_PATCH_V1"


def locate_pkgkit_dir(python_exe: str) -> Path:
    out = subprocess.check_output(
        [python_exe, "-c", "import pathlib, ps5_pkgkit; print(pathlib.Path(ps5_pkgkit.__file__).resolve().parent)"],
        text=True,
    ).strip()
    pkg_dir = Path(out)
    if not (pkg_dir / "build.py").is_file():
        raise RuntimeError(f"ps5_pkgkit directory not found at {pkg_dir}")
    return pkg_dir


def replace_exact(path: Path, old: str, new: str) -> None:
    text = path.read_text(encoding="utf-8")
    if old not in text:
        raise RuntimeError(f"expected target snippet not found in {path}")
    if text.count(old) != 1:
        raise RuntimeError(f"target snippet is not unique in {path}")
    path.write_text(text.replace(old, new, 1), encoding="utf-8", newline="\n")


def patch_build_py(build_py: Path) -> None:
    text = build_py.read_text(encoding="utf-8")
    if PATCH_MARKER in text:
        return
    old = """    magic = (c.SELF_PS5, c.SELF_PS4, c.SIGNED_SELF, c.RAW_ELF)
    built_plan.mark_modules(lambda path: read(path)[:4] in magic)"""
    new = f"""    {PATCH_MARKER}
    self_magic = (c.SELF_PS5, c.SELF_PS4, c.SIGNED_SELF)
    built_plan.mark_modules(
        lambda path: (head := read(path)[:0x12])[:4] in self_magic or fself.is_unsigned(head)
    )"""
    replace_exact(build_py, old, new)


def patch_kraken_py(kraken_py: Path) -> None:
    text = kraken_py.read_text(encoding="utf-8")
    if PATCH_MARKER in text:
        return

    # 1. Add Oodle end-of-half constants after SEED = 8
    replace_exact(
        kraken_py,
        "SEED = 8\n",
        f"SEED = 8\n{PATCH_MARKER}\nLITERALS_AT_END = 8\nNO_START_AT_END = 16\n",
    )

    # 2. Enforce NO_START_AT_END and LITERALS_AT_END in parse_lazy
    replace_exact(
        kraken_py,
        """    def longest(position: int) -> tuple[int, int]:
        \"\"\"Index pending positions and find the best match at this byte.\"\"\"
        nonlocal inserted
        while inserted < position:
            matcher.insert(buf, inserted)
            inserted += 1
        return matcher.best(buf, position, end)

    while at + 2 <= end:
        pick = _choose(buf, at, end, recent, longest(at))
        chosen_at = at
        if pick[0] > 0 and at + 3 <= end:
            following = _choose(buf, at + 1, end, recent, longest(at + 1))
            if following[0] > pick[0]:
                pick = following
                chosen_at = at + 1""",
        """    match_limit = end - LITERALS_AT_END
    start_limit = end - NO_START_AT_END

    def longest(position: int) -> tuple[int, int]:
        \"\"\"Index pending positions and find the best match at this byte.\"\"\"
        nonlocal inserted
        while inserted < position:
            matcher.insert(buf, inserted)
            inserted += 1
        return matcher.best(buf, position, match_limit)

    while at <= start_limit:
        pick = _choose(buf, at, match_limit, recent, longest(at))
        chosen_at = at
        if pick[0] > 0 and at + 1 <= start_limit:
            following = _choose(buf, at + 1, match_limit, recent, longest(at + 1))
            if following[0] > pick[0]:
                pick = following
                chosen_at = at + 1""",
    )

    # 3. Avoid slot 0 on command 0 when lit == 0 (all 3 recent slots hold 8 at start)
    replace_exact(
        kraken_py,
        """    p = start
    for command in commands:
        result.literals += buf[p:p + command.lit]
        result.delta_literals += bytes(
            (buf[q] - buf[q - recent[0]]) & 0xFF for q in range(p, p + command.lit))
        p += command.lit + command.length
        if command.lit < 3:
            literal_code = command.lit
        else:
            push_length(command.lit)
            literal_code = 3
        if command.dist in recent:
            kind = recent.index(command.dist)""",
        """    p = start
    for cmd_idx, command in enumerate(commands):
        result.literals += buf[p:p + command.lit]
        result.delta_literals += bytes(
            (buf[q] - buf[q - recent[0]]) & 0xFF for q in range(p, p + command.lit))
        p += command.lit + command.length
        if command.lit < 3:
            literal_code = command.lit
        else:
            push_length(command.lit)
            literal_code = 3
        if command.dist in recent:
            kind = recent.index(command.dist)
            if cmd_idx == 0 and command.lit == 0 and kind == 0:
                kind = 1""",
    )

    # 4. Enforce NO_START_AT_END and LITERALS_AT_END in all_candidates & parse_optimal
    replace_exact(
        kraken_py,
        """    skip_until = start
    for position in range(start, end):
        starts.append(len(all_found))
        if position >= skip_until:
            found.clear()
            matcher.candidates(buf, position, end, found)""",
        """    match_limit = end - LITERALS_AT_END
    start_limit = end - NO_START_AT_END
    skip_until = start
    for position in range(start, end):
        starts.append(len(all_found))
        if position >= skip_until and position <= start_limit:
            found.clear()
            matcher.candidates(buf, position, match_limit, found)""",
    )

    replace_exact(
        kraken_py,
        """        if p + 2 > end or p < skip_until:
            continue
        run = node.run

        def relax(length: int, distance: int, bits: float, recent: list[int]) -> None:
            \"\"\"Record a cheaper match for the target state.\"\"\"
            value = f32(node.cost + bits)
            target = nodes[i + length]
            if value < target.cost:
                nodes[i + length] = Node(value, length, distance, recent, 0)

        for kind, distance in enumerate(node.recent):
            if distance > p or distance in node.recent[:kind]:
                continue
            length = match_len(buf, p - distance, p, end)""",
        """        if p > end - NO_START_AT_END or p < skip_until:
            continue
        run = node.run
        match_limit = end - LITERALS_AT_END

        def relax(length: int, distance: int, bits: float, recent: list[int]) -> None:
            \"\"\"Record a cheaper match for the target state.\"\"\"
            value = f32(node.cost + bits)
            target = nodes[i + length]
            if value < target.cost:
                nodes[i + length] = Node(value, length, distance, recent, 0)

        for kind, distance in enumerate(node.recent):
            if distance > p or distance in node.recent[:kind]:
                continue
            length = match_len(buf, p - distance, p, match_limit)""",
    )

    # 5. Minimum half size 32 + delta literals only when Huffman-coded
    replace_exact(
        kraken_py,
        """    data_start = start + SEED if seed else start
    if end < data_start + 16:
        return None""",
        """    data_start = start + SEED if seed else start
    if end < data_start + 32:
        return None""",
    )

    replace_exact(
        kraken_py,
        """    raw_literals = bytearray()
    put_array(raw_literals, bytes(s.literals))
    sub_literals = bytearray()
    put_array(sub_literals, bytes(s.delta_literals))
    delta = len(sub_literals) < len(raw_literals)""",
        """    raw_literals = bytearray()
    put_array(raw_literals, bytes(s.literals))
    sub_literals = bytearray()
    put_array(sub_literals, bytes(s.delta_literals))
    sub_coded = len(sub_literals) > 0 and ((sub_literals[0] >> 4) & 7) != 0
    delta = sub_coded and (len(sub_literals) < len(raw_literals))""",
    )

    # 6. Enforce NO_START_AT_END and LITERALS_AT_END in parse_lazy_from_candidates
    replace_exact(
        kraken_py,
        """    while at + 2 <= end:
        pick = _choose(buf, at, end, recent, longest(at))
        chosen_at = at
        if pick[0] > 0 and at + 3 <= end:
            following = _choose(buf, at + 1, end, recent, longest(at + 1))""",
        """    match_limit = end - LITERALS_AT_END
    start_limit = end - NO_START_AT_END
    while at <= start_limit:
        pick = _choose(buf, at, match_limit, recent, longest(at))
        chosen_at = at
        if pick[0] > 0 and at + 1 <= start_limit:
            following = _choose(buf, at + 1, match_limit, recent, longest(at + 1))""",
    )

    # 7. Enforce 15/16 block compression worthwhile rule in encode_block_at
    replace_exact(
        kraken_py,
        """        encoded = encode_half(block, HALF, len(block), False, matcher, level)
        halves.append(_half_from(encoded, block[HALF:]))
    return halves""",
        """        encoded = encode_half(block, HALF, len(block), False, matcher, level)
        halves.append(_half_from(encoded, block[HALF:]))
    if any(h.is_lz for h in halves):
        stored_len = sum(len(h.data) for h in halves)
        extra = 5 + sum(3 for h in halves if h.kind in ("lz", "delta", "raw"))
        if stored_len + extra > (len(block) * 15) >> 4:
            return [Half("raw", block[at:at + HALF]) for at in range(0, len(block), HALF)]
    return halves""",
    )


def patch_kraken_compress_py(kc_py: Path) -> None:
    text = kc_py.read_text(encoding="utf-8")
    if PATCH_MARKER in text:
        return

    # 1. Propagate item.module into plan_blocks()
    replace_exact(
        kc_py,
        """                "path": item.path,
                "offset": offset,
                "keystone": item.generated and item.path == "sce_sys/keystone",
            })""",
        f"""                "path": item.path,
                "offset": offset,
                "keystone": item.generated and item.path == "sce_sys/keystone",
                "module": bool(item.module),
            }})  {PATCH_MARKER}""",
    )

    # 2. Store module blocks raw + helper to find 2-byte Huffman stream-split offsets
    helper_code = '''
def _huff_split_rel(body: bytes) -> int | None:
    """Return byte offset of the 2-byte stream-A split inside a type-2 Huffman body."""
    rd = kraken.BitReader(body, 0, len(body), False)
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
                sym += kraken._get_gamma(rd)
                if sym >= 256:
                    break
            run = kraken._get_gamma(rd)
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


def _block_split_offsets(halves: list[kraken.Half]) -> list[int]:
    """Return block-relative offsets of every 2-byte Huffman stream split."""
    splits: list[int] = []
    base = 0
    for hi, half in enumerate(halves):
        src = half.data
        if half.kind == "entropy":
            first = src[0]
            hdr = 3 if first >= 0x80 else 5
            rel = _huff_split_rel(src[hdr:])
            if rel is not None:
                splits.append(base + hdr + rel)
        elif half.is_lz:
            p = 8 if hi == 0 else 0
            flag = src[p]
            p += 1
            excess = flag & 0x3F
            if excess > 0x1F:
                excess += src[p] * 0x20
                p += 1
            for arr_idx in range(4):
                if arr_idx == 2 and src[p] == 0x80:
                    p += 1
                first = src[p]
                kind = (first >> 4) & 7
                if kind == 0:
                    if first >= 0x80:
                        sz = ((first << 8) | src[p + 1]) & 0xFFF
                        p += 2 + sz
                    else:
                        sz = (first << 16) | (src[p + 1] << 8) | src[p + 2]
                        p += 3 + sz
                elif kind == 2:
                    if first >= 0x80:
                        val = (first << 16) | (src[p + 1] << 8) | src[p + 2]
                        ssz = val & 0x3FF
                        hdr = 3
                    else:
                        val = int.from_bytes(src[p + 1:p + 5], "big")
                        ssz = val & 0x3FFFF
                        hdr = 5
                    rel = _huff_split_rel(src[p + hdr:p + hdr + ssz])
                    if rel is not None:
                        splits.append(base + p + hdr + rel)
                    p += hdr + ssz
        base += len(src)
    return splits


def _bytes_in_front(position: int, splits: list[int]) -> int:
    """Pad free byte(s) so no 2-byte Huffman split straddles a 4 KiB page boundary."""
    pad = 0
    while any((position + pad + at) % 4096 == 4095 for at in splits):
        pad += 1
    return pad


def _encode_checked_item(item: dict, data: bytes, level: str) -> list[kraken.Half]:
    eff_level = "stored" if item.get("module") else level
    return _encode_checked(data, eff_level, item["logical"])
'''

    replace_exact(
        kc_py,
        """def _encoded_blocks(blocks: Iterable[tuple[dict, bytes]], level: str,
                    jobs: int) -> Iterator[tuple[dict, bytes, list[kraken.Half]]]:""",
        helper_code + "\n\ndef _encoded_blocks(blocks: Iterable[tuple[dict, bytes]], level: str,\n                    jobs: int) -> Iterator[tuple[dict, bytes, list[kraken.Half]]]:",
    )

    replace_exact(
        kc_py,
        """    if jobs == 1:
        for item, data in blocks:
            yield item, data, _encode_checked(data, level, item["logical"])
        return

    # ProcessPoolExecutor supports at most 61 workers on Windows.
    workers = min(jobs, 61) if sys.platform == "win32" else jobs
    with ProcessPoolExecutor(max_workers=workers) as pool:
        pending = deque()
        for item, data in blocks:
            future = pool.submit(_encode_checked, data, level, item["logical"])""",
        """    if jobs == 1:
        for item, data in blocks:
            yield item, data, _encode_checked_item(item, data, level)
        return

    # ProcessPoolExecutor supports at most 61 workers on Windows.
    workers = min(jobs, 61) if sys.platform == "win32" else jobs
    with ProcessPoolExecutor(max_workers=workers) as pool:
        pending = deque()
        for item, data in blocks:
            future = pool.submit(_encode_checked_item, item, data, level)""",
    )

    # 3. 64 KiB area alignment + 4 KiB page-straddle padding in compress()
    replace_exact(
        kc_py,
        """    workers = min(jobs, max(1, len(todo)))
    for item, data, halves in _encoded_blocks(input_blocks(), level, workers):
        if item["owner"] == "file":
            afid = item["afid"]
            if open_afid != afid:
                if open_afid is not None:
                    file_hashes[open_afid] = hasher.digest()
                hasher = hashlib.sha3_256()
                open_afid = afid
                file_stored_at[afid] = cursor
            hasher.update(data[:item["real"]])
        stored_at = cursor""",
        """    workers = min(jobs, max(1, len(todo)))
    prev_area: tuple[str, bool] | None = None
    for item, data, halves in _encoded_blocks(input_blocks(), level, workers):
        area = (item["owner"], bool(item.get("module", False)))
        new_module = item["owner"] == "file" and area[1] and item["offset"] == 0
        if prev_area is not None and (area != prev_area or new_module):
            align_pad = (-cursor) % BLOCK
            if align_pad:
                image += bytes(align_pad)
                cursor += align_pad
        prev_area = area
        front_pad = _bytes_in_front(cursor, _block_split_offsets(halves))
        if front_pad:
            image += bytes(front_pad)
            cursor += front_pad
        if item["owner"] == "file":
            afid = item["afid"]
            if open_afid != afid:
                if open_afid is not None:
                    file_hashes[open_afid] = hasher.digest()
                hasher = hashlib.sha3_256()
                open_afid = afid
                file_stored_at[afid] = cursor
            hasher.update(data[:item["real"]])
        stored_at = cursor""",
    )

    # 4. MakeRoom in layout() so no RunBase (disjoint or terminator) ever sits at % 16 == 15
    replace_exact(
        kc_py,
        """    run_end = 1 << 66
    terminator = 2 << 66
    records: list[int] = [0]
    keys: list[int | None] = [0]
    block_index: list[tuple[int, int]] = []
    cursor = 0
    last_block: int | None = None
    for block in image.blocks:
        anchored = False
        if block.stored_at != cursor:
            if last_block is not None:
                records[last_block] |= run_end
            records.append(_anchor_record(block.stored_at))
            keys.append(block.stored_at >> 16)
            anchored = True
        if len(records) % 16 == 0 and not anchored:
            if last_block is not None:
                records[last_block] |= run_end
            records.append(_anchor_record(block.stored_at))
            keys.append(block.stored_at >> 16)
        block_index.append((block.logical, len(records)))
        last_block = len(records)
        records.append(_block_record(block))
        keys.append(block.logical)
        cursor = block.stored_at + block.stored_len
    if last_block is not None:
        records[last_block] |= run_end
    records.append((_anchor_record(cursor) & ~((1 << 26) - 1)) | terminator)""",
        """    has_pos = [False] * len(image.blocks)
    rec_count = 0
    cursor = 0

    def make_room(upto: int) -> None:
        nonlocal rec_count
        if rec_count % 16 != 15:
            return
        j = upto - 1
        while j >= 0 and has_pos[j]:
            j -= 1
        if j < 0:
            raise ValueError("cannot make room in NAPS 16-record group")
        has_pos[j] = True
        rec_count += 1

    for idx, block in enumerate(image.blocks):
        disjoint = (idx == 0) or (block.stored_at != cursor)
        if disjoint:
            make_room(idx)
        if disjoint or (rec_count % 16 == 0):
            has_pos[idx] = True
            rec_count += 1
        rec_count += 1
        cursor = block.stored_at + block.stored_len
    make_room(len(image.blocks))

    run_end = 1 << 66
    terminator = 2 << 66
    records: list[int] = []
    keys: list[int | None] = []
    block_index: list[tuple[int, int]] = []
    cursor = 0
    last_block: int | None = None
    for idx, block in enumerate(image.blocks):
        if has_pos[idx]:
            if idx == 0:
                records.append(0)
                keys.append(0)
            else:
                if last_block is not None:
                    records[last_block] |= run_end
                records.append(_anchor_record(block.stored_at))
                keys.append(block.stored_at >> 16)
        block_index.append((block.logical, len(records)))
        last_block = len(records)
        records.append(_block_record(block))
        keys.append(block.logical)
        cursor = block.stored_at + block.stored_len
    if last_block is not None:
        records[last_block] |= run_end
    records.append((_anchor_record(cursor) & ~((1 << 26) - 1)) | terminator)""",
    )


def main() -> int:
    if len(sys.argv) != 2:
        print(f"usage: {sys.argv[0]} <venv-python-or-pkgkit-dir>", file=sys.stderr)
        return 2
    arg = Path(sys.argv[1])
    if arg.is_dir() and (arg / "build.py").is_file():
        pkg_dir = arg
    else:
        pkg_dir = locate_pkgkit_dir(str(arg))

    patch_build_py(pkg_dir / "build.py")
    patch_kraken_py(pkg_dir / "format" / "kraken.py")
    patch_kraken_compress_py(pkg_dir / "format" / "kraken_compress.py")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
