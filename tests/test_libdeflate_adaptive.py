#!/usr/bin/env python3
"""Deterministic adaptive DEFLATE policy, boundary/force/format/workflow tests.
Usage: BUILD [EVIDENCE [WINE BSARCH STOCK7Z]]
"""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
cross = len(sys.argv) == 6
if cross:
    W, BS, STOCK = map(lambda x: Path(x).resolve(), sys.argv[3:6])


def run(*args, ok=True, cwd=None):
    p = subprocess.run(list(map(str, args)), cwd=cwd, capture_output=True, timeout=240)
    assert (p.returncode == 0) == ok, (args, p.returncode, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


rows = []
rng = random.Random(2001)
with tempfile.TemporaryDirectory(prefix="b7-opt20-") as td:
    t = Path(td)
    d = t / "src"
    (d / "meshes").mkdir(parents=True)

    def repeat(n):
        seed = rng.randbytes(4093)
        return (seed * ((n + 4092) // 4093))[:n]

    def pack(kind, v, method, mem=512, threads=1, source=d, arc=None):
        a = arc or t / ("a.bsa" if kind == "BSA" else "a.ba2")
        run(B / "sevenbsa_pack_backend", kind, v, method, "yes", threads, mem, 2**31, "-", "-", source, a)
        return a

    def verify(a, source=d, tex=False):
        out = t / "out"
        run(B / "sevenbsa_extract", "extract", a, out, 4, 512)
        assert inv(out, tex) == inv(source, tex)
        shutil.rmtree(out)

    def record(a, **kw):
        rows.append(dict(bytes=a.stat().st_size, sha256=sha(a), payload_verified=True, **kw))
        a.unlink()

    # Match explicit levels at both sides of each policy boundary. A 128 MiB+1
    # input falls back to streaming; explicit low ceiling provides reference bytes.
    for n, method in [
        (0, "libdeflate:12:64"),
        (8192, "libdeflate:12:64"),
        (8193, "libdeflate:10:64"),
        (32 << 20, "libdeflate:10:64"),
        ((32 << 20) + 1, "libdeflate:11:64"),
        (64 << 20, "libdeflate:11:64"),
        ((64 << 20) + 1, "libdeflate:11:128"),
        (128 << 20, "libdeflate:11:128"),
        ((128 << 20) + 1, "libdeflate:12:1"),
    ]:
        f = d / "meshes/a.nif"
        f.write_bytes(repeat(n))
        a = pack("GNRL", 2, "libdeflate:auto")
        verify(a)
        h = sha(a)
        record(a, case="size-boundary", size=n, reference=method)
        b = pack("GNRL", 2, method)
        assert sha(b) == h, (n, method)
        b.unlink()
    # Smaller explicit ceiling and reduced worker-memory budget force streaming.
    for method, mem in [("libdeflate:auto:1", 512), ("libdeflate:auto:64", 64)]:
        (d / "meshes/a.nif").write_bytes(repeat((2 << 20) + 1))
        a = pack("GNRL", 2, method, mem)
        verify(a)
        h = sha(a)
        record(a, case="budget-boundary", method=method, mem=mem)
        b = pack("GNRL", 2, "libdeflate:12:1")
        assert sha(b) == h
        b.unlink()
    # More than one member, stored vs compressed, format coverage and thread determinism.
    for f in (d / "meshes").iterdir():
        f.unlink()
    for i, n in enumerate([0, 31, 8191, 8192, 8193, 65536, 262144, 1 << 20]):
        (d / "meshes" / f"a{i}.nif").write_bytes(repeat(n))
        (d / "meshes" / f"r{i}.nif").write_bytes(rng.randbytes(n))
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)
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
    (tex / "textures/a.dds").write_bytes(hdr + repeat(1 << 20))
    (tex / "textures/r.dds").write_bytes(hdr + rng.randbytes(1 << 20))
    configs = (
        [("BSA", 103, "tes4"), ("BSA", 104, "tes5")]
        + [("GNRL", v, "fo4" if v == 1 else "sf1" if v == 2 else None) for v in (1, 2, 7, 8)]
        + [("DX10", v, "fo4dds" if v == 1 else "sf1dds" if v == 2 else None) for v in (1, 2, 7, 8)]
    )
    for kind, v, profile in configs:
        source = tex if kind == "DX10" else d
        hashes = {}
        for force in ("", "-force"):
            for th in (1, 4):
                a = pack(kind, v, "libdeflate:auto" + force, threads=th, source=source)
                verify(a, source, kind == "DX10")
                h = sha(a)
                assert hashes.setdefault(force, h) == h, (kind, v, force, th)
                meta = json.loads(run(B / "sevenbsa_extract", "dump", a))
                for e in meta["entries"]:
                    for c in e.get("chunks", [e]):
                        comp = c.get("compressed", bool(c.get("packed_size_field")))
                        if force:
                            assert comp, (kind, v, e)
                        elif "/r" in e["path"].replace("\\", "/"):
                            assert not comp, (kind, v, e)
                if cross and not force and th == 4 and profile:
                    o = t / "bs"
                    o.mkdir()
                    run(W, BS, "unpack", wp(a), wp(o), "-mt:no")
                    assert inv(o, kind == "DX10") == inv(source, kind == "DX10")
                    shutil.rmtree(o)
                    o = t / "stock"
                    run(W, STOCK, "x", wp(a), "-o" + wp(o), "-y", "-bsp0", "-bb0")
                    assert inv(o, kind == "DX10") == inv(source, kind == "DX10")
                    shutil.rmtree(o)
                    hfile = t / ("host.bsa" if kind == "BSA" else "host.ba2")
                    handler = f"BSA-v{v}" if kind == "BSA" else f"BA2-{kind}-v{v}"
                    run(
                        W,
                        STOCK,
                        "a",
                        "-t" + handler,
                        "-mx=6",
                        "-m0=libdeflate",
                        "-mldauto=on",
                        "-mmt=4",
                        "-mshare=on",
                        wp(hfile),
                        "*",
                        "-y",
                        "-bsp0",
                        "-bb0",
                        cwd=source,
                    )
                    verify(hfile, source, kind == "DX10")
                    assert sha(hfile) == h, (kind, v, "host archive bytes")
                    hfile.unlink()
                record(
                    a,
                    case="format",
                    kind=kind,
                    version=v,
                    force=bool(force),
                    threads=th,
                    cross=bool(cross and not force and th == 4 and profile),
                )
        print(kind, v, "PASS", flush=True)
    # Public CLI passes auto and implicit/explicit cap through the management layer.
    for cap in (None, 1):
        a = t / "public.ba2"
        args = [] if cap is None else ["--libdeflate-max-mib", cap]
        run(
            sys.executable,
            R / "tools/sevenbsa.py",
            "pack",
            d,
            a,
            "-sf1",
            "-z:zlib",
            "--bin-dir",
            B,
            "--libdeflate-level",
            "auto",
            "--threads",
            1,
            *args,
        )
        b = pack(
            "GNRL", 2, "libdeflate:auto" if cap is None else f"libdeflate:auto:{cap}", arc=t / "direct.ba2"
        )
        assert sha(a) == sha(b)
        verify(a)
        record(a, case="public", cap=cap)
        b.unlink()
    for bad in ("libdeflate:auto:0", "libdeflate:auto:257", "libdeflate:0", "libdeflate:auto:1:2"):
        run(
            B / "sevenbsa_pack_backend",
            "GNRL",
            2,
            bad,
            "yes",
            1,
            512,
            2**31,
            "-",
            "-",
            d,
            t / "bad.ba2",
            ok=False,
        )
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        d,
        t / "invalid.ba2",
        "-sf1",
        "-z:lz4",
        "--bin-dir",
        B,
        "--libdeflate-level",
        "auto",
        ok=False,
    )
if E:
    E.mkdir(parents=True, exist_ok=True)
    (E / "adaptive-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "adaptive configurations", flush=True)
