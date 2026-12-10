#!/usr/bin/env python3
"""Large-member adaptive storage, deterministic encoding and cross-extraction.
Usage: BUILD [EVIDENCE [WINE BSARCH STOCK7Z]]
"""

import hashlib, json, random, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools"))
from archive_manage import identity

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve() if len(sys.argv) > 2 else None
cross = len(sys.argv) > 5
if cross:
    WINE, BS, STOCK = map(lambda x: Path(x).resolve(), sys.argv[3:6])


def run(*args, cwd=None):
    p = subprocess.run(list(map(str, args)), cwd=cwd, capture_output=True, timeout=240)
    assert p.returncode == 0, (args, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def inv(p, tex=False):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


def make_data(root, sizes, seed):
    rng = random.Random(seed)
    d = root / "meshes"
    d.mkdir(parents=True)
    for i, n in enumerate(sizes):
        (d / f"random{i}.nif").write_bytes(rng.randbytes(n))
        pattern = rng.randbytes(4093)
        (d / f"repeat{i}.nif").write_bytes((pattern * ((n + 4092) // 4093))[:n])
    # Exercise both reuse and changes in the compression decision.
    (d / "small.nif").write_bytes(b"abc" * 1024)
    (d / "empty.nif").write_bytes(b"")


rows = []
with tempfile.TemporaryDirectory(prefix="b7-opt18-") as td:
    t = Path(td)
    large = t / "large"
    small = t / "small"
    tex = t / "tex"
    make_data(small, [(4 << 20) + 1, 5 << 20], 1801)
    make_data(large, [(32 << 20) + 1], 1802)
    # 4096x4096 BC7, one mip, extended DDS header, 16 MiB per texture.
    # Reuse canonical fixture header fields; overwrite size, format and mip count.
    src = next(
        f
        for f in sorted((ROOT / "tests/fixtures/dx10/source_primary").glob("*.dds"))
        if f.read_bytes()[84:88] == b"DX10"
    )
    hdr = bytearray(src.read_bytes()[:148])
    struct.pack_into("<II", hdr, 12, 4096, 4096)
    struct.pack_into("<I", hdr, 20, 16 << 20)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<5I", hdr, 128, 98, 3, 0, 1, 0)
    struct.pack_into("<I", hdr, 112, 0)
    (tex / "textures").mkdir(parents=True)
    rng = random.Random(1803)
    (tex / "textures/random.dds").write_bytes(hdr + rng.randbytes(16 << 20))
    (tex / "textures/repeat.dds").write_bytes(hdr + bytes(16 << 20))
    configs = [
        ("GNRL", 1, "zlib", small, "fo4"),
        ("GNRL", 2, "libdeflate", large, "sf1"),
        ("GNRL", 7, "zlib", small, None),
        ("GNRL", 8, "zlib", small, None),
        ("BSA", 103, "zlib", small, "tes4"),
        ("BSA", 104, "libdeflate", large, "tes5"),
        ("BSA", 105, "lz4f", small, "sse"),
        ("DX10", 1, "zlib", tex, "fo4dds"),
        ("DX10", 2, "zlib", tex, "sf1dds"),
    ]
    for kind, v, codec, data, profile in configs:
        istex = kind == "DX10"
        expected = inv(data, istex)
        ext = ".bsa" if kind == "BSA" else ".ba2"
        hashes = {}
        sizes = {}
        for force, th in ((False, 1), (False, 4), (True, 1)):
            a = t / ("test" + ext)
            run(
                B / "sevenbsa_pack_backend",
                kind,
                v,
                codec + ("-force" if force else ""),
                "yes",
                th,
                512,
                2**31,
                "-",
                "-",
                data,
                a,
            )
            h = sha(a)
            assert force not in hashes or hashes[force] == h, (kind, v, "non-deterministic")
            hashes[force] = h
            sizes[force] = a.stat().st_size
            out = t / "out"
            run(B / "sevenbsa_extract", "extract", a, out, th, 512)
            assert inv(out, istex) == expected
            shutil.rmtree(out)
            meta = json.loads(run(B / "sevenbsa_extract", "dump", a))
            stored = compressed = 0
            for e in meta["entries"]:
                for c in e.get("chunks", [e]):
                    comp = c.get("compressed", bool(c.get("packed_size_field")))
                    stored += not comp
                    compressed += comp
                    if force:
                        assert comp, (kind, v, e)
                    else:
                        if "random" in e["path"]:
                            assert not comp, (kind, v, e)
                        if "repeat" in e["path"]:
                            assert comp, (kind, v, e)
                        if comp:
                            assert c.get("stored_size", c.get("packed_size_field")) < c["decoded_size"], (
                                kind,
                                v,
                                c,
                            )
            row = dict(
                kind=kind,
                version=v,
                codec=codec,
                threads=th,
                force=force,
                bytes=sizes[force],
                stored=stored,
                compressed=compressed,
                sha256=h,
                payload_verified=True,
            )
            if cross and not force and th == 4:
                if v != 7:
                    handler = (
                        f"BSA-v{v}" if kind == "BSA" else (f"BA2-{kind}-NG" if v == 8 else f"BA2-{kind}-v{v}")
                    )
                    host = t / ("host" + ext)
                    args = [
                        WINE,
                        STOCK,
                        "a",
                        "-t" + handler,
                        "-mx=6",
                        "-m0=" + codec,
                        "-mmt=4",
                        "-mshare=on",
                        "-mstorelarger=on",
                    ]
                    if codec == "libdeflate":
                        args += ["-mld=12", "-mldfallback=on"]
                    run(*args, wp(host), "*", "-y", "-bsp0", "-bb0", cwd=data)
                    hmeta = json.loads(run(B / "sevenbsa_extract", "dump", host))
                    for e in hmeta["entries"]:
                        for c in e.get("chunks", [e]):
                            comp = c.get("compressed", bool(c.get("packed_size_field")))
                            if "random" in e["path"]:
                                assert not comp, (kind, v, "host stored", e)
                            if "repeat" in e["path"]:
                                assert comp, (kind, v, "host compressed", e)
                            if comp:
                                assert c.get("stored_size", c.get("packed_size_field")) < c["decoded_size"]
                    out = t / "hostout"
                    run(B / "sevenbsa_extract", "extract", host, out, 4, 512)
                    assert inv(out, istex) == expected
                    shutil.rmtree(out)
                    row["host_pack_bytes"] = host.stat().st_size
                    host.unlink()
                out = t / "stock"
                run(WINE, STOCK, "x", wp(a), "-o" + wp(out), "-mmt=4", "-y", "-bsp0", "-bb0")
                assert inv(out, istex) == expected
                shutil.rmtree(out)
                row["stock"] = True
                if profile:
                    out = t / "bs"
                    out.mkdir()
                    run(WINE, BS, "unpack", wp(a), wp(out), "-mt:no")
                    assert inv(out, istex) == expected
                    shutil.rmtree(out)
                    row["bsarch"] = True
            rows.append(row)
            a.unlink()
        assert sizes[False] < sizes[True], (kind, v, sizes)
        print(kind, v, codec, sizes, "PASS", flush=True)
if E:
    E.mkdir(parents=True, exist_ok=True)
    (E / "streaming-correctness.json").write_text(json.dumps(rows, indent=2) + "\n")
print("PASS", len(rows), "streaming configurations")
