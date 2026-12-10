#!/usr/bin/env python3
"""Linux native hard address-space limit and failure publication tests."""

import hashlib, os, random, subprocess, sys, tempfile
from pathlib import Path

B = Path(sys.argv[1]).resolve()
R = Path(__file__).resolve().parents[1]
E = Path(sys.argv[2]).resolve()
E.mkdir(parents=True, exist_ok=True)


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def run(args, success=True, limit=None):
    env = dict(os.environ)
    env.pop("SEVENBSA_PROCESS_LIMIT_MIB", None)
    if limit is not None:
        env["SEVENBSA_PROCESS_LIMIT_MIB"] = str(limit)
    p = subprocess.run(list(map(str, args)), env=env, capture_output=True, timeout=120)
    assert (p.returncode == 0) == success, (args, p.returncode, p.stdout[-1000:], p.stderr[-1000:])
    return p


with tempfile.TemporaryDirectory(prefix="b7-limit-") as td:
    t = Path(td)
    d = t / "data"
    (d / "meshes").mkdir(parents=True)
    src = d / "meshes" / "big.nif"
    rng = random.Random(27451)
    src.write_bytes(rng.randbytes(16 << 20))
    h = sha(src)
    cli = [sys.executable, R / "tools/sevenbsa.py"]
    native = B / "sevenbsa_pack_backend"
    extract = B / "sevenbsa_extract"
    arc = t / "ok.ba2"
    args = [native, "GNRL", 3, "lz4:auto", "no", 1, 512, 2**32, "-", "-", d]
    run([*args, arc])
    baseline = sha(arc)
    # Under a 128 MiB cap the same single-lane job succeeds.
    a = t / "limited.ba2"
    run([*args, a], limit=128)
    assert sha(a) == baseline
    # A 24 MiB address space cannot allocate the full raw+packed buffers.
    a = t / "failed.ba2"
    p = run([*args, a], False, 24)
    assert not a.exists()
    assert sha(src) == h
    # The public workflow must not overwrite an existing destination on failure.
    target = t / "protected.ba2"
    target.write_bytes(b"protected original")
    before = sha(target)
    p = run(
        [
            *cli,
            "pack",
            d,
            target,
            "-sf1",
            "-z:lz4",
            "--lz4-level",
            "auto",
            "--bin-dir",
            B,
            "--threads",
            1,
            "--replace",
            "--process-limit-mib",
            24,
        ],
        False,
    )
    assert sha(target) == before and sha(src) == h
    # Successful public pack/extract verifies payload under the specified cap.
    target = t / "public.ba2"
    run(
        [
            *cli,
            "pack",
            d,
            target,
            "-sf1",
            "-z:lz4",
            "--lz4-level",
            "auto",
            "-share:no",
            "--bin-dir",
            B,
            "--threads",
            1,
            "--process-limit-mib",
            128,
        ]
    )
    assert sha(target) == baseline
    out = t / "out"
    run([*cli, "unpack", target, out, "--bin-dir", B, "--threads", 1, "--process-limit-mib", 64])
    assert sha(out / "meshes/big.nif") == h
    run([*cli, "test", target, "--bin-dir", B, "--threads", 1, "--process-limit-mib", 64])
    run([*cli, target, "-list", "--bin-dir", B, "--process-limit-mib", 64])
    # Fail closed for malformed limits. Existing archive/output unchanged.
    run([extract, "test", arc], False, "bogus")
    assert sha(arc) == baseline
    run([extract, "extract", arc, t / "rejected"], False, "0")
    assert not (t / "rejected").exists()
    print("PASS native limit success/rejection, protected destination, pack/unpack/test/list and invalid cap")
