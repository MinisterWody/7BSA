#!/usr/bin/env python3
"""Exact memoization: collisions, duplicates, cache eviction and codec tuning."""

import hashlib, json, random, shutil, subprocess, sys, tempfile, zlib
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
O = Path(sys.argv[3]).resolve() if len(sys.argv) > 3 else None


def run(*a, ok=True):
    p = subprocess.run(list(map(str, a)), capture_output=True, timeout=120)
    assert (p.returncode == 0) == ok, (a, p.returncode, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def inventory(p):
    return {f.relative_to(p).as_posix().lower(): identity(f, False) for f in p.rglob("*") if f.is_file()}


with tempfile.TemporaryDirectory(prefix="b7-opt19-") as td:
    t = Path(td)
    d = t / "src" / "meshes"
    d.mkdir(parents=True)
    # Different equal-length compressible byte strings with identical CRC32.
    a = bytes.fromhex("4b2653f05c409cd527695cfd") + b"abc" * 1000
    b = bytes.fromhex("da9d4b1a9ad0251bf66a0b56") + b"abc" * 1000
    assert a != b and zlib.crc32(a) == zlib.crc32(b)
    rng = random.Random(1903)
    rows = []
    contents = [a, b, a, b, a, b]
    for i in range(160):
        n = [1, 7, 31, 255, 8191, 8192, 8193, 16384][i % 8]
        seed = rng.randbytes(17)
        contents.append((seed * ((n + 16) // 17))[:n] if i % 3 else rng.randbytes(n))
        if i % 5 == 0:
            contents.extend([a, a, b, b])
    for i, raw in enumerate(contents):
        (d / f"{i:05}.nif").write_bytes(raw)
    expected = inventory(d.parent)
    for kind, v in [("BSA", 103), ("BSA", 104), ("GNRL", 1), ("GNRL", 2), ("GNRL", 7), ("GNRL", 8)]:
        for share in ("yes", "no"):
            for force in ("", "-force"):
                hashes = []
                for th in (1, 4):
                    arc = t / ("a.bsa" if kind == "BSA" else "a.ba2")
                    out = t / "out"
                    args = [kind, v, "libdeflate" + force, share, th, 512, 2**31, "-", "-", d.parent, arc]
                    run(B / "sevenbsa_pack_backend", *args)
                    h = hashlib.sha256(arc.read_bytes()).hexdigest()
                    hashes.append(h)
                    run(B / "sevenbsa_extract", "extract", arc, out, th, 512)
                    assert inventory(out) == expected
                    shutil.rmtree(out)
                    size = arc.stat().st_size
                    arc.unlink()
                    if O:
                        run(O / "sevenbsa_pack_backend", *args)
                        assert hashlib.sha256(arc.read_bytes()).hexdigest() == h, (
                            kind,
                            v,
                            share,
                            force,
                            th,
                            "baseline bytes",
                        )
                        arc.unlink()
                    rows.append(
                        dict(
                            kind=kind,
                            version=v,
                            share=share,
                            force=bool(force),
                            threads=th,
                            bytes=size,
                            sha256=h,
                            members=len(expected),
                            baseline_identical=bool(O),
                        )
                    )
                assert hashes[0] == hashes[1]
    for level in (1, 6, 9, 10, 11, 12):
        arc = t / "tune.ba2"
        run(
            B / "sevenbsa_pack_backend",
            "GNRL",
            2,
            f"libdeflate:{level}:1",
            "yes",
            1,
            512,
            2**31,
            "-",
            "-",
            d.parent,
            arc,
        )
        out = t / "out"
        run(B / "sevenbsa_extract", "extract", arc, out, 1, 512)
        assert inventory(out) == expected
        shutil.rmtree(out)
        arc.unlink()
    for method in (
        "libdeflate:0",
        "libdeflate:13",
        "libdeflate:12:0",
        "libdeflate:12:257",
        "libdeflate:12:2:1",
    ):
        run(
            B / "sevenbsa_pack_backend",
            "GNRL",
            2,
            method,
            "yes",
            1,
            512,
            2**31,
            "-",
            "-",
            d.parent,
            t / "bad.ba2",
            ok=False,
        )
    out = t / "public.ba2"
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        d.parent,
        out,
        "-sf1",
        "-z:zlib",
        "--bin-dir",
        B,
        "--libdeflate-level",
        10,
        "--libdeflate-max-mib",
        1,
    )
    direct = t / "direct.ba2"
    run(
        B / "sevenbsa_pack_backend",
        "GNRL",
        2,
        "libdeflate:10:1",
        "yes",
        1,
        512,
        2**31,
        "-",
        "-",
        d.parent,
        direct,
    )
    assert direct.read_bytes() == out.read_bytes()
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        d.parent,
        t / "invalid.ba2",
        "-sf1",
        "-z:lz4",
        "--bin-dir",
        B,
        "--libdeflate-level",
        10,
        ok=False,
    )
    if E:
        E.mkdir(parents=True, exist_ok=True)
        (E / "cache-correctness.json").write_text(json.dumps(rows, indent=2))
    print(
        "PASS",
        len(rows),
        "archive configurations",
        len(expected),
        "members each; CRC collision and tuning checks",
    )
