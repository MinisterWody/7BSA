#!/usr/bin/env python3
"""Multichunk cubemaps, independent mip sizes, and masked archive decoding.
Optional: BUILD EVIDENCE WINE BSARCH STOCK7Z WIN_BIN for fresh cross-read.
"""

import json, struct as s, subprocess, sys, tempfile, zlib
from pathlib import Path
from test_metadata_layouts import head, encoded, name_table

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(sys.argv[1]).resolve()
EX = BIN / "sevenbsa_extract"
CLI = ROOT / "tools/sevenbsa.py"
EV = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
FRESH = len(sys.argv) > 5
if EV:
    EV.mkdir(parents=True, exist_ok=True)
if FRESH:
    WINE, BS, STOCK, WBIN = map(lambda x: Path(x).resolve(), sys.argv[3:7])
rows = []


def win(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


def run(label, args, ok=True):
    r = subprocess.run([str(x) for x in args], capture_output=True, timeout=60)
    if EV:
        (EV / (label + ".log")).write_bytes(r.stdout + r.stderr)
    assert (r.returncode == 0) == ok, (label, r.returncode, r.stdout[-1000:], r.stderr[-1000:])
    return r


def cube(ver, compressed, short=False):
    # Face-distinct data; BSArch concatenates logical chunks without face reordering.
    chunks = [b"".join(bytes([10 * f + m + 1]) * n for f in range(6)) for m, n in enumerate((32, 8, 8))]
    if short:
        chunks[0] = chunks[0][:-1]
        chunks[1] += b"!"
    name = b"textures\\cube.dds"
    h = head(ver, b"DX10", 1, 0)
    rec = s.pack("<I4sIBBHHHBBBB", 123, b"dds\0", 456, 0, 3, 24, 8, 8, 3, 71, 1, 8)
    off = len(h) + len(rec) + 72
    records = b""
    raw = b""
    for m, c in enumerate(chunks):
        packed = encoded(ver, c, compressed)
        records += s.pack(
            "<QIIHHI", off + len(raw), len(packed) if compressed else 0, len(c), m, m, 0xBAADF00D
        )
        raw += packed
    return head(ver, b"DX10", 1, off + len(raw)) + rec + records + raw + name_table([name]), b"".join(chunks)


def payload(path):
    b = path.read_bytes()
    assert b[:4] == b"DDS "
    return b[148 if b[84:88] == b"DX10" else 128 :]


with tempfile.TemporaryDirectory(prefix="b7-reader-") as td:
    t = Path(td)
    for ver in (1, 2, 3, 7, 8):
        for comp in (False, True):
            ident = f"cube-{ver}-{comp}"
            arc = t / (ident + ".ba2")
            data, expected = cube(ver, comp)
            arc.write_bytes(data)
            dest = t / (ident + "-native")
            run(ident + "-native", [EX, "extract", arc, dest, 2, 512])
            assert payload(dest / "textures/cube.dds") == expected
            row = {"case": ident, "native": True, "bytes": len(expected)}
            if FRESH:
                dest = t / (ident + "-stock")
                run(ident + "-stock", [WINE, STOCK, "x", win(arc), "-o" + win(dest), "-y"])
                assert payload(dest / "textures/cube.dds") == expected
                row["stock"] = True
                if ver in (1, 2, 3):
                    dest = t / (ident + "-bs")
                    dest.mkdir()
                    run(ident + "-bs", [WINE, BS, "unpack", win(arc), win(dest), "-mt:no"])
                    assert payload(dest / "textures/cube.dds") == expected
                    row["bsarch"] = True
            arc.write_bytes(cube(ver, comp, True)[0])
            run(ident + "-short", [EX, "test", arc], False)
            row["short_chunk_rejected"] = True
            rows.append(row)
    # Test selecting before decoding: valid header and names, corrupted unselected stream.
    h = head(1, b"GNRL", 2, 0)
    r = b""
    raw = b""
    names = [b"meshes\\keep.nif", b"meshes\\bad.nif"]
    expected = b"valid selected bytes" * 123
    for i, data in enumerate((expected, b"bad compressed bytes" * 123)):
        blob = zlib.compress(data)
        blob = blob if i == 0 else bytes([blob[0] ^ 255]) + blob[1:]
        r += s.pack(
            "<I4sIBBHQIII",
            100 + i,
            b"nif\0",
            55,
            0,
            1,
            16,
            len(h) + 72 + len(raw),
            len(blob),
            len(data),
            0xBAADF00D,
        )
        raw += blob
    arc = t / "masked.ba2"
    arc.write_bytes(head(1, b"GNRL", 2, len(h) + 72 + len(raw)) + r + raw + name_table(names))
    run("all-corrupt", [EX, "test", arc], False)
    selection = t / "selection.txt"
    selection.write_text("meshes/keep.nif\n")
    dest = t / "native-selected"
    run("native-selected", [EX, "extract", arc, dest, 2, 512, "ascii", "--selection-file", selection])
    assert (dest / "meshes/keep.nif").read_bytes() == expected and len(list(dest.rglob("*.nif"))) == 1
    selection.write_text("meshes/missing.nif\n")
    run(
        "unknown-selected",
        [EX, "extract", arc, t / "missing", 2, 512, "ascii", "--selection-file", selection],
        False,
    )
    selection.write_text("")
    dest = t / "empty"
    run("empty-selected", [EX, "extract", arc, dest, 2, 512, "ascii", "--selection-file", selection])
    assert not list(dest.iterdir())
    out = t / "filtered.ba2"
    run("cli-selected", [sys.executable, CLI, "pack", arc, out, "-fo4", "-f:keep.nif", "--bin-dir", BIN])
    dest = t / "filtered"
    run("cli-selected-extract", [EX, "extract", out, dest])
    assert (dest / "meshes/keep.nif").read_bytes() == expected
    run(
        "cli-unselected-corrupt",
        [sys.executable, CLI, "pack", arc, t / "failed.ba2", "-fo4", "--bin-dir", BIN],
        False,
    )
    rows.append(
        {
            "case": "select-before-decode",
            "corrupt_unselected_skipped": True,
            "unknown_selection_rejected": True,
            "empty_selection": True,
            "unfiltered_corruption_rejected": True,
        }
    )
    if FRESH:
        selection.write_text("meshes/keep.nif\n")
        dest = t / "win-selected"
        run(
            "windows-selected",
            [
                WINE,
                WBIN / "sevenbsa_extract.exe",
                "extract",
                win(arc),
                win(dest),
                2,
                512,
                "ascii",
                "--selection-file",
                win(selection),
            ],
        )
        assert (dest / "meshes/keep.nif").read_bytes() == expected
        rows[-1]["windows_selection"] = True
    # Unicode output file path independent of member encoding and self exclusion.
    source = t / "data"
    (source / "meshes").mkdir(parents=True)
    (source / "meshes/a.nif").write_bytes(b"content")
    output = source / "档案.ba2"
    run("unicode-output", [sys.executable, CLI, "pack", source, output, "-fo4", "--bin-dir", BIN])
    run(
        "unicode-in-place-output",
        [sys.executable, CLI, "pack", source, output, "-fo4", "--replace", "--bin-dir", BIN],
    )
    dest = t / "unicode"
    run("unicode-output-extract", [EX, "extract", output, dest])
    assert (dest / "meshes/a.nif").read_bytes() == b"content"
    rows.append({"case": "unicode-output-and-self-exclusion", "passed": True})
if EV:
    (EV / "reader-results.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "reader/workflow cases")
