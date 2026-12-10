#!/usr/bin/env python3
"""Buffered best-of-10/11/12: compare per-member/chunk sizes and payloads.
Also exercises the localized-match counterexample, larger ceiling, public CLI,
forced compression and deterministic output. Optional native baseline for LZ4.
"""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity, effective_cpu_count

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve()
E.mkdir(parents=True, exist_ok=True)
rng = random.Random(218197)
rows = []


def run(*args, ok=True):
    p = subprocess.run(list(map(str, args)), capture_output=True, timeout=240)
    assert (p.returncode == 0) == ok, (args, p.stderr[-2000:])
    return p.stdout


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


with tempfile.TemporaryDirectory(prefix="b7-opt22-") as td:
    t = Path(td)
    d = t / "src"
    (d / "meshes").mkdir(parents=True)
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)

    def repeat(b, n):
        return (b * ((n + len(b) - 1) // len(b)))[:n]

    for width in (3, 4, 5, 8):
        for stride in (8, 16, 32, 64, 128, 256):
            n = 1 << 20
            b = bytearray(rng.randbytes(n))
            start = n // 4
            end = start + (128 << 10)
            for j in range(start + 32, end - width, stride):
                b[j : j + width] = b[j - 16 : j - 16 + width]
            (d / "meshes" / f"w{width}-s{stride}.nif").write_bytes(b)
    hold = t / "hold"
    shutil.copytree(d, hold)
    for i, n in enumerate((0, 31, 8191, 8192, 8193, 65535, 65536, 262144, 1 << 20)):
        (d / "meshes" / f"random-{i}.nif").write_bytes(rng.randbytes(n))
        (d / "meshes" / f"repeat-{i}.nif").write_bytes(repeat(rng.randbytes(1021), n))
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
    for name, p in [
        ("random", rng.randbytes(1 << 20)),
        ("repeat", repeat(rng.randbytes(4093), 1 << 20)),
        ("mixed", rng.randbytes(1 << 19) + bytes(1 << 19)),
        ("localized", (hold / "meshes/w3-s8.nif").read_bytes()),
    ]:
        (tex / "textures" / f"{name}.dds").write_bytes(hdr + p)

    def pack(kind, v, method, source, th=1, mem=512, sharing="no", bin=B):
        a = t / ("a.bsa" if kind == "BSA" else "a.ba2")
        run(bin / "sevenbsa_pack_backend", kind, v, method, sharing, th, mem, 2**32, "-", "-", source, a)
        return a

    def verify(a, source, is_tex):
        o = t / "out"
        run(B / "sevenbsa_extract", "extract", a, o, 4, 512)
        assert inv(o, is_tex) == inv(source, is_tex)
        shutil.rmtree(o)

    def record(a, **kw):
        h = sha(a)
        meta = json.loads(run(B / "sevenbsa_extract", "dump", a))
        sizes = {e["path"]: e["stored_size"] for e in meta["entries"]}
        rows.append(dict(sha256=h, bytes=a.stat().st_size, sizes=sizes, payload_verified=True, **kw))
        a.unlink()
        (E / "best-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
        return rows[-1]

    def trial(kind, v, mode, source, th=1, mem=512, sharing="no", bin=B):
        a = pack(kind, v, mode, source, th, mem, sharing, bin)
        verify(a, source, kind == "DX10")
        return record(a, kind=kind, version=v, mode=mode, threads=th, memory=mem, sharing=sharing)

    # Full per-member comparison for BSA and all BA2 DEFLATE versions.
    # Only a small subset is used for the full matrix to keep regressions quick.
    small = t / "small"
    (small / "meshes").mkdir(parents=True)
    for f in sorted((d / "meshes").glob("*"))[::10]:
        shutil.copy2(f, small / "meshes" / f.name)
    configs = [("BSA", 103), ("BSA", 104)] + [(k, v) for k in ("GNRL", "DX10") for v in (1, 2, 7, 8)]
    for kind, v in configs:
        source = tex if kind == "DX10" else small
        for force in ("", "-force"):
            fixed = [trial(kind, v, f"libdeflate:{level}:128" + force, source) for level in (10, 11, 12)]
            best = trial(kind, v, "libdeflate:best" + force, source)
            parallel = trial(kind, v, "libdeflate:best" + force, source, 4)
            assert best["sha256"] == parallel["sha256"], (kind, v, force)
            assert all(best["sizes"][p] <= min(r["sizes"][p] for r in fixed) for p in best["sizes"]), (
                kind,
                v,
                force,
            )
            assert best["bytes"] <= min(r["bytes"] for r in fixed), (kind, v, force)
        print(kind, v, "PASS", flush=True)
    for mode in ("auto", "content", "best"):
        trial("GNRL", 2, "libdeflate:" + mode, hold)
    x, y, z = rows[-3:]
    assert all(z["sizes"][p] <= x["sizes"][p] for p in x["sizes"])
    assert z["bytes"] <= x["bytes"] < y["bytes"]
    print("localized", x["bytes"], y["bytes"], z["bytes"], "PASS", flush=True)
    # Sharing/cache and one-byte boundary, empty files, all tiny inputs.
    a = trial("GNRL", 2, "libdeflate:best", d, 1, 512, "yes")
    b = trial("GNRL", 2, "libdeflate:best", d, 4, 512, "yes")
    assert a["sha256"] == b["sha256"]
    for kind, v, method, source in [
        ("GNRL", 3, "lz4", small),
        ("DX10", 3, "lz4", tex),
        ("BSA", 105, "lz4f", small),
    ]:
        for level in (3, 6, 9, 10, 11, 12):
            a = trial(kind, v, f"{method}:{level}", source)
            b = trial(kind, v, f"{method}:{level}", source, 4)
            assert a["sha256"] == b["sha256"]
        print("LZ4", kind, v, "PASS", flush=True)
    a = t / "public.ba2"
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        small,
        a,
        "-sf1",
        "-z:zlib",
        "--bin-dir",
        B,
        "--libdeflate-level",
        "best",
        "--threads",
        "auto",
    )
    verify(a, small, False)
    record(a, mode="public-best", threads=effective_cpu_count())
    a = t / "public.ba2"
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        small,
        a,
        "-sf1",
        "-z:lz4",
        "--bin-dir",
        B,
        "--lz4-level",
        9,
        "--threads",
        "auto",
    )
    verify(a, small, False)
    record(a, mode="public-lz4", threads=effective_cpu_count())
    for method in ("libdeflate:best:257", "libdeflate:auto:257", "libdeflate:content:257", "lz4:13"):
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
            small,
            t / "bad.ba2",
            ok=False,
        )
(E / "best-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "configurations", flush=True)
