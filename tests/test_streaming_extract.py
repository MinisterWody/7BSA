#!/usr/bin/env python3
import hashlib, random, struct, subprocess, sys, tempfile, shutil, re
from pathlib import Path

B = Path(sys.argv[1]).resolve()
R = Path(__file__).resolve().parents[1]


def run(*args, ok=True):
    p = subprocess.run(list(map(str, args)), capture_output=True, timeout=120)
    assert (p.returncode == 0) == ok, (args, p.stderr[-1500:], p.stdout[-1000:])
    return p.stdout.decode(errors="replace")


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


with tempfile.TemporaryDirectory(prefix="7bsa-stream-") as td:
    t = Path(td)
    root = t / "data"
    (root / "meshes").mkdir(parents=True)
    rng = random.Random(23033)
    hashes = {}
    for i, n in enumerate([16 << 20, (16 << 20) + 1, 32 << 20, 64 << 20]):
        p = root / "meshes" / f"{i}.nif"
        b = rng.randbytes(65535)
        p.write_bytes((b * ((n + len(b) - 1) // len(b)))[:n])
        hashes[p.relative_to(root).as_posix()] = sha(p)
    a = t / "a.ba2"
    run(B / "sevenbsa_pack_backend", "GNRL", 3, "lz4:9", "no", 4, 1024, 2**32, "-", "-", root, a)
    for th, mem in [(1, 2), (4, 8), (8, 16), (4, 512)]:
        out = t / "out"
        s = run(B / "sevenbsa_extract", "extract", a, out, th, mem)
        assert {p.relative_to(out).as_posix(): sha(p) for p in out.rglob("*") if p.is_file()} == hashes
        assert int(re.search(r"peak_reservation=(\d+)", s)[1]) <= mem * (1 << 20)
        shutil.rmtree(out)
        run(B / "sevenbsa_extract", "test", a, th, mem)
    raw = bytearray(a.read_bytes())
    off, packed, decoded = struct.unpack_from("<QII", raw, 36 + 16)
    assert packed and decoded >= 16 << 20
    raw[off : off + min(packed, 64)] = b"\xff" * min(packed, 64)
    bad = t / "bad.ba2"
    bad.write_bytes(raw)
    out = t / "badout"
    run(B / "sevenbsa_extract", "extract", bad, out, 4, 8, ok=False)
    assert not out.exists() and not list(t.glob(".sevenbsa-stage-*"))
    tex = t / "tex"
    (tex / "textures").mkdir(parents=True)
    fixture = next(
        p
        for p in sorted((R / "tests/fixtures/dx10/source_primary").glob("*.dds"))
        if p.read_bytes()[84:88] == b"DX10"
    )
    hdr = bytearray(fixture.read_bytes()[:148])
    struct.pack_into("<II", hdr, 12, 4096, 4096)
    struct.pack_into("<I", hdr, 20, 16 << 20)
    struct.pack_into("<I", hdr, 28, 1)
    struct.pack_into("<5I", hdr, 128, 98, 3, 0, 1, 0)
    struct.pack_into("<I", hdr, 112, 0)
    payload = b"\x11\x22\x33\x44" * (4 << 20)
    (tex / "textures/large.dds").write_bytes(hdr + payload)
    at = t / "tex.ba2"
    run(B / "sevenbsa_pack_backend", "DX10", 3, "lz4:9", "no", 1, 512, 2**32, "-", "-", tex, at)
    out = t / "tex-out"
    run(B / "sevenbsa_extract", "extract", at, out, 1, 2)
    assert (out / "textures/large.dds").read_bytes()[148:] == payload
    run(B / "sevenbsa_extract", "test", at, 1, 2)
    print(
        "PASS 4 large GNRL members across 4 budgets, 1 large DX10 chunk, corrupted-stream rollback, test mode"
    )
