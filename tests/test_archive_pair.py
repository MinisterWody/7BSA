#!/usr/bin/env python3
"""Pair routing, provenance, split, atomic publication and codec matrix regression.
Uses the actual C++ pack/extract executables. No proprietary game data needed."""

import hashlib
import itertools
import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

root = Path(__file__).resolve().parents[1]
bin_dir = Path(sys.argv[1]).resolve()
manage = root / "tools/archive_manage.py"
fixtures = root / "tests/fixtures/bsarch_all_formats"
oracle = json.loads((fixtures / "manifest.json").read_text())
exe = ".exe" if sys.platform == "win32" else ""
extract = bin_dir / ("sevenbsa_extract" + exe)


def digest(path):
    with path.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


def inv(path, texture):
    entries = {}
    for p in path.rglob("*"):
        if p.is_file():
            b = p.read_bytes()
            if texture:
                assert b[:4] == b"DDS "
                b = b[148 if b[84:88] == b"DX10" else 128 :]
            entries[p.relative_to(path).as_posix().lower()] = (len(b), hashlib.sha256(b).hexdigest())
    return entries


def invoke(args, ok=True):
    r = subprocess.run([str(x) for x in args], capture_output=True, text=True, timeout=120)
    assert (r.returncode == 0) == ok, (args, r.returncode, r.stdout, r.stderr)
    return r


