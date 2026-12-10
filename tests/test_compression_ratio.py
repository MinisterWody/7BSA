#!/usr/bin/env python3
"""Adaptive store, frame boundaries, deterministic output, independent decoding.
Usage: BUILD [EVIDENCE [WINE BSARCH STOCK7Z]]
"""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path
import lz4.frame

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
cross = len(sys.argv) > 5
if cross:
    WINE, BS, STOCK = map(lambda x: Path(x).resolve(), sys.argv[3:6])
ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from archive_manage import identity

rng = random.Random(1717)
rows = []


def run(*args, cwd=None):
    p = subprocess.run([str(x) for x in args], cwd=cwd, capture_output=True, timeout=180)
    assert p.returncode == 0, (args, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def dump(p):
    return json.loads(run(B / "sevenbsa_extract", "dump", p))["entries"]


with tempfile.TemporaryDirectory(prefix="b7-opt17-") as td:
    t = Path(td)
    data = t / "data"
    (data / "meshes").mkdir(parents=True)
    # Both sides of every independent-frame block boundary and the buffered ceiling.
    sizes = [
        1,
        3,
        7,
        65535,
        65536,
        65537,
        262143,
        262144,
        262145,
        1048575,
        1048576,
        1048577,
        4194303,
        4194304,
        4194305,
    ]
    for i, n in enumerate(sizes):
        seed = rng.randbytes(4093)
        (data / "meshes" / f"a{i:02}.nif").write_bytes((seed * ((n + 4092) // 4093))[:n])
        (data / "meshes" / f"r{i:02}.nif").write_bytes(rng.randbytes(n))
    (data / "meshes" / "empty.nif").write_bytes(b"")
    (data / "meshes" / "copy.nif").write_bytes((data / "meshes" / "r04.nif").read_bytes())
    expected = inv(data)
    # A texture with incompressible top mip and compressible remaining mip data.
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)
    f = next(
        x
        for x in sorted((ROOT / "tests/fixtures/dx10/source_primary").glob("*.dds"))
        if x.stat().st_size > 500000
    )
    b = f.read_bytes()
    off = 148 if b[84:88] == b"DX10" else 128
    # All-random and original fixtures; cover per-chunk storage decisions.
    (tex / "textures" / "random.dds").write_bytes(b[:off] + rng.randbytes(len(b) - off))
    (tex / "textures" / "original.dds").write_bytes(b)
    for kind, v, method, profile in [
        ("BSA", 103, "libdeflate", "tes4"),
        ("BSA", 104, "libdeflate", "tes5"),
        ("BSA", 105, "lz4f", "sse"),
        ("GNRL", 1, "libdeflate", "fo4"),
        ("GNRL", 2, "libdeflate", "sf1"),
        ("GNRL", 3, "lz4", "sf1"),
        ("GNRL", 7, "libdeflate", None),
        ("GNRL", 8, "libdeflate", None),
    ] + [
        (
            "DX10",
            v,
            "lz4" if v == 3 else "libdeflate",
            "fo4dds" if v == 1 else "sf1dds" if v in (2, 3) else None,
        )
        for v in (1, 2, 3, 7, 8)
    ]:
        src = tex if kind == "DX10" else data
        ex = inv(src, kind == "DX10")
        suffix = ".bsa" if kind == "BSA" else ".ba2"
        hashes = {}
        sizes_out = {}
        for force in (False, True):
            for th in (1, 4):
                a = t / ("test" + suffix)
                run(
                    B / "sevenbsa_pack_backend",
                    kind,
                    v,
                    method + ("-force" if force else ""),
                    "yes",
                    th,
                    512,
                    2**31,
                    "-",
                    "-",
                    src,
                    a,
                )
                h = sha(a)
                assert force not in hashes or hashes[force] == h, (kind, v, force, th)
                hashes[force] = h
                sizes_out[force] = a.stat().st_size
                dest = t / "out"
                run(B / "sevenbsa_extract", "extract", a, dest, th, 512)
                assert inv(dest, kind == "DX10") == ex
                shutil.rmtree(dest)
                entries = dump(a)
                stored = 0
                compressed = 0
                for e in entries:
                    cs = e.get("chunks", [e])
                    for c in cs:
                        comp = c.get("compressed", bool(c.get("packed_size_field")))
                        compressed += comp
                        stored += not comp
                        if force:
                            assert comp, (kind, v, e)
                        elif (
                            comp
                            and (kind != "BSA" or v != 105 or c["decoded_size"] <= 4194304)
                            and c["decoded_size"] > 0
                        ):
                            assert c.get("stored_size", c.get("packed_size_field")) < c["decoded_size"], (
                                kind,
                                v,
                                c,
                            )
                        if v == 105 and comp:
                            raw = a.read_bytes()[e["offset"] + 4 : e["offset"] + e["stored_size"]]
                            assert (
                                lz4.frame.decompress(raw) == (src / e["path"].replace("\\", "/")).read_bytes()
                            )
                            expected_bd = (
                                0x40
                                if e["decoded_size"] <= 65536
                                else (
                                    0x50
                                    if e["decoded_size"] <= 262144
                                    else 0x60 if e["decoded_size"] <= 1048576 else 0x70
                                )
                            )
                            assert raw[5] == expected_bd, (e, raw[:7])
                if not force:
                    assert stored and compressed, (kind, v, stored, compressed)
                row = dict(
                    kind=kind,
                    version=v,
                    force=force,
                    threads=th,
                    bytes=a.stat().st_size,
                    stored=stored,
                    compressed=compressed,
                    sha256=h,
                    payload_verified=True,
                )
                if cross and not force and th == 4:
                    dest = t / "stock"
                    run(WINE, STOCK, "x", wp(a), "-o" + wp(dest), "-mmt=4", "-y", "-bsp0", "-bb0")
                    assert inv(dest, kind == "DX10") == ex
                    shutil.rmtree(dest)
                    row["stock"] = True
                    if profile:
                        dest = t / "bs"
                        dest.mkdir()
                        run(WINE, BS, "unpack", wp(a), wp(dest), "-mt:no")
                        assert inv(dest, kind == "DX10") == ex
                        shutil.rmtree(dest)
                        row["bsarch"] = True
                rows.append(row)
                a.unlink()
        assert sizes_out[False] <= sizes_out[True], (kind, v, sizes_out)
        print(kind, v, sizes_out, "PASS", flush=True)
    # Confirm public CLI force option reaches native backend.
    for force in (False, True):
        a = t / "cli.bsa"
        run(
            sys.executable,
            ROOT / "tools/sevenbsa.py",
            "pack",
            data,
            a,
            "-sse",
            "-z",
            "--bin-dir",
            B,
            "--threads",
            "4",
            *(["--force-compression"] if force else []),
        )
        assert bool(next(e for e in dump(a) if e["path"].endswith("r04.nif"))["compressed"]) == force
        a.unlink()
if E:
    E.mkdir(parents=True, exist_ok=True)
    (E / "ratio-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "archive configurations and public CLI force option")
