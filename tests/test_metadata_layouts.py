"""Independent BSA name-table removal and BA2 record-layout construction.
Usage: test_metadata_layouts.py BUILD [WINE BSARCH STOCK7Z EVIDENCE]
The optional comparators test extraction, not game compatibility. No game assets.
"""

import collections
import hashlib
import json
from pathlib import Path
import struct as s
import subprocess
import sys
import tempfile
import zlib

ROOT = Path(__file__).resolve().parents[1]


def sha(data):
    return hashlib.sha256(data).hexdigest()


def u32(data, off):
    return s.unpack_from("<I", data, off)[0]


def u64(data, off):
    return s.unpack_from("<Q", data, off)[0]


def patch(data, fmt, off, value):
    out = bytearray(data)
    s.pack_into(fmt, out, off, value)
    return bytes(out)


def inv(path):
    return {p.relative_to(path).as_posix().lower(): p.read_bytes() for p in path.rglob("*") if p.is_file()}


def win(path):
    return "Z:" + str(path.resolve()).replace("/", "\\")


def strip_bsa_names(original, folders_present, files_present, physical=False):
    """Rebuild metadata using independent layout arithmetic, not the C++ parser."""
    ver, table, flags, nf, n, fl, nl, ff = s.unpack_from("<8I", original, 4)
    stride = 24 if ver == 105 else 16
    pos = table + stride * nf
    folder_blocks = []
    raw_offsets = []
    for i in range(nf):
        fh, cnt = s.unpack_from("<QI", original, table + i * stride)
        folder_name = original[pos : pos + 1 + original[pos]]
        pos += len(folder_name)
        records = original[pos : pos + 16 * cnt]
        pos += 16 * cnt
        folder_blocks.append((fh, folder_name, records))
    old_data = pos + nl
    names = original[pos:old_data] if files_present else b""
    out = bytearray(original[: table + stride * nf])
    offsets = []
    for i, (fh, folder_name, records) in enumerate(folder_blocks):
        s.pack_into(
            "<Q" if ver == 105 else "<I",
            out,
            table + i * stride + (16 if ver == 105 else 12),
            len(out) + (0 if physical else len(names)),
        )
        if folders_present:
            out.extend(folder_name)
        for j in range(0, len(records), 16):
            offsets.append(len(out))
            out.extend(records[j : j + 16])
    out.extend(names)
    delta = len(out) - old_data
    for p in offsets:
        s.pack_into("<I", out, p + 12, u32(out, p + 12) + delta)
    out.extend(original[old_data:])
    s.pack_into("<I", out, 12, (flags & ~3) | int(folders_present) | (int(files_present) << 1))
    s.pack_into("<II", out, 24, fl if folders_present else 0, len(names))
    return bytes(out), offsets


# Raw LZ4 last literal-only sequence (no external Python dependency).
def lz4_literal(payload):
    n = len(payload)
    head = bytearray([min(15, n) << 4])
    if n >= 15:
        left = n - 15
        while left >= 255:
            head.append(255)
            left -= 255
        head.append(left)
    return bytes(head) + payload


def encoded(version, payload, compressed):
    if not compressed:
        return payload
    return lz4_literal(payload) if version == 3 else zlib.compress(payload)


def head(ver, kind, count, names):
    b = s.pack("<4sI4sIQ", b"BTDX", ver, kind, count, names)
    if ver in (2, 3):
        b += s.pack("<Q", 1)
    if ver == 3:
        b += s.pack("<I", 3)
    return b


def name_table(names):
    return b"".join(s.pack("<H", len(x)) + x for x in names)


