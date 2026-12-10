#!/usr/bin/env python3
"""Exercise all recorded BSArch codec/share/thread requests and BSA flags
through the public management command (not merely the native test adapter)."""

import json, hashlib, subprocess, sys, tempfile
from pathlib import Path

src = Path(__file__).resolve().parents[1]
bin_dir = Path(sys.argv[1]).resolve()
fixture = src / "tests/fixtures/bsarch_all_formats"
m = json.loads((fixture / "manifest.json").read_text())
requests = json.loads((fixture / "requests.json").read_text())


def sha(p):
    with p.open("rb") as f:
        return hashlib.file_digest(f, "sha256").hexdigest()


with tempfile.TemporaryDirectory(prefix="bethesda-workflow-options-") as tmp:
    t = Path(tmp)
    results = []
    by_key = {}

    def test(
        case,
        profile,
        method,
        share,
        mt,
        reject,
        reference_size=None,
        reference_sha=None,
        reference_header=None,
        flags=None,
    ):
        tex = profile.endswith("dds")
        folder = fixture / ("texture" if tex else "general")
        name = "out.ba2" if profile.startswith(("fo4", "sf1")) else "out.bsa"
        output = t / case
        args = [
            sys.executable,
            str(src / "tools/archive_manage.py"),
            "--bin-dir",
            str(bin_dir),
            "--profile",
            profile,
            "--codec",
            method,
            "--share",
            share,
            "--threads",
            "4" if mt == "yes" else "1",
            "--output",
            str(output),
            "--name",
            name,
        ]
        if flags:
            args.extend(["--af", flags[0], "--ff", flags[1]])
        args.append(str(folder))
        p = subprocess.run(args, capture_output=True, text=True, timeout=60)
        result = {
            "case": case,
            "profile": profile,
            "method": method,
            "share": share,
            "mt": mt,
            "flags": flags,
            "expected_reject": reject,
            "exit": p.returncode,
            "reference_size": reference_size,
            "reference_sha256": reference_sha,
        }
        assert bool(p.returncode) == reject, (case, p.stdout, p.stderr)
        if reject:
            assert not output.exists()
            result["error"] = p.stderr.strip()
        else:
            arc = output / name
            manifest = json.loads((output / "manifest.json").read_text())
            expected = {
                k: [v["payload_size"], v["payload_sha256"]]
                for k, v in m["input_manifests"]["texture" if tex else "general"].items()
            }
            assert {k: v["identity"][:2] for k, v in manifest["members"].items()} == expected
            digest = sha(arc)
            size = arc.stat().st_size
            assert digest == manifest["archives"][0]["sha256"]
            with arc.open("rb") as f:
                header = f.read(36)
            ref = bytes.fromhex(reference_header)
            if profile != "tes3":
                assert header[:8] == ref[:8], case
            if profile in ("tes4", "fo3", "fnv", "tes5", "sse"):
                assert header[12:16] == ref[12:16] and header[32:36] == ref[32:36], case
            result.update(size=size, sha256=digest, header=header.hex(), members=len(expected))
            if not flags:
                key = (profile, method, share)
                if key in by_key:
                    assert by_key[key] == digest, case
                by_key[key] = digest
            import shutil

            shutil.rmtree(output)
        results.append(result)

    for i, r in enumerate(requests):
        test(
            f"matrix-{i}",
            r["profile"],
            r["method"],
            r["share"],
            r["mt"],
            not r["exists"],
            r.get("size"),
            r.get("sha256"),
            r.get("header"),
        )
    flags = [r for r in m["cases"] if r.get("flags")]
    for i, r in enumerate(flags):
        test(
            f"flags-{i}",
            r["profile"],
            r["method"],
            r["share"],
            "yes",
            False,
            r["reference_size"],
            r["reference_sha256"],
            r["reference_header"],
            r["flags"],
        )
    assert not list(t.glob(".sevenbsa-manage-*"))
    if len(sys.argv) > 2:
        Path(sys.argv[2]).write_text(json.dumps(results, indent=2) + "\n")
    print(
        f"PASS: {len(requests)} codec/share/thread requests and {len(flags)} BSA flag cases; {sum(not r['expected_reject'] for r in results)} successful outputs; all thread pairs deterministic"
    )
