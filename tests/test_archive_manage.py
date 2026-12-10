#!/usr/bin/env python3
"""Archive-management regression against archived BSArch workflow fixtures
and independent synthetic asset manifests. No game files required."""

import hashlib
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
bin_dir = Path(sys.argv[1]).resolve()
extract = bin_dir / "sevenbsa_extract"
manage = root / "tools/archive_manage.py"
fixtures = root / "tests/fixtures/bsarch_all_formats"
ops = root / "tests/fixtures/bsarch_workflows"
ref = json.loads((fixtures / "manifest.json").read_text())
profiles = ["tes3", "tes4", "fo3", "fnv", "tes5", "sse", "fo4", "fo4dds", "sf1", "sf1dds"]


def texture(p):
    return p.endswith("dds")


def ext(p):
    return ".ba2" if p.startswith(("fo4", "sf1")) else ".bsa"


def sha(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def inv(folder, dds=False):
    found = {}
    for p in folder.rglob("*"):
        if p.is_file():
            b = p.read_bytes()
            if dds:
                assert b[:4] == b"DDS "
                b = b[148 if b[84:88] == b"DX10" else 128 :]
            found[p.relative_to(folder).as_posix().lower()] = (len(b), hashlib.sha256(b).hexdigest())
    return found


def call(*args, ok=True):
    p = subprocess.run([str(x) for x in args], capture_output=True, text=True, timeout=60)
    if (p.returncode == 0) != ok:
        raise AssertionError((args, p.returncode, p.stdout, p.stderr))
    return p


with tempfile.TemporaryDirectory(prefix="sevenbsa-workflow-test-") as tmp:
    t = Path(tmp)
    results = []

    def pack(label, profile, *sources, opts=(), ok=True):
        out = t / label
        call(
            sys.executable,
            manage,
            "--bin-dir",
            bin_dir,
            "--profile",
            profile,
            "--output",
            out,
            "--name",
            "test" + ext(profile),
            *opts,
            *sources,
            ok=ok,
        )
        if not ok:
            assert not out.exists(), label
            return
        m = json.loads((out / "manifest.json").read_text())
        results.append(
            {
                "case": label,
                "profile": profile,
                "members": len(m["members"]),
                "archives": [{k: v for k, v in a.items() if k != "paths"} for a in m["archives"]],
            }
        )
        return out, m

    def readback(arc, label, dds=False):
        dest = t / ("read-" + label)
        call(extract, "extract", arc, dest, 4, 512)
        data = inv(dest, dds)
        shutil.rmtree(dest)
        return data

    def bundle(out, m, label, dds=False):
        found = {}
        for i, a in enumerate(m["archives"]):
            arc = out / a["file"]
            assert sha(arc) == a["sha256"] and arc.stat().st_size == a["size"]
            data = readback(arc, label + str(i), dds)
            assert not found.keys() & data.keys()
            found.update(data)
        return found

    # Compare against real BSArch outputs kept as fixtures.
    general_ref = next(
        fixtures.joinpath("reference", a["file"])
        for a in ref["references"]
        if a["sha256"] == "6aba3222f673df03873ec6b19f002d33e2eed8f6c8ad71086e278c48203e04f1"
    )
    scenarios = [
        ("merged", "fo4", [ops / "base", ops / "overlay"], ["--codec", "default"]),
        (
            "masked",
            "fo4",
            [ops / "base", ops / "overlay"],
            ["--codec", "default", "--include", "*.nif,*.hkx"],
        ),
        ("single", "fo4", [ops / "single/meshes/file.nif"], []),
        ("singleroot", "fo4", [ops / "base/meshes/one.nif"], []),
        ("split", "fo4", [ops / "base", ops / "overlay"], []),
        ("split1", "fo4", [ops / "base", ops / "overlay"], ["--split-gib", "1"]),
        ("archiveplus", "fo4", [general_ref, ops / "overlay"], ["--codec", "default"]),
        ("converted", "sse", [general_ref], ["--codec", "default"]),
    ]
    for label, profile, sources, opts in scenarios:
        out, m = pack(label, profile, *sources, opts=opts)
        expected = readback(ops / "reference" / (label + ext(profile)), "bs-" + label)
        assert bundle(out, m, label) == expected, label
        results[-1]["reference_sha256"] = sha(ops / "reference" / (label + ext(profile)))
        results[-1]["reference_size"] = (ops / "reference" / (label + ext(profile))).stat().st_size
    # Repack every distinct reference archive and compare independent manifests.
    for i, a in enumerate(ref["references"]):
        profile = a["profile"]
        tex = texture(profile)
        expected = {
            p: (v["payload_size"], v["payload_sha256"])
            for p, v in ref["input_manifests"]["texture" if tex else "general"].items()
        }
        out, m = pack(
            f"ref-{i}",
            profile,
            fixtures / "reference" / a["file"],
            opts=["--codec", "default", "--threads", "4"],
        )
        assert bundle(out, m, f"ref-{i}", tex) == expected, a["file"]
    # All 100 source/target profile pairs using a DDS-only selection.
    # General outputs preserve the source DDS header byte representation;
    # texture outputs may reconstruct the canonical 148-byte header.
    seed = {}
    texroot = fixtures / "texture"
    expected_pixels = inv(texroot, True)
    for profile in profiles:
        out, m = pack("seed-" + profile, profile, texroot, opts=["--codec", "default"])
        seed[profile] = out / m["archives"][0]["file"]
    for source in profiles:
        for target in profiles:
            label = f"convert-{source}-{target}"
            out, m = pack(label, target, seed[source], opts=["--codec", "default", "--threads", "2"])
            # Compare DDS pixel payload even for general outputs.
            assert bundle(out, m, label, True) == expected_pixels, label
    # Exact-cap splitting across every profile: select stored data so the
    # largest single member fits, but combined members exceed the cap.
    for profile in profiles:
        tex = texture(profile)
        folder = fixtures / ("texture" if tex else "general")
        limit = 800000 if tex else 80000
        out, m = pack(
            "split-" + profile, profile, folder, opts=["--split-bytes", str(limit), "--share", "no"]
        )
        assert len(m["archives"]) >= 2 and all(a["size"] <= limit for a in m["archives"])
        assert bundle(out, m, "split-" + profile, tex) == inv(folder, tex)
    # Verify precedence, masks, direct roots and exclusion behavior explicitly.
    out, m = pack("reverse", "fo4", ops / "overlay", ops / "base")
    assert bundle(out, m, "reverse")["meshes/one.nif"] == inv(ops / "base")["meshes/one.nif"]
    out, m = pack(
        "exclude",
        "fo4",
        ops / "base",
        ops / "overlay",
        opts=["--include", "*.NIF,*.HKX,*.PEX", "--exclude", "meshes/two.*"],
    )
    assert set(bundle(out, m, "exclude")) == {"meshes/one.nif", "meshes/new.nif", "scripts/a.pex"}
    out, m = pack(
        "file-root", "fo4", ops / "single/meshes/file.nif", opts=["--file-root", str(ops / "single")]
    )
    assert set(bundle(out, m, "file-root")) == {"meshes/file.nif"}
    # failure cases must leave no output and no staging directory.
    pack("bad-codec", "fo4", ops / "base", opts=["--codec", "lz4"], ok=False)
    pack("bad-flags", "fo4", ops / "base", opts=["--af", "0x83"], ok=False)
    pack("empty", "fo4", ops / "base", opts=["--include", "*.none"], ok=False)
    pack("too-small", "fo4", ops / "base", opts=["--split-bytes", "8"], ok=False)
    pack("legacy-cap", "tes4", ops / "base", opts=["--split-gib", "3"], ok=False)
    pack("bad-dds", "fo4dds", ops / "base", ok=False)
    malformed = t / "broken.ba2"
    malformed.write_bytes(b"BTDX")
    pack("malformed", "fo4", malformed, ok=False)
    bad = t / "unsafe-input"
    bad.mkdir()
    (bad / "CON.txt").write_bytes(b"bad")
    pack("unsafe", "fo4", bad, ok=False)
    bad2 = t / "duplicate-input"
    bad2.mkdir()
    (bad2 / "A.txt").write_bytes(b"a")
    (bad2 / "a.txt").write_bytes(b"b")
    if len(list(bad2.iterdir())) == 2:
        pack("duplicate", "fo4", bad2, ok=False)
    bad3 = t / "symlink-input"
    bad3.mkdir()
    (bad3 / "link").symlink_to(malformed)
    pack("symlink", "fo4", bad3, ok=False)
    c1 = t / "collision1"
    c2 = t / "collision2"
    c1.mkdir()
    c2.mkdir()
    (c1 / "meshes").write_bytes(b"file")
    (c2 / "meshes").mkdir()
    (c2 / "meshes/a.nif").write_bytes(b"child")
    pack("collision", "fo4", c1, c2, ok=False)
    before = sha(t / "merged/test.ba2")
    call(
        sys.executable,
        manage,
        "--bin-dir",
        bin_dir,
        "--profile",
        "fo4",
        "--output",
        t / "merged",
        "--name",
        "test.ba2",
        ops / "base",
        ok=False,
    )
    assert sha(t / "merged/test.ba2") == before
    assert not list(t.glob(".sevenbsa-manage-*"))
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(results, indent=2) + "\n")
    print(
        f"PASS: {len(results)} successful workflows; 8 saved BSArch operations, 95 repacks, 100 conversions, 10 split tests, precedence/masks/direct input and negative tests"
    )