def gnrl(ver, placement="after", compressed=False):
    names = [b"misc\\one.dat", b"misc\\two.dat", b"misc\\empty.dat"]
    nt = name_table(names) if placement != "absent" else b""
    raw = b"GNRL payload\0" * 23
    packed = encoded(ver, raw, compressed)
    hlen = len(head(ver, b"GNRL", 3, 0))
    rend = hlen + 3 * 36
    payload = rend + (len(nt) if placement == "before" else 0)
    namepos = rend if placement == "before" else (payload + len(packed) if nt else 0)
    records = b""
    for i in range(3):
        records += s.pack(
            "<I4sIBBHQIII",
            100 + i,
            b"dat\0",
            55,
            0,
            1,
            16,
            payload if i < 2 else 0,
            len(packed) if compressed and i < 2 else 0,
            len(raw) if i < 2 else 0,
            0xBAADF00D,
        )
    expected = {name.decode().replace("\\", "/"): raw if i < 2 else b"" for i, name in enumerate(names)}
    if not nt:
        expected = {f"00000037/{100+i:08x}.dat": raw if i < 2 else b"" for i in range(3)}
    return (
        head(ver, b"GNRL", 3, namepos) + records + (nt + packed if placement == "before" else packed + nt),
        expected,
    )


def dx10(ver, count=6, placement="after", compressed=False, reverse=False, padding=False):
    mips = 6
    levels = []
    for i in range(mips):
        size = max(1, (max(1, 32 >> i) + 3) // 4) ** 2 * 8
        levels.append(bytes([i + 1]) * size)
    if padding:
        levels[-1] += b"padding"
    groups = [b"".join(levels[i : (i + 1 if i < count - 1 else mips)]) for i in range(count)]
    blobs = [encoded(ver, b, compressed) for b in groups]
    hlen = len(head(ver, b"DX10", 1, 0))
    rend = hlen + 24 + 24 * count
    nt = name_table([b"textures\\six.dds"]) if placement != "absent" else b""
    payload = rend + (len(nt) if placement == "before" else 0)
    raw = b""
    offsets = {}
    for i in (reversed(range(count)) if reverse else range(count)):
        offsets[i] = payload + len(raw)
        raw += blobs[i]
    namepos = rend if placement == "before" else (payload + len(raw) if nt else 0)
    rec = s.pack("<I4sIBBHHHBBBB", 123, b"dds\0", 456, 0, count, 24, 32, 32, mips, 71, 0, 8)
    for i in range(count):
        rec += s.pack(
            "<QIIHHI",
            offsets[i],
            len(blobs[i]) if compressed else 0,
            len(groups[i]),
            i,
            i if i < count - 1 else mips - 1,
            0xBAADF00D,
        )
    expected = {"textures/six.dds" if nt else "000001c8/0000007b.dds": b"".join(levels)}
    return head(ver, b"DX10", 1, namepos) + rec + (nt + raw if placement == "before" else raw + nt), expected


def dds_payload(b, canonical=True):
    # canonical: 7BSA's extraction, which writes BSArch's header (a legacy DXT1 header for BC1).
    assert b[:4] == b"DDS " and u32(b, 4) == 124
    assert (u32(b, 12), u32(b, 16), u32(b, 28)) == (32, 32, 6)
    if b[84:88] == b"DX10":
        assert not canonical and u32(b, 128) == 71
        return b[148:]
    assert b[84:88] == b"DXT1"
    return b[128:]


def main():
    build = Path(sys.argv[1]).resolve()
    tool = build / "sevenbsa_extract"
    ext = len(sys.argv) > 2
    if ext:
        wine, bs, stock, ev = map(lambda x: Path(x).resolve(), sys.argv[2:6])
        ev.mkdir(parents=True, exist_ok=True)
    rows = []

    def run(label, args, ok=True):
        r = subprocess.run([str(x) for x in args], capture_output=True, timeout=60)
        if ext:
            (ev / (label + ".log")).write_bytes(r.stdout + r.stderr)
        assert (r.returncode == 0) == ok, (label, r.returncode, r.stdout, r.stderr)
        return r

    def dump(arc):
        return json.loads(run(arc.stem + "-dump", [tool, "dump", arc]).stdout)

    def compare(row, arc, expected, texture=False, bsarch=False):
        ident = arc.stem
        out = arc.parent / (ident + "-native")
        run(ident + "-native", [tool, "extract", arc, out, 2, 64])
        actual = inv(out)
        if texture:
            actual = {k: dds_payload(b) for k, b in actual.items()}
        assert actual == expected, (ident, actual.keys(), expected.keys())
        row["members"] = {k: sha(v) for k, v in actual.items()}
        if ext:
            sout = arc.parent / (ident + "-stock")
            run(ident + "-stock-test", [wine, stock, "t", win(arc)])
            run(ident + "-stock", [wine, stock, "x", win(arc), "-o" + win(sout), "-y"])
            actual = inv(sout)
            if texture:
                actual = {k: dds_payload(b) for k, b in actual.items()}
            assert actual == expected, (ident, "stock", actual.keys(), expected.keys())
            row["stock_match"] = True
            if bsarch:
                bout = arc.parent / (ident + "-bsarch")
                bout.mkdir()
                r = run(ident + "-bsarch", [wine, bs, "unpack", win(arc), win(bout), "-mt:no"])
                actual = {k: dds_payload(b, False) for k, b in inv(bout).items()} if texture else inv(bout)
                assert actual == expected, (ident, "bsarch", actual.keys(), expected.keys(), r.stdout)
                row["bsarch_match"] = True
        rows.append(row)

    def reject(ident, data, extension):
        arc = t / (ident + extension)
        arc.write_bytes(data)
        out = t / (ident + "-reject")
        run(ident + "-open-reject", [tool, "info", arc], False)
        run(ident + "-extract-reject", [tool, "extract", arc, out], False)
        assert not out.exists()
        rows.append({"case": ident, "rejected": True, "archive_sha256": sha(data)})

    with tempfile.TemporaryDirectory(prefix="7bsa-metadata-") as tmp:
        t = Path(tmp)
        for fixture in sorted((ROOT / "tests/fixtures/bsa").glob("synthetic_v*.bsa")):
            b = fixture.read_bytes()
            ver = u32(b, 4)
            base = t / (str(ver) + "-original")
            run(str(ver) + "-base", [tool, "extract", fixture, base])
            reference = inv(base)
            old = dump(fixture)["entries"]
            for fd, fn in [(True, False), (False, True), (False, False)]:
                for physical in (False, True):
                    ident = f"bsa{ver}-dirs{int(fd)}-files{int(fn)}-physical{int(physical)}"
                    data, offsets = strip_bsa_names(b, fd, fn, physical)
                    arc = t / (ident + ".bsa")
                    arc.write_bytes(data)
                    meta = dump(arc)
                    assert meta["directory_names_present"] == fd and meta["file_names_present"] == fn
                    expected = {}
                    folder_index = -1
                    prev = None
                    for i, (before, after) in enumerate(zip(old, meta["entries"])):
                        path = before["path"].replace("\\", "/")
                        folder, _, name = path.rpartition("/")
                        if folder != prev:
                            folder_index += 1
                            prev = folder
                        if ver >= 104:
                            newpath = path
                            assert after["embedded_name_recovered"] and not after["synthetic_path"], (
                                ident,
                                after,
                            )
                        else:
                            newfolder = (
                                folder if fd else f'__bsa_folder_{before["folder_hash"]:016x}_{folder_index}'
                            )
                            newname = name if fn else f'__bsa_file_{before["file_hash"]:016x}_{i}'
                            newpath = f"{newfolder}/{newname}" if newfolder else newname
                            assert after["synthetic_path"] and not after["embedded_name_recovered"]
                        assert after["path"].replace("\\", "/") == newpath
                        expected[newpath] = reference[path]
                    compare(
                        {
                            "case": ident,
                            "archive_sha256": sha(data),
                            "recovered": sum(e["embedded_name_recovered"] for e in meta["entries"]),
                        },
                        arc,
                        expected,
                    )
            data, offsets = strip_bsa_names(b, False, False)
            reject(f"bsa{ver}-lying-directory-flag", patch(data, "<I", 12, u32(data, 12) | 1), ".bsa")
            reject(f"bsa{ver}-lying-file-flag", patch(data, "<I", 12, u32(data, 12) | 2), ".bsa")
            reject(f"bsa{ver}-short-dir-length", patch(data, "<I", 24, 1), ".bsa")
            reject(f"bsa{ver}-short-name-length", patch(data, "<I", 28, 1), ".bsa")
            if ver >= 104:
                # Invalid prefix and a wrong lookup hash must not supply a name.
                for suffix, bad in [
                    ("unsafe-prefix", patch(data, "<B", u32(data, offsets[0] + 12) + 1, ord(":"))),
                    ("wrong-hash", patch(data, "<Q", offsets[0], u64(data, offsets[0]) ^ 1)),
                ]:
                    arc = t / (f"bsa{ver}-{suffix}.bsa")
                    arc.write_bytes(bad)
                    meta = dump(arc)
                    assert (
                        meta["entries"][0]["synthetic_path"]
                        and not meta["entries"][0]["embedded_name_recovered"]
                    )
                    assert all(e["embedded_name_recovered"] for e in meta["entries"][1:])
                    expected = {
                        e["path"].replace("\\", "/"): reference[o["path"].replace("\\", "/")]
                        for e, o in zip(meta["entries"], old)
                    }
                    compare({"case": arc.stem, "archive_sha256": sha(bad), "recovered": 2}, arc, expected)
            else:
                # Equal file hashes in the same folder must not overwrite data.
                bad = patch(data, "<Q", offsets[1], u64(data, offsets[0]))
                arc = t / "bsa103-duplicate-hash.bsa"
                arc.write_bytes(bad)
                meta = dump(arc)
                assert len({e["path"] for e in meta["entries"]}) == 3
                expected = {
                    e["path"].replace("\\", "/"): reference[o["path"].replace("\\", "/")]
                    for e, o in zip(meta["entries"], old)
                }
                compare({"case": arc.stem, "archive_sha256": sha(bad), "recovered": 0}, arc, expected)
            # Never silently create game archives whose lookup names changed.
            arc = t / (f"bsa{ver}-omitted-management.bsa")
            arc.write_bytes(data)
            out = t / (arc.stem + "-result")
            r = run(
                arc.stem,
                [
                    sys.executable,
                    ROOT / "tools/archive_manage.py",
                    "--bin-dir",
                    build,
                    "--profile",
                    "fo4",
                    "--output",
                    out,
                    "--name",
                    "test.ba2",
                    arc,
                ],
                False,
            )
            assert b"omitted name tables" in r.stderr and not out.exists()
            rows.append({"case": arc.stem, "management_rejected": True})
        for ver in (1, 2, 3, 7, 8):
            for placement in ("after", "before", "absent"):
                for compressed in (False, True):
                    ident = f"gnrl{ver}-{placement}-compressed{int(compressed)}"
                    data, expected = gnrl(ver, placement, compressed)
                    arc = t / (ident + ".ba2")
                    arc.write_bytes(data)
                    compare({"case": ident, "archive_sha256": sha(data)}, arc, expected)
            for chunks, placement, compressed, reverse, padding in [
                (1, "after", False, False, False),
                (4, "after", True, False, False),
                (5, "after", False, False, False),
                (6, "after", True, False, False),
                (6, "before", False, True, False),
                (6, "absent", True, True, False),
                (6, "after", False, True, True),
            ]:
                ident = f"dx10v{ver}-c{chunks}-{placement}-z{int(compressed)}-r{int(reverse)}-p{int(padding)}"
                data, expected = dx10(ver, chunks, placement, compressed, reverse, padding)
                arc = t / (ident + ".ba2")
                arc.write_bytes(data)
                compare(
                    {"case": ident, "archive_sha256": sha(data)},
                    arc,
                    expected,
                    True,
                    bsarch=ver in (1, 2, 3) and chunks in (5, 6) and placement == "after" and not padding,
                )
            for texture in (False, True):
                data, _ = dx10(ver) if texture else gnrl(ver)
                tag = f'{"dx10" if texture else "gnrl"}{ver}'
                hlen = len(head(ver, b"DX10" if texture else b"GNRL", 1, 0))
                offset = hlen + (24 if texture else 16)
                names = u64(data, 16)
                payload = u64(data, offset)
                malformed = {
                    "name-header-overlap": patch(data, "<Q", 16, 8),
                    "name-record-overlap": patch(data, "<Q", 16, hlen + 24),
                    "payload-header-overlap": patch(data, "<Q", offset, 8),
                    "payload-record-overlap": patch(data, "<Q", offset, hlen),
                    "payload-name-overlap": patch(data, "<Q", offset, names),
                    "payload-past-end": patch(data, "<Q", offset, len(data)),
                    "payload-overflow": patch(data, "<Q", offset, 2**64 - 2),
                    "empty-name": patch(data, "<H", names, 0),
                    "nul-name": patch(data, "<B", names + 2, 0),
                    "truncated-name": data[:-1],
                    "count-bomb": patch(data, "<I", 12, 10_000_000),
                    "bad-chunk-size": patch(data, "<H", hlen + 14, 0),
                    "zero-chunks": patch(data, "<B", hlen + 13, 0),
                }
                # Put the end of the first payload one byte into the name table.
                malformed["payload-crosses-name-start"] = patch(
                    data, "<Q", offset, names - u32(data, offset + 12) + 1
                )
                if texture:
                    malformed.update(
                        {
                            "mip-gap": patch(data, "<H", offset + 24 + 16, 2),
                            "mip-overlap": patch(data, "<H", offset + 24 + 16, 0),
                            "mip-out-of-range": patch(data, "<H", offset + 18, 6),
                            "multi-chunk-cube": patch(data, "<B", hlen + 22, 1),
                            "too-many-chunks": patch(data, "<B", hlen + 13, 7),
                            "name-overlaps-later-chunk": patch(data, "<Q", 16, hlen + 24 + 24 * 5),
                        }
                    )
                for suffix, bad in malformed.items():
                    reject(tag + "-" + suffix, bad, ".ba2")
    if ext:
        (ev / "metadata-results.json").write_text(json.dumps(rows, indent=2) + "\n")
    counts = collections.Counter()
    for row in rows:
        if "members" in row:
            counts["accepted"] += 1
            counts["members"] += len(row["members"])
        if row.get("rejected"):
            counts["malformed_rejected"] += 1
        if row.get("management_rejected"):
            counts["management_rejected"] += 1
        if row.get("stock_match"):
            counts["stock_archives"] += 1
            counts["stock_members"] += len(row["members"])
        if row.get("bsarch_match"):
            counts["bsarch_archives"] += 1
            counts["bsarch_members"] += len(row["members"])
        counts["recovered_names"] += row.get("recovered", 0)
    print("PASS", json.dumps(counts, sort_keys=True), flush=True)


def write_fuzz_seeds(out):
    out.mkdir(parents=True, exist_ok=True)
    for fixture in sorted((ROOT / "tests/fixtures/bsa").glob("synthetic_v*.bsa")):
        data = fixture.read_bytes()
        ver = u32(data, 4)
        (out / f"bsa{ver}-omitted.bsa").write_bytes(strip_bsa_names(data, False, False)[0])
    for ver in (1, 2, 3, 7, 8):
        (out / f"gnrl{ver}-names-first.ba2").write_bytes(gnrl(ver, "before", True)[0])
        (out / f"dx10v{ver}-six-chunks.ba2").write_bytes(dx10(ver, 6, "after", True, True)[0])


if __name__ == "__main__":
    if len(sys.argv) == 3 and sys.argv[1] == "--seeds":
        write_fuzz_seeds(Path(sys.argv[2]))
    else:
        main()