with tempfile.TemporaryDirectory(prefix="b7-pair-test-") as tmp:
    t = Path(tmp)
    results = []
    negative = []
    general = fixtures / "general"
    textures = fixtures / "texture"
    expected_g = {
        p: (v["payload_size"], v["payload_sha256"]) for p, v in oracle["input_manifests"]["general"].items()
    }
    expected_t = {
        p: (v["payload_size"], v["payload_sha256"]) for p, v in oracle["input_manifests"]["texture"].items()
    }

    def pack(label, profile, *sources, opts=(), ok=True):
        out = t / label
        stem = "Combined" if profile.endswith("pair") else "single.ba2"
        r = invoke(
            [
                sys.executable,
                manage,
                "--bin-dir",
                bin_dir,
                "--profile",
                profile,
                "--output",
                out,
                "--name",
                stem,
                *opts,
                *sources,
            ],
            ok,
        )
        if not ok:
            assert not out.exists(), label
            assert not list(t.glob(".sevenbsa-manage-*")), label
            negative.append({"case": label, "stderr": r.stderr.strip()})
            return
        m = json.loads((out / "manifest.json").read_text())
        for a in m["archives"]:
            p = out / a["file"]
            assert p.stat().st_size == a["size"] and digest(p) == a["sha256"]
            with p.open("rb") as f:
                h = f.read(12)
            assert h[:4] == b"BTDX" and int.from_bytes(h[4:8], "little") == a["version"]
            assert h[8:12].decode() == a["kind"]
        results.append(
            {
                "case": label,
                "profile": profile,
                "members": len(m["members"]),
                "archives": [{k: v for k, v in a.items() if k != "paths"} for a in m["archives"]],
                "groups": m["groups"],
            }
        )
        return out, m

    def readback(out, m):
        groups = {"GNRL": {}, "DX10": {}}
        for i, a in enumerate(m["archives"]):
            d = t / "readback"
            invoke([extract, "extract", out / a["file"], d, 4, 512])
            data = inv(d, a["kind"] == "DX10")
            assert set(data) == set(a["paths"])
            assert not set(groups[a["kind"]]) & set(data)
            groups[a["kind"]].update(data)
            shutil.rmtree(d)
        return groups

    # Compare every pair of supported codec selections with standalone outputs.
    # Both sharing modes and serial/parallel execution.
    baseline = {}
    matrix = 0
    for target, methods in [
        ("fo4", ("store", "default", "zlib")),
        ("sf1", ("store", "default", "zlib", "lz4")),
    ]:
        for share, threads in itertools.product(("yes", "no"), ("1", "4")):
            for profile, folder in [(target, general), (target + "dds", textures)]:
                for method in methods:
                    o, m = pack(
                        f"single-{profile}-{method}-{share}-{threads}",
                        profile,
                        folder,
                        opts=["--codec", method, "--share", share, "--threads", threads],
                    )
                    assert readback(o, m)["DX10" if profile.endswith("dds") else "GNRL"] == (
                        expected_t if profile.endswith("dds") else expected_g
                    )
                    baseline[profile, method, share, threads] = m["archives"][0]["sha256"]
            for mc, tc in itertools.product(methods, repeat=2):
                o, m = pack(
                    f"matrix-{target}-{mc}-{tc}-{share}-{threads}",
                    target + "pair",
                    general,
                    textures,
                    opts=[
                        "--main-codec",
                        mc,
                        "--texture-codec",
                        tc,
                        "--share",
                        share,
                        "--threads",
                        threads,
                        "--require-pair",
                    ],
                )
                assert readback(o, m) == {"GNRL": expected_g, "DX10": expected_t}
                for a in m["archives"]:
                    method = tc if a["kind"] == "DX10" else mc
                    assert a["sha256"] == baseline[a["profile"], method, share, threads]
                matrix += 1
    # Use existing BSArch archives as input, rather than relying on own writer.
    references = {
        p: next(fixtures / "reference" / a["file"] for a in oracle["references"] if a["profile"] == p)
        for p in ("fo4", "fo4dds", "sf1", "sf1dds")
    }
    for target in ("fo4", "sf1"):
        for source in ("fo4", "sf1"):
            o, m = pack(
                f"archive-{source}-{target}",
                target + "pair",
                references[source],
                references[source + "dds"],
                opts=["--codec", "default", "--require-pair"],
            )
            assert readback(o, m) == {"GNRL": expected_g, "DX10": expected_t}
    # General archive containing a DDS under textures must stay GNRL.
    g = t / "general-dds"
    (g / "textures").mkdir(parents=True)
    shutil.copyfile(textures / "textures/a.dds", g / "textures/vanilla.dds")
    (g / "interface").mkdir()
    shutil.copyfile(textures / "textures/b.dds", g / "interface/ui.dds")
    go, gm = pack("general-dds-archive", "fo4", g)
    ga = go / gm["archives"][0]["file"]
    o, m = pack("provenance", "fo4pair", ga, textures, opts=["--codec", "default", "--require-pair"])
    assert readback(o, m) == {"GNRL": inv(g, False), "DX10": expected_t}
    # Same path in different kinds, later source wins once across the pair.
    h = t / "collision-dds"
    (h / "textures").mkdir(parents=True)
    shutil.copyfile(textures / "textures/a.dds", h / "textures/a.dds")
    ho, hm = pack("conflict-archive", "fo4", h)
    ha = ho / hm["archives"][0]["file"]
    o, m = pack("cross-kind-later-texture", "fo4pair", ha, textures)
    assert readback(o, m) == {"GNRL": {}, "DX10": expected_t}
    assert m["overrides"][0]["old_kind"] == "GNRL" and m["overrides"][0]["new_kind"] == "DX10"
    o, m = pack("cross-kind-later-main", "fo4pair", textures, ha)
    assert readback(o, m) == {
        "GNRL": inv(h, False),
        "DX10": {k: v for k, v in expected_t.items() if k != "textures/a.dds"},
    }
    pack("cross-kind-strict", "fo4pair", ha, textures, opts=["--conflicts", "error"], ok=False)
    o, m = pack("identical-strict", "fo4pair", textures, textures, opts=["--conflicts", "error"])
    assert readback(o, m)["DX10"] == expected_t and len(m["overrides"]) == len(expected_t)
    assert all(x["identical"] for x in m["overrides"])
    # Loose override, direct file and masks.
    o, m = pack("loose-main", "fo4pair", textures, opts=["--loose-routing", "main"])
    assert readback(o, m) == {"GNRL": inv(textures, False), "DX10": {}}
    o, m = pack(
        "direct-file",
        "fo4pair",
        general / "meshes/a.nif",
        textures / "textures/c.dds",
        opts=["--require-pair"],
    )
    assert readback(o, m) == {
        "GNRL": {"meshes/a.nif": expected_g["meshes/a.nif"]},
        "DX10": {"textures/c.dds": expected_t["textures/c.dds"]},
    }
    o, m = pack(
        "mask",
        "fo4pair",
        general,
        textures,
        opts=["--include", "*.nif,*.dds", "--exclude", "*/b.*", "--require-pair"],
    )
    assert readback(o, m) == {
        "GNRL": {"meshes/a.nif": expected_g["meshes/a.nif"]},
        "DX10": {k: v for k, v in expected_t.items() if k != "textures/b.dds"},
    }
    o, m = pack("main-only", "fo4pair", general)
    assert readback(o, m) == {"GNRL": expected_g, "DX10": {}}
    # Test split of both groups with distinct caps.
    o, m = pack(
        "texture-split", "fo4pair", general, textures, opts=["--split-bytes", "800000", "--share", "no"]
    )
    assert m["groups"] == {"GNRL": len(expected_g), "DX10": len(expected_t)}
    assert len([a for a in m["archives"] if a["kind"] == "DX10"]) >= 2
    assert all(a["size"] <= 800000 for a in m["archives"])
    assert readback(o, m) == {"GNRL": expected_g, "DX10": expected_t}
    o, m = pack(
        "main-split",
        "fo4pair",
        general,
        textures,
        opts=["--split-bytes", "80000", "--share", "no", "--texture-codec", "default"],
    )
    assert len([a for a in m["archives"] if a["kind"] == "GNRL"]) >= 2
    assert all(a["size"] <= 80000 for a in m["archives"])
    assert readback(o, m) == {"GNRL": expected_g, "DX10": expected_t}
    # Rejection and rollback after the first group can already be produced.
    pack("missing-textures", "fo4pair", general, opts=["--require-pair"], ok=False)
    pack("bad-main-codec", "fo4pair", general, textures, opts=["--main-codec", "lz4"], ok=False)
    pack("bad-texture-codec", "sf1pair", general, textures, opts=["--texture-codec", "lz4f"], ok=False)
    pack("bad-flags", "fo4pair", general, textures, opts=["--af", "3"], ok=False)
    pack("bad-single-option", "fo4", general, opts=["--require-pair"], ok=False)
    pack("empty", "fo4pair", general, textures, opts=["--include", "*.missing"], ok=False)
    pack(
        "oversize-texture-after-main",
        "fo4pair",
        general,
        textures,
        opts=["--split-bytes", "200000"],
        ok=False,
    )
    bad = t / "bad"
    (bad / "textures").mkdir(parents=True)
    (bad / "textures/bad.dds").write_bytes(b"not DDS")
    pack("invalid-dds", "fo4pair", general, bad, ok=False)
    pack("bad-routing", "fo4pair", general, opts=["--loose-routing", "textures"], ok=False)
    # Existing output is untouched.
    before = {p.name: digest(p) for p in o.iterdir()}
    invoke(
        [
            sys.executable,
            manage,
            "--bin-dir",
            bin_dir,
            "--profile",
            "fo4pair",
            "--output",
            o,
            "--name",
            "Combined",
            general,
            textures,
        ],
        False,
    )
    assert before == {p.name: digest(p) for p in o.iterdir()}
    assert not list(t.glob(".sevenbsa-manage-*"))
    report = {
        "matrix_pairs": matrix,
        "standalone_baselines": len(baseline),
        "successful_cases": len(results),
        "negative_cases": len(negative) + 1,
        "cases": results,
        "rejected": negative,
    }
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(report, indent=2) + "\n")
    print(
        f"PASS: {matrix} pair matrix cases; {len(baseline)} standalone baselines; {len(results)} total successes; {len(negative)+1} negative cases"
    )
