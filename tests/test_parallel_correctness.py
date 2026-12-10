#!/usr/bin/env python3
"""Exercise memory/disk spool boundaries and independently encoded LZ4 frames."""

import hashlib, random, struct, subprocess, sys, tempfile, shutil
from pathlib import Path
import lz4.frame

B = Path(sys.argv[1]).resolve()
rng = random.Random(1618)


def run(*args):
    p = subprocess.run([str(x) for x in args], capture_output=True, timeout=120)
    assert p.returncode == 0, (args, p.stdout[-1000:], p.stderr[-1000:])
    return p.stdout


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inv(p):
    return {f.relative_to(p).as_posix().lower(): sha(f) for f in p.rglob("*") if f.is_file()}


def single_bsa(data, frame):
    # Single named BSA v105 member with a separately encoded LZ4 frame.
    # No embedded-name prefix; directory/file lookup hashes are irrelevant to
    # this reader test because complete ordinary name tables are present.
    folder = b"meshes\0"
    name = b"frame.nif\0"
    body = struct.pack("<I", len(data)) + frame
    dataoff = 36 + 24 + 1 + len(folder) + 16 + len(name)
    return (
        struct.pack("<4s8I", b"BSA\0", 105, 36, 7, 1, 1, len(folder), len(name), 1)
        + struct.pack("<QIIQ", 0, 1, 0, 36 + 24 + len(name))
        + bytes([len(folder)])
        + folder
        + struct.pack("<QII", 0, len(body), dataoff)
        + name
        + body
    )


with tempfile.TemporaryDirectory(prefix="b7-opt16-correctness-") as td:
    t = Path(td)
    src = t / "data"
    (src / "meshes").mkdir(parents=True)
    for i, n in enumerate((0, 1, 65536, 262143, 262144, 262145, 524288, 2097152)):
        data = rng.randbytes(n) if i % 2 else (b"abc" * ((n + 2) // 3))[:n]
        (src / "meshes" / f"a{i}.nif").write_bytes(data)
        (src / "meshes" / f"b{i}.nif").write_bytes(data)
    expected = inv(src)
    cases = 0
    for kind, v, method in [
        ("TES3", 256, "store"),
        ("BSA", 103, "zlib"),
        ("BSA", 104, "libdeflate"),
        ("BSA", 105, "lz4f"),
        ("GNRL", 1, "store"),
        ("GNRL", 1, "libdeflate"),
        ("GNRL", 3, "lz4"),
    ]:
        for share in ("yes", "no"):
            baseline = None
            for th in (1, 2, 4, 8):
                a = t / "a.arc"
                out = t / "out"
                run(B / "sevenbsa_pack_backend", kind, v, method, share, th, 512, 2**31, "-", "-", src, a)
                h = sha(a)
                assert baseline is None or h == baseline, (kind, v, method, share, th)
                baseline = h
                run(B / "sevenbsa_extract", "extract", a, out, th, 512)
                assert inv(out) == expected
                shutil.rmtree(out)
                a.unlink()
                cases += 1
    print("Spool boundary/empty/dedup cases:", cases, flush=True)
    frames = 0
    for block_size, n in [
        (lz4.frame.BLOCKSIZE_MAX64KB, 65536),
        (lz4.frame.BLOCKSIZE_MAX256KB, 262144),
        (lz4.frame.BLOCKSIZE_MAX1MB, 1048576),
        (lz4.frame.BLOCKSIZE_MAX4MB, 4194304),
    ]:
        # Periodic matches with short periods plus a 64 KiB repeated dictionary.
        for period in (1, 2, 3, 7, 31, 65535):
            size = 2 * n + 137
            seed = rng.randbytes(period)
            data = (seed * ((size + period - 1) // period))[:size]
            for linked in (False, True):
                frame = lz4.frame.compress(
                    data,
                    block_size=block_size,
                    block_linked=linked,
                    compression_level=0,
                    content_checksum=True,
                    block_checksum=True,
                    store_size=True,
                )
                assert lz4.frame.decompress(frame) == data
                a = t / "frame.bsa"
                a.write_bytes(single_bsa(data, frame))
                out = t / "out"
                run(B / "sevenbsa_extract", "extract", a, out, 1, 512)
                assert (out / "meshes/frame.nif").read_bytes() == data, (block_size, period, linked)
                shutil.rmtree(out)
                a.unlink()
                frames += 1
    print("Independent linked/independent LZ4 frame cases:", frames, flush=True)
print("STEP16_CORRECTNESS_PASS")
