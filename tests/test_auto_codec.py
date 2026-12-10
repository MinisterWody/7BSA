#!/usr/bin/env python3
"""Ratio-safe LZ4 auto: independent fixed-level oracles and exact payloads."""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

B, E = map(lambda x: Path(x).resolve(), sys.argv[1:3])
E.mkdir(parents=True, exist_ok=True)
rng = random.Random(260337)
rows = []


def run(*args, ok=True):
    p = subprocess.run(list(map(str, args)), capture_output=True, timeout=240)
    assert (p.returncode == 0) == ok, (args, p.stderr[-2000:])
    return p.stdout


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


with tempfile.TemporaryDirectory(prefix="b7-opt26-auto-") as td:
    t = Path(td)
    d = t / "data"
    (d / "meshes").mkdir(parents=True)
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)
    for i, n in enumerate(
        (
            0,
            13,
            31,
            255,
            4093,
            4096,
            65535,
            65536,
            65537,
            262144,
            262145,
            1048576,
            1048577,
            4194304,
            4194305,
            8388631,
        )
    ):
        seed = rng.randbytes(64 if i % 2 else 4093)
        p = (seed * ((n + len(seed) - 1) // len(seed)))[:n]
        (d / "meshes" / f"repeat{i:02}.nif").write_bytes(p)
        if n <= 1048577:
            (d / "meshes" / f"random{i:02}.nif").write_bytes(rng.randbytes(n))
    # Force distinct block-level choices in a multi-block frame.
    n = 4 << 20
    seed = rng.randbytes(4093)
    p = (seed * ((n + 4092) // 4093))[:n]
    b = bytearray(rng.randbytes(n))
    for i in range(64, n - 24, 64):
        b[i : i + 12] = b[i - 32 : i - 20]
    (d / "meshes/mixed-frame.nif").write_bytes(p + b + bytes(19))
    (d / "meshes/duplicate.nif").write_bytes(p)
    fixture = next(
        f
        for f in sorted((R / "tests/fixtures/dx10/source_primary").glob("*.dds"))
        if f.read_bytes()[84:88] == b"DX10"
    )
    hdr = bytearray(fixture.read_bytes()[:148])
    struct.pack_into("<II", hdr, 12, 1024, 1024)
    struct.pack_into("<I", hdr, 20, 1 << 20)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<5I", hdr, 128, 98, 3, 0, 1, 0)
    struct.pack_into("<I", hdr, 112, 0)
    for name, data in [
        ("random", rng.randbytes(1 << 20)),
        ("repeat", p[: 1 << 20]),
        ("mixed", bytes(b[: 1 << 20])),
        ("zero", bytes(1 << 20)),
    ]:
        (tex / "textures" / f"{name}.dds").write_bytes(hdr + data)

    def trial(kind, v, method, source, th, mem, share):
        a = t / ("a.bsa" if kind == "BSA" else "a.ba2")
        run(B / "sevenbsa_pack_backend", kind, v, method, share, th, mem, 2**32, "-", "-", source, a)
        o = t / "out"
        run(B / "sevenbsa_extract", "extract", a, o, 4, 512)
        assert inv(o, kind == "DX10") == inv(source, kind == "DX10"), (kind, method)
        shutil.rmtree(o)
        meta = json.loads(run(B / "sevenbsa_extract", "dump", a))
        row = dict(
            kind=kind,
            version=v,
            method=method,
            threads=th,
            memory=mem,
            share=share,
            bytes=a.stat().st_size,
            sha256=sha(a),
            sizes={e["path"]: e["stored_size"] for e in meta["entries"]},
            verified=True,
        )
        rows.append(row)
        a.unlink()
        (E / "auto.json").write_text(json.dumps(rows, indent=2) + "\n")
        return row

    for kind, v, method, source in [("GNRL", 3, "lz4", d), ("DX10", 3, "lz4", tex), ("BSA", 105, "lz4f", d)]:
        for force in ("", "-force"):
            for share in ("no", "yes"):
                fixed = [
                    trial(kind, v, method + ":" + str(l) + force, source, 1, 512, share) for l in (9, 12)
                ]
                a = trial(kind, v, method + ":auto" + force, source, 1, 512, share)
                b = trial(kind, v, method + ":auto" + force, source, 4, 512, share)
                assert a["sha256"] == b["sha256"], (kind, force, share, "thread identity")
                assert a["bytes"] <= min(x["bytes"] for x in fixed), (
                    kind,
                    force,
                    share,
                    a["bytes"],
                    [x["bytes"] for x in fixed],
                )
                assert all(a["sizes"][p] <= min(x["sizes"][p] for x in fixed) for p in a["sizes"]), (
                    kind,
                    force,
                    share,
                    "member ratio",
                )
        print(kind, v, "PASS", flush=True)
    # Test public CLI and rejection of inappropriate auto property.
    a = t / "public.ba2"
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        tex,
        a,
        "-sf1dds",
        "-z:lz4",
        "--bin-dir",
        B,
        "--lz4-level",
        "auto",
        "--threads",
        "auto",
    )
    o = t / "public"
    run(B / "sevenbsa_extract", "extract", a, o, 4, 512)
    assert inv(o, True) == inv(tex, True)
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        d,
        t / "bad.ba2",
        "-fo4",
        "-z:zlib",
        "--bin-dir",
        B,
        "--lz4-level",
        "auto",
        ok=False,
    )
    print("PASS", len(rows), "archive configurations plus public CLI", flush=True)
