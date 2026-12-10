#!/usr/bin/env python3
"""Independent zlib verification and public workflows for segmented-linked libdeflate.
Optional WINE BSARCH STOCK7Z arguments add fresh cross-extraction/stock creation.
"""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile, zlib
from pathlib import Path

R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

B, E = map(lambda p: Path(p).resolve(), sys.argv[1:3])
E.mkdir(parents=True, exist_ok=True)
cross = len(sys.argv) > 5
if cross:
    W, BS, STOCK = map(lambda p: Path(p).resolve(), sys.argv[3:6])


def run(*args, cwd=None, ok=True):
    p = subprocess.run(list(map(str, args)), cwd=cwd, capture_output=True, timeout=240)
    assert (p.returncode == 0) == ok, (args, p.stderr[-1500:], p.stdout[-1500:])
    return p.stdout


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


rng = random.Random(241934)
rows = []
MiB = 1 << 20
with tempfile.TemporaryDirectory(prefix="b7-opt24-") as td:
    t = Path(td)
    data = t / "data"
    tex = t / "tex"
    (data / "meshes").mkdir(parents=True)
    (tex / "textures").mkdir(parents=True)
    seed = rng.randbytes(8191)

    def repeat(b, n):
        return (b * ((n + len(b) - 1) // len(b)))[:n]

    for name, p in [
        ("random", rng.randbytes(2 * MiB + 1)),
        ("mixed", rng.randbytes(MiB) + repeat(seed, MiB) + b"x" * 7),
        ("repeat", repeat(seed, 3 * MiB + 17)),
        ("exact", repeat(seed, 2 * MiB)),
        ("below", repeat(seed, MiB - 1)),
        ("empty", b""),
    ]:
        (data / "meshes" / f"{name}.nif").write_bytes(p)
    fixture = next(
        f
        for f in sorted((R / "tests/fixtures/dx10/source_primary").glob("*.dds"))
        if f.read_bytes()[84:88] == b"DX10"
    )
    hdr = bytearray(fixture.read_bytes()[:148])
    struct.pack_into("<II", hdr, 12, 2048, 2048)
    struct.pack_into("<I", hdr, 20, 4 * MiB)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<5I", hdr, 128, 98, 3, 0, 1, 0)
    struct.pack_into("<I", hdr, 112, 0)
    (tex / "textures/random.dds").write_bytes(hdr + rng.randbytes(4 * MiB))
    (tex / "textures/repeat.dds").write_bytes(hdr + repeat(seed, 4 * MiB))

    def verify(a, source, istex):
        out = t / "out"
        run(B / "sevenbsa_extract", "extract", a, out, 4, 512)
        assert inv(out, istex) == inv(source, istex)
        shutil.rmtree(out)

    def verify_deflate(a, kind, force):
        m = json.loads(run(B / "sevenbsa_extract", "dump", a))
        compressed = stored = 0
        with a.open("rb") as f:
            for e in m["entries"]:
                for c in e.get("chunks", [e]):
                    comp = c.get("compressed", bool(c.get("packed_size_field")))
                    if force:
                        assert comp, (kind, e)
                    else:
                        if "random" in e["path"]:
                            assert not comp, (kind, e)
                        if "repeat" in e["path"]:
                            assert comp, (kind, e)
                    compressed += bool(comp)
                    stored += not comp
                    if comp and kind != "BSA":
                        f.seek(c["offset"])
                        b = f.read(c.get("stored_size", c.get("packed_size_field")))
                        d = zlib.decompressobj()
                        decoded = d.decompress(b) + d.flush()
                        assert (
                            d.eof
                            and not d.unused_data
                            and not d.unconsumed_tail
                            and len(decoded) == c["decoded_size"]
                        )
        return compressed, stored

    for kind, v in [("BSA", 103), ("BSA", 104)] + [(k, v) for k in ("GNRL", "DX10") for v in (1, 2, 7, 8)]:
        source = tex if kind == "DX10" else data
        ext = ".bsa" if kind == "BSA" else ".ba2"
        hashes = {}
        for force, th in ((False, 1), (False, 4), (True, 1)):
            a = t / ("a" + ext)
            run(
                B / "sevenbsa_pack_backend",
                kind,
                v,
                "libdeflate:segmented-linked:1" + ("-force" if force else ""),
                "yes",
                th,
                512,
                2**32,
                "-",
                "-",
                source,
                a,
            )
            verify(a, source, kind == "DX10")
            h = sha(a)
            assert force not in hashes or hashes[force] == h, (kind, v, "thread determinism")
            hashes[force] = h
            comp, store = verify_deflate(a, kind, force)
            row = dict(
                kind=kind,
                version=v,
                force=force,
                threads=th,
                bytes=a.stat().st_size,
                sha256=h,
                compressed=comp,
                stored=store,
                payload_verified=True,
            )
            if cross and not force and th == 4:
                handler = (
                    f"BSA-v{v}" if kind == "BSA" else f"BA2-{kind}-NG" if v in (7, 8) else f"BA2-{kind}-v{v}"
                )
                out = t / "stock"
                run(W, STOCK, "x", wp(a), "-o" + wp(out), "-y", "-bsp0", "-bb0")
                assert inv(out, kind == "DX10") == inv(source, kind == "DX10")
                shutil.rmtree(out)
                row["stock"] = True
                if v != 7:
                    host = t / ("host" + ext)
                    run(
                        W,
                        STOCK,
                        "a",
                        "-t" + handler,
                        "-mx=6",
                        "-m0=libdeflate",
                        "-mldlinked=on",
                        "-mldcap=1048576",
                        "-mmt=4",
                        "-mshare=on",
                        wp(host),
                        "*",
                        "-y",
                        "-bsp0",
                        "-bb0",
                        cwd=source,
                    )
                    verify(host, source, kind == "DX10")
                    assert sha(host) == h, (kind, v, "host archive bytes")
                    host.unlink()
                    row["stock_create"] = True
                if v not in (7, 8):
                    out = t / "bs"
                    out.mkdir()
                    run(W, BS, "unpack", wp(a), wp(out), "-mt:no")
                    assert inv(out, kind == "DX10") == inv(source, kind == "DX10")
                    shutil.rmtree(out)
                    row["bsarch"] = True
            rows.append(row)
            a.unlink()
            (E / "segmented-linked-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
        print(kind, v, "PASS", flush=True)
    # Low budget should fall back to streaming; explicit CLI must work.
    for mode in ("libdeflate:segmented-linked:1", "libdeflate:auto:1"):
        a = t / "budget.ba2"
        run(B / "sevenbsa_pack_backend", "GNRL", 2, mode, "no", 1, 32, 2**32, "-", "-", data, a)
        verify(a, data, False)
        rows.append(dict(mode=mode, budget=32, sha256=sha(a), bytes=a.stat().st_size, payload_verified=True))
        a.unlink()
    assert rows[-1]["sha256"] == rows[-2]["sha256"]
    a = t / "public.ba2"
    run(
        sys.executable,
        R / "tools/sevenbsa.py",
        "pack",
        data,
        a,
        "-sf1",
        "-z:zlib",
        "--bin-dir",
        B,
        "--libdeflate-level",
        "segmented-linked",
        "--libdeflate-max-mib",
        1,
        "--threads",
        2,
    )
    verify(a, data, False)
    rows.append(
        dict(mode="public-segmented-linked", sha256=sha(a), bytes=a.stat().st_size, payload_verified=True)
    )
(E / "segmented-linked-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "configurations", flush=True)
