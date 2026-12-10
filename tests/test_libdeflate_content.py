#!/usr/bin/env python3
"""Opt-in entropy probe: exact round trips, fixed-policy equivalence on seeded corpus."""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
rng = random.Random(2101)
rows = []
cross = len(sys.argv) == 6
if cross:
    W, BS, STOCK = map(lambda x: Path(x).resolve(), sys.argv[3:6])


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


def run(*args, ok=True, cwd=None):
    p = subprocess.run(list(map(str, args)), cwd=cwd, capture_output=True, timeout=180)
    assert (p.returncode == 0) == ok, (args, p.stderr[-1000:])
    return p.stdout


def inv(p, tex):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


with tempfile.TemporaryDirectory(prefix="b7-opt21-") as td:
    t = Path(td)
    d = t / "src"
    (d / "meshes").mkdir(parents=True)
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)

    def repeat(b, n):
        return (b * ((n + len(b) - 1) // len(b)))[:n]

    for n in (65535, 65536, 65537, 262143, 262144, 262145, 1 << 20):
        for name, p in [
            ("random", rng.randbytes(n)),
            ("repeat", repeat(rng.randbytes(8191), n)),
            ("mixed", rng.randbytes(n // 2) + bytes(n - n // 2)),
        ]:
            (d / "meshes" / f"{name}{n}.nif").write_bytes(p)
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
    ]:
        (tex / "textures" / f"{name}.dds").write_bytes(hdr + p)

    def pack(kind, v, method, source, th=1, mem=512, sharing="yes"):
        a = t / ("a.bsa" if kind == "BSA" else "a.ba2")
        run(B / "sevenbsa_pack_backend", kind, v, method, sharing, th, mem, 2**31, "-", "-", source, a)
        return a

    def verify(a, source, tex):
        o = t / "out"
        run(B / "sevenbsa_extract", "extract", a, o, 4, 512)
        assert inv(o, tex) == inv(source, tex)
        shutil.rmtree(o)

    def record(a, **kw):
        h = sha(a)
        rows.append(dict(sha256=h, bytes=a.stat().st_size, payload_verified=True, **kw))
        a.unlink()
        return h

    configs = [("BSA", 103), ("BSA", 104)] + [(k, v) for k in ("GNRL", "DX10") for v in (1, 2, 7, 8)]
    for kind, v in configs:
        source = tex if kind == "DX10" else d
        is_tex = kind == "DX10"
        hashes = {}
        for force in ("", "-force"):
            for mode, th in [("auto", 1), ("content", 1), ("content", 4)]:
                a = pack(kind, v, "libdeflate:" + mode + force, source, th)
                verify(a, source, is_tex)
                meta = json.loads(run(B / "sevenbsa_extract", "dump", a))
                for e in meta["entries"]:
                    name = e["path"].replace("\\", "/").split("/")[-1]
                    for c in e.get("chunks", [e]):
                        comp = c.get("compressed", bool(c.get("packed_size_field")))
                        if force or not name.startswith("random"):
                            assert comp, (kind, v, name, c)
                        else:
                            assert not comp, (kind, v, name, c)
                h = record(a, kind=kind, version=v, mode=mode, force=bool(force), threads=th)
                assert hashes.setdefault(force, h) == h, (kind, v, mode, th)
        if cross:
            a = t / ("host.bsa" if kind == "BSA" else "host.ba2")
            handler = (
                f"BSA-v{v}" if kind == "BSA" else f"BA2-{kind}-NG" if v in (7, 8) else f"BA2-{kind}-v{v}"
            )
            # NG creation is v8; v7 is accepted by the same handler for readback.
            if v == 7:
                a = pack(kind, v, "libdeflate:content", source, 4)
            else:
                run(
                    W,
                    STOCK,
                    "a",
                    "-t" + handler,
                    "-mx=6",
                    "-m0=libdeflate",
                    "-mldcontent=on",
                    "-mmt=4",
                    "-mshare=on",
                    wp(a),
                    "*",
                    "-y",
                    "-bsp0",
                    "-bb0",
                    cwd=source,
                )
            verify(a, source, is_tex)
            assert sha(a) == hashes[""], (kind, v, "host archive bytes")
            o = t / "stock"
            run(W, STOCK, "x", wp(a), "-o" + wp(o), "-y", "-bsp0", "-bb0")
            assert inv(o, is_tex) == inv(source, is_tex)
            shutil.rmtree(o)
            bs_ok = kind == "BSA" or v in (1, 2)
            if bs_ok:
                o = t / "bs"
                o.mkdir()
                run(W, BS, "unpack", wp(a), wp(o), "-mt:no")
                assert inv(o, is_tex) == inv(source, is_tex)
                shutil.rmtree(o)
            record(a, kind=kind, version=v, mode="stock-readback" if v == 7 else "stock-create", bsarch=bs_ok)
        print(kind, v, "PASS", flush=True)
    for mem, cap in [(64, 128), (512, 1)]:
        h = []
        for mode in ("auto", "content"):
            a = pack("GNRL", 2, f"libdeflate:{mode}:{cap}", d, mem=mem, sharing="no")
            verify(a, d, False)
            h.append(record(a, mode=mode, mem=mem, cap=cap))
        assert h[0] == h[1]
    a = t / "public.ba2"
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
        "content",
        "--threads",
        1,
    )
    verify(a, d, False)
    h = record(a, mode="public")
    b = pack("GNRL", 2, "libdeflate:content", d)
    assert sha(b) == h
    b.unlink()
    run(
        B / "sevenbsa_pack_backend",
        "GNRL",
        2,
        "libdeflate:content:257",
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
        t / "bad.ba2",
        "-sf1",
        "-z:lz4",
        "--bin-dir",
        B,
        "--libdeflate-level",
        "content",
        ok=False,
    )
if E:
    E.mkdir(parents=True, exist_ok=True)
    (E / "content-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "configurations", flush=True)
