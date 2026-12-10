"""Verify bounded zlib store policy and explicit plugin force property."""

import hashlib, json, random, subprocess, sys, tempfile, shutil
from pathlib import Path

B = Path(sys.argv[1]).resolve()
E = Path(sys.argv[2]).resolve()
E.mkdir(parents=True, exist_ok=True)
win = len(sys.argv) > 4
if win:
    WINE, STOCK = map(lambda x: Path(x).resolve(), sys.argv[3:5])
R = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(R / "tools"))
from archive_manage import identity

rng = random.Random(1718)
rows = []


def run(*args, cwd=None):
    p = subprocess.run([str(x) for x in args], cwd=cwd, capture_output=True, timeout=120)
    assert p.returncode == 0, (args, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def wp(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


def inv(p, tex):
    return {f.relative_to(p).as_posix().lower(): identity(f, tex) for f in p.rglob("*") if f.is_file()}


with tempfile.TemporaryDirectory(prefix="b7-opt17-zlib-") as td:
    t = Path(td)
    data = t / "data"
    (data / "meshes").mkdir(parents=True)
    for i, n in enumerate([1, 65536, 262144, 1048576, 4194304]):
        (data / "meshes" / f"a{i}.nif").write_bytes(b"A" * n)
        (data / "meshes" / f"r{i}.nif").write_bytes(rng.randbytes(n))
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)
    f = next(
        x
        for x in (R / "tests/fixtures/dx10/source_primary").glob("*.dds")
        if 500000 < x.stat().st_size < 4194304
    )
    b = f.read_bytes()
    off = 148 if b[84:88] == b"DX10" else 128
    (tex / "textures" / "random.dds").write_bytes(b[:off] + rng.randbytes(len(b) - off))
    (tex / "textures" / "original.dds").write_bytes(b)
    for kind, v in [("BSA", 103), ("BSA", 104)] + [(k, v) for k in ("GNRL", "DX10") for v in (1, 2, 7, 8)]:
        src = tex if kind == "DX10" else data
        expected = inv(src, kind == "DX10")
        suffix = ".bsa" if kind == "BSA" else ".ba2"
        handler = (
            f"BSA-v{v}" if kind == "BSA" else f"BA2-{kind}-v{v}" if v not in (7, 8) else f"BA2-{kind}-NG"
        )
        sizes = {}
        for force in (False, True):
            for host in (["native", "stock"] if win and v != 7 else ["native"]):
                a = t / ("test" + suffix)
                if host == "native":
                    run(
                        B / "sevenbsa_pack_backend",
                        kind,
                        v,
                        "zlib" + ("-force" if force else ""),
                        "yes",
                        4,
                        512,
                        2**31,
                        "-",
                        "-",
                        src,
                        a,
                    )
                else:
                    run(
                        WINE,
                        STOCK,
                        "a",
                        "-t" + handler,
                        "-mx=6",
                        "-m0=zlib",
                        "-mmt=4",
                        "-mstorelarger=" + ("off" if force else "on"),
                        wp(a),
                        "*",
                        "-y",
                        "-bsp0",
                        "-bb0",
                        cwd=src,
                    )
                entries = json.loads(run(B / "sevenbsa_extract", "dump", a))["entries"]
                stored = comp = 0
                for e in entries:
                    for c in e.get("chunks", [e]):
                        iscomp = c.get("compressed", bool(c.get("packed_size_field")))
                        comp += iscomp
                        stored += not iscomp
                        if force:
                            assert iscomp, (kind, v, c)
                        elif iscomp:
                            assert c.get("stored_size", c.get("packed_size_field")) < c["decoded_size"]
                if not force:
                    assert stored and comp
                dest = t / "out"
                run(B / "sevenbsa_extract", "extract", a, dest, 4, 512)
                assert inv(dest, kind == "DX10") == expected
                shutil.rmtree(dest)
                size = a.stat().st_size
                sizes[host, force] = size
                rows.append(
                    dict(
                        kind=kind,
                        version=v,
                        host=host,
                        force=force,
                        stored=stored,
                        compressed=comp,
                        bytes=size,
                        sha256=hashlib.sha256(a.read_bytes()).hexdigest(),
                    )
                )
                a.unlink()
            for host in ("native", "stock"):
                if (host, True) in sizes:
                    assert sizes[host, False] <= sizes[host, True]
        print(kind, v, "PASS", flush=True)
(E / "zlib.json").write_text(json.dumps(rows, indent=2))
print("PASS", len(rows), "zlib configurations")
