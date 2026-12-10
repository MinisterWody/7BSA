"""Regression test for the native BSArch reference corpus (synthetic assets only)."""

import hashlib, json, subprocess, sys, tempfile, struct
from pathlib import Path

tool = Path(sys.argv[1])
root = Path(__file__).parent / "fixtures/bsarch_all_formats"
m = json.loads((root / "manifest.json").read_text())


def run(*a, success=True):
    p = subprocess.run([str(tool), *map(str, a)], capture_output=True, timeout=60)
    if (p.returncode == 0) != success:
        raise RuntimeError(f"{a}: exit={p.returncode} stdout={p.stdout!r} stderr={p.stderr!r}")
    return p


def kind(p):
    return (
        "TES3"
        if p == "tes3"
        else "DX10" if p.endswith("dds") else "GNRL" if p.startswith(("fo4", "sf1")) else "BSA"
    )


def compare(folder, k):
    expected = m["input_manifests"]["texture" if k == "DX10" else "general"]
    found = {}
    for f in folder.rglob("*"):
        if f.is_file():
            b = f.read_bytes()
            if k == "DX10":
                assert b[:4] == b"DDS "
                b = b[148 if b[84:88] == b"DX10" else 128 :]
            found[f.relative_to(folder).as_posix().lower()] = (len(b), hashlib.sha256(b).hexdigest())
    assert found == {p: (e["payload_size"], e["payload_sha256"]) for p, e in expected.items()}, folder


def extract(arc, k, folder):
    run("extract", k, arc, folder)
    compare(folder, k)


with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    for i, a in enumerate(m["references"]):
        arc = root / "reference" / a["file"]
        assert hashlib.sha256(arc.read_bytes()).hexdigest() == a["sha256"]
        extract(arc, kind(a["profile"]), t / f"ref{i}")
    count = 0
    for i, a in enumerate(m["cases"]):
        if a["rejected"]:
            continue  # negative profile-switch policy is exercised by reference matrix driver.
        k = a["kind"]
        src = root / ("texture" if k == "DX10" else "general")
        arc = t / f"out{i}.bin"
        run(
            "pack",
            k,
            src,
            arc,
            a["backend"],
            a["version"],
            "share" + a["share"],
            32 << 20,
            *a.get("flags", []),
        )
        extract(arc, k, t / f"out{i}")
        # Encoder library versions may improve or alter compression. We compare
        # decoded payloads and metadata; exact benchmark sizes are recorded in the
        # evidence but are not hard-coded as portable library-version assertions.
        data = arc.read_bytes()
        if k == "BSA":
            assert data[12:16] == bytes.fromhex(a["reference_header"])[12:16]
            assert data[32:36] == bytes.fromhex(a["reference_header"])[32:36]
        count += 1
    # Strict bounded libdeflate fails on a file larger than the cap; explicit
    # fallback succeeds without losing a byte.
    run("pack", "GNRL", root / "general", t / "strict.ba2", "libdeflate", 1, "shareyes", 1024, success=False)
    run("pack", "GNRL", root / "general", t / "fallback.ba2", "libdeflate-fallback", 1, "shareyes", 1024)
    extract(t / "fallback.ba2", "GNRL", t / "fallback")
    # Starfield v3 must reject a different codec indicator, invalid block and
    # impossible uncompressed size before allocating or decoding.
    a = next(
        a
        for a in m["references"]
        if a["profile"] == "sf1" and (root / "reference" / a["file"]).read_bytes()[4:8] == b"\x03\0\0\0"
    )
    original = bytearray((root / "reference" / a["file"]).read_bytes())
    for j in range(3):
        b = bytearray(original)
        if j == 0:
            struct.pack_into("<I", b, 32, 99)
        else:
            n = struct.unpack_from("<I", b, 12)[0]
            for i in range(n):
                pos = 36 + 36 * i
                off, packed, raw = struct.unpack_from("<QII", b, pos + 16)
                if packed:
                    if j == 1:
                        b[off : off + packed] = b"\xff" * packed
                    else:
                        struct.pack_into("<I", b, pos + 28, 0xFFFFFFFF)
                    break
        arc = t / f"bad-sf-{j}.ba2"
        arc.write_bytes(b)
        run("extract", "GNRL", arc, t / f"bad-sf-{j}", success=False)
    # TES3 metadata range checks.
    a = next(a for a in m["references"] if a["profile"] == "tes3")
    original = bytearray((root / "reference" / a["file"]).read_bytes())
    for j in range(3):
        b = bytearray(original)
        n = struct.unpack_from("<I", b, 8)[0]
        if j == 0:
            struct.pack_into("<I", b, 8, 0xFFFFFFFF)
        elif j == 1:
            struct.pack_into("<I", b, 4, 0)
        else:
            struct.pack_into("<I", b, 12 + 8 * n, 0xFFFFFFFF)
        arc = t / f"bad-tes3-{j}.bsa"
        arc.write_bytes(b)
        run("extract", "TES3", arc, t / f"bad-tes3-{j}", success=False)
    print(
        f"PASS: {len(m['references'])} BSArch reference archives, {count} native profile/flag writes, strict/fallback and malformed metadata/block tests"
    )
