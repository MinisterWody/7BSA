#!/usr/bin/env python3
"""Independent parser/extractor for the committed synthetic BSA corpus.

This intentionally does not import or call 7BSA code. It validates the
same archive bytes with Python struct/zlib/lz4 and compares extraction hashes to
manifest.json.
"""

from __future__ import annotations

import hashlib
import json
import struct
import sys
import zlib
from pathlib import Path

import lz4.frame

ROOT = Path(__file__).resolve().parent / "fixtures" / "bsa"


def u32(b, o):
    return struct.unpack_from("<I", b, o)[0]


def u64(b, o):
    return struct.unpack_from("<Q", b, o)[0]


def parse(path: Path):
    b = path.read_bytes()
    if b[:4] != b"BSA\0":
        raise ValueError("magic")
    version = u32(b, 4)
    if version not in (103, 104, 105):
        raise ValueError("version")
    folder_off = u32(b, 8)
    flags = u32(b, 12)
    folder_count = u32(b, 16)
    file_count = u32(b, 20)
    folder_name_total = u32(b, 24)
    file_name_total = u32(b, 28)
    recsz = 24 if version == 105 else 16
    folders = []
    p = folder_off
    for _ in range(folder_count):
        h = u64(b, p)
        n = u32(b, p + 8)
        off = u64(b, p + 16) if version == 105 else u32(b, p + 12)
        folders.append((h, n, off))
        p += recsz
    raws = []
    fseen = 0
    for fh, n, off in folders:
        if off - file_name_total != p:
            raise ValueError("folder offset")
        ln = b[p]
        p += 1
        raw = b[p : p + ln]
        p += ln
        fseen += ln
        if not raw or raw[-1] != 0:
            raise ValueError("folder nul")
        folder = raw[:-1].decode("latin1").lower().replace("/", "\\")
        for _ in range(n):
            file_hash, size_word, data_off = struct.unpack_from("<QII", b, p)
            p += 16
            raws.append((folder, fh, file_hash, size_word, data_off))
    if fseen != folder_name_total:
        raise ValueError("folder name total")
    names_end = p + file_name_total
    out = []
    for folder, fh, file_hash, size_word, data_off in raws:
        end = b.index(0, p, names_end)
        name = b[p:end].decode("latin1").lower()
        p = end + 1
        size = size_word & 0x3FFFFFFF
        toggle = bool(size_word & 0x40000000)
        compressed = bool(flags & 4) ^ toggle
        body = b[data_off : data_off + size]
        if len(body) != size:
            raise ValueError("payload bounds")
        if version >= 104 and flags & 0x100:
            nlen = body[0]
            body = body[1 + nlen :]
        if compressed:
            if len(body) < 4:
                raise ValueError("short compressed")
            usize = u32(body, 0)
            packed = body[4:]
            if not packed and usize == 0:
                data = b""
            elif version >= 105:
                data = lz4.frame.decompress(packed)
            else:
                data = zlib.decompress(packed)
            if len(data) != usize:
                raise ValueError("usize mismatch")
        else:
            data = body
        out.append(((folder + "\\" if folder else "") + name, data, compressed, toggle))
    if p != names_end:
        raise ValueError("name table length")
    if len(out) != file_count:
        raise ValueError("file count")
    return version, flags, out


def main():
    m = json.loads((ROOT / "manifest.json").read_text())
    failed = 0
    for case in m["cases"]:
        version, flags, files = parse(ROOT / case["archive"])
        got = {p: (d, c, t) for p, d, c, t in files}
        if version != case["version"]:
            print("FAIL version", case["archive"])
            failed += 1
        for f in case["files"]:
            if f["path"] not in got:
                print("FAIL missing", case["archive"], f["path"])
                failed += 1
                continue
            data, compressed, toggle = got[f["path"]]
            sha = hashlib.sha256(data).hexdigest()
            if (
                len(data) != f["size"]
                or sha != f["sha256"]
                or compressed != f["effective_compressed"]
                or toggle != f["compression_toggle"]
            ):
                print("FAIL", case["archive"], f["path"], len(data), sha, compressed, toggle)
                failed += 1
        print(f"[PASS] independent {case['archive']}: v{version}, {len(files)} files")
    if failed:
        raise SystemExit(1)
    print("Independent BSA corpus verification passed.")


if __name__ == "__main__":
    main()
