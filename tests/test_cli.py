#!/usr/bin/env python3
"""Exercise the complete documented BSArch CLI through the actual public front end.

Uses the captured 200-request reference matrix + 51 flags, and new workflows.
Optional fresh BSArch comparison: BUILD EVIDENCE WINE BSARCH.
"""

import collections, hashlib, json, os, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = Path(sys.argv[1]).resolve()
CLI = ROOT / "tools/sevenbsa.py"
F = ROOT / "tests/fixtures/bsarch_all_formats"
M = json.loads((F / "manifest.json").read_text())
REQ = json.loads((F / "requests.json").read_text())
PROFILES = ("tes3", "tes4", "fo3", "fnv", "tes5", "sse", "fo4", "fo4dds", "sf1", "sf1dds")
EVIDENCE = Path(sys.argv[2]) if len(sys.argv) > 2 else None
FRESH = len(sys.argv) > 4
if FRESH:
    WINE, BS = map(lambda p: Path(p).resolve(), sys.argv[3:5])
if EVIDENCE:
    EVIDENCE.mkdir(parents=True, exist_ok=True)
sys.path.insert(0, str(ROOT / "tools"))
from archive_manage import identity
from sevenbsa import publish


def ext(profile):
    return ".ba2" if profile.startswith(("fo4", "sf1")) else ".bsa"


def inv(path, texture=False):
    return {
        p.relative_to(path).as_posix().lower(): identity(p, texture) for p in path.rglob("*") if p.is_file()
    }


def digest(p):
    return hashlib.sha256(p.read_bytes()).hexdigest()


def win(p):
    return "Z:" + str(p.resolve()).replace("/", "\\")


rows = []


def run(label, args, ok=True, cwd=None):
    r = subprocess.run([str(x) for x in args], capture_output=True, timeout=90, cwd=cwd)
    if EVIDENCE:
        (EVIDENCE / (label + ".log")).write_bytes(r.stdout + r.stderr)
    assert (r.returncode == 0) == ok, (label, r.returncode, r.stdout[-1000:], r.stderr[-1000:])
    return r


def cli(label, args, ok=True, cwd=None):
    return run(label, [sys.executable, CLI, *args, "--bin-dir", BIN], ok, cwd)


def native(label, args, ok=True):
    return run(label, [BIN / "sevenbsa_extract", *args], ok)


def bs(label, args, ok=True, cwd=None):
    return run(label, [WINE, BS, *args], ok, cwd)


with tempfile.TemporaryDirectory(prefix="b7-cli-") as td:
    t = Path(td)
    matrix = t / "matrix"
    matrix.mkdir()
    serial = {}

    def check(i, r, flags=None):
        profile = r["profile"]
        texture = profile.endswith("dds")
        source = F / ("texture" if texture else "general")
        arc = matrix / (f"{i}" + ext(profile))
        method = r["method"]
        share = r["share"]
        mt = r.get("mt", "yes")
        label = f"matrix-{i}"
        opts = ["-" + profile, "-share:" + share, "-mt:" + mt, "--threads", "4" if mt == "yes" else "1"]
        if method != "store":
            opts += ["-z" if method == "default" else "-z:" + method]
        if flags:
            opts += ["-af:" + flags[0], "-ff:" + flags[1]]
        expect = r.get("exists", True)
        cli(label, ["pack", source, arc, *opts], expect)
        row = {
            "case": label,
            "profile": profile,
            "method": method,
            "share": share,
            "mt": mt,
            "flags": flags,
            "accepted": expect,
        }
        if expect:
            assert arc.is_file()
            out = matrix / "decode"
            native(label + "-read", ["extract", arc, out, 2, 512])
            assert inv(out, texture) == inv(source, texture)
            hdr = bytes.fromhex(r.get("header", r.get("reference_header")))
            data = arc.read_bytes()[:36]
            if profile != "tes3":
                assert data[:8] == hdr[:8]
            if profile in ("tes4", "fo3", "fnv", "tes5", "sse"):
                assert data[12:16] == hdr[12:16] and data[32:36] == hdr[32:36]
            d = digest(arc)
            key = (profile, method, share)
            if not flags:
                if key in serial:
                    assert serial[key] == d
                serial[key] = d
            row.update(
                sha256=d,
                size=arc.stat().st_size,
                members=len(inv(out, texture)),
                reference_size=r.get("size", r.get("reference_size")),
                reference_sha256=r.get("sha256", r.get("reference_sha256")),
            )
            shutil.rmtree(out)
            arc.unlink()
        else:
            assert not arc.exists()
        rows.append(row)

    for i, r in enumerate(REQ):
        check(i, r)
    flags = [r for r in M["cases"] if r.get("flags")]
    for i, r in enumerate(flags):
        check(i + len(REQ), r, r["flags"])
    print("matrix", len(REQ), len(flags), "accepted", sum(r["accepted"] for r in rows), flush=True)
    # Fresh all-profile workflow coverage through the exact public CLI. Test archive
    # + folder + direct-file, masks, list/dump, default/existing-dir extraction,
    # explicit replacement, in-place repacking, store conversion and fresh BSArch.
    for profile in PROFILES:
        texture = profile.endswith("dds")
        w = t / profile
        w.mkdir()
        base = w / "source base"
        shutil.copytree(F / ("texture" if texture else "general"), base)
        over = w / "source overlay"
        over.mkdir()
        d = "textures" if texture else "meshes"
        (over / d).mkdir()
        target = over / d / ("a.dds" if texture else "a.nif")
        if texture:
            shutil.copyfile(base / "textures/c.dds", target)
        else:
            target.write_bytes(b"changed" * 231)
        loose = base / d / ("b.dds" if texture else "b.nif")
        suffix = ext(profile)
        seed = w / ("seed" + suffix)
        result = w / ("result" + suffix)
        opts = ["-" + profile, "-z", "-mt:no", "-split:0"]
        expected = {**inv(base, texture), **inv(over, texture)}
        cli(profile + "-seed", ["pack", base, seed, *opts])
        cli(profile + "-merge", ["pack", str(seed) + "+" + str(over) + "+" + str(loose), result, *opts])
        out = w / "existing"
        out.mkdir()
        (out / "unrelated.txt").write_text("keep")
        (out / d).mkdir()
        (out / d / target.name).write_bytes(b"old")
        before = (out / d / target.name).read_bytes()
        cli(profile + "-protect", ["unpack", result, out, "-mt:no"], False)
        assert (out / d / target.name).read_bytes() == before and len(list(out.rglob("*"))) == 3
        cli(profile + "-replace", ["unpack", result, out, "--replace", "-mt:yes", "--threads", "4"])
        assert (out / "unrelated.txt").read_text() == "keep"
        (out / "unrelated.txt").unlink()
        assert inv(out, texture) == expected
        r = cli(profile + "-dump", [result, "-list", "-dump"])
        dump, _, listing = r.stdout.decode().partition("\n")
        meta = json.loads(dump)
        assert meta["members"] == len(expected) and len(listing.splitlines()) == len(expected)
        assert all("\t" in l for l in listing.splitlines())
        cli(profile + "-test", ["test", result])
        if meta["type"] == "BSA":
            assert (
                int(meta["archive_flags_hex"], 16) == meta["archive_flags"]
                and int(meta["file_flags_hex"], 16) == meta["file_flags"]
            )
        # In-place repack is safe because the original is read before publication.
        cli(profile + "-in-place", ["pack", result, result, "-" + profile, "--replace", "-mt:no", "-split:0"])
        out2 = w / "in-place"
        cli(profile + "-in-place-read", ["unpack", result, out2])
        assert inv(out2, texture) == expected
        masked = w / ("masked" + suffix)
        mask = target.name.upper()
        cli(profile + "-mask", ["pack", result, masked, "-" + profile, "-f:" + mask, "-mt:no"])
        maskedout = w / "masked"
        cli(profile + "-mask-read", ["unpack", masked, maskedout])
        assert inv(maskedout, texture) == {
            k: v for k, v in expected.items() if k.rsplit("/", 1)[-1] == target.name
        }
        default = w / "default"
        default.mkdir()
        arc = default / ("default" + suffix)
        shutil.copyfile(result, arc)
        cli(profile + "-default-unpack", ["unpack", arc, "-mt:no"])
        arc.unlink()
        assert inv(default, texture) == expected
        if FRESH:
            ref = w / ("bs" + suffix)
            bsource = win(seed) + "+" + win(over) + "+" + win(loose)
            bs(profile + "-bs-pack", ["pack", bsource, win(ref), *opts])
            out3 = w / "bs-read-ours"
            out3.mkdir()
            bs(profile + "-bs-extract", ["unpack", win(result), win(out3), "-mt:no"])
            assert inv(out3, texture) == expected
            out4 = w / "ours-read-bs"
            cli(profile + "-cross-read", ["unpack", ref, out4])
            assert inv(out4, texture) == expected
        rows.append({"case": "workflow-" + profile, "members": len(expected), "fresh_bsarch": FRESH})
        print("workflow", profile, len(expected), "PASS", flush=True)
    # basename masks with distinct directories, brackets, spaces, and mixed case
    w = t / "masks"
    w.mkdir()
    data = w / "data"
    names = [
        "meshes/a.nif",
        "meshes/sub/B.NIF",
        "docs/a.txt",
        "docs/b.txt",
        "docs/c.txt",
        "docs/noextension",
        "sound/x.wav",
    ]
    for n in names:
        p = data / n
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(n)
    for i, (mask, expected) in enumerate(
        [
            ("a.nif", {"meshes/a.nif"}),
            ("*.NIF", {"meshes/a.nif", "meshes/sub/b.nif"}),
            ("[ab].txt", {"docs/a.txt", "docs/b.txt"}),
            ("?.txt", {"docs/a.txt", "docs/b.txt", "docs/c.txt"}),
            ("*.nif, *.txt", {"meshes/a.nif", "meshes/sub/b.nif", "docs/a.txt", "docs/b.txt", "docs/c.txt"}),
            ("meshes\\*.nif", set()),
            ("*", set(n.lower() for n in names)),
        ]
    ):
        arc = w / f"mask{i}.ba2"
        cli(f"mask-{i}", ["pack", data, arc, "-fo4", "-f:" + mask, "-mt:no"], bool(expected))
        if expected:
            out = w / f"out{i}"
            cli(f"mask-read-{i}", ["unpack", arc, out])
            assert set(inv(out)) == expected
        if FRESH:
            ref = w / f"bs-mask{i}.ba2"
            bs(f"bs-mask-{i}", ["pack", win(data), win(ref), "-fo4", "-mt:no", "-f:" + mask], bool(expected))
            if expected:
                out = w / f"bs-mask-out{i}"
                cli(f"bs-mask-read-{i}", ["unpack", ref, out])
                assert set(inv(out)) == expected
        rows.append({"case": "mask-" + str(i), "members": len(expected), "fresh_bsarch": FRESH})
    # Precise split caps, direct output inside input dir, and literal plus path.
    w = t / "publish"
    w.mkdir()
    data = w / "source+literal"
    data.mkdir()
    (data / "meshes").mkdir()
    for i in range(3):
        (data / "meshes" / f"{i}.nif").write_bytes(bytes([i + 1]) * 256)
    arc = w / "split.ba2"
    cli("split", ["pack", "-", arc, "-fo4", "--source", data, "--split-bytes", "400", "-mt:no"])
    parts = sorted(w.glob("split*.ba2"))
    assert len(parts) == 3 and all(p.stat().st_size <= 400 for p in parts)
    merged = {}
    for i, p in enumerate(parts):
        out = w / f"part{i}"
        cli(f"split-read-{i}", ["unpack", p, out])
        merged.update(inv(out))
    assert merged == inv(data)
    inner = data / "inside.ba2"
    cli("inside", ["pack", "-", inner, "-fo4", "--source", data, "-mt:no"])
    cli("inside-replace", ["pack", "-", inner, "-fo4", "--source", data, "--replace", "-mt:no"])
    out = w / "inside-out"
    cli("inside-read", ["unpack", inner, out])
    assert len(inv(out)) == 3
    # Preflight rejects symlink, nested path conflict and case aliases without
    # modifying other destination files. Inject a commit failure to verify rollback.
    src = w / "staged"
    src.mkdir()
    (src / "a").write_bytes(b"new-a")
    (src / "b").write_bytes(b"new-b")
    dest = w / "dest"
    dest.mkdir()
    (dest / "a").write_bytes(b"old-a")
    (dest / "b").write_bytes(b"old-b")
    from unittest.mock import patch

    orig = os.replace

    def fail_once(a, b):
        if Path(a).name == "new-1":
            raise OSError("injected publish error")
        return orig(a, b)

    try:
        with patch("sevenbsa.os.replace", side_effect=fail_once):
            publish([(Path("a"), src / "a"), (Path("b"), src / "b")], dest, True)
    except OSError:
        pass
    else:
        raise AssertionError("missing failure")
    assert (
        (dest / "a").read_bytes() == b"old-a"
        and (dest / "b").read_bytes() == b"old-b"
        and len(list(dest.iterdir())) == 2
    )
    (dest / "link").symlink_to(src, target_is_directory=True)
    for rel in ["link/a", "A", "a/x"]:
        try:
            publish([(Path(rel), src / "a")], dest, True)
        except (ValueError, OSError):
            pass
        else:
            raise AssertionError("accepted unsafe destination " + rel)
    rows.append({"case": "publish-safety-and-splitting", "split_parts": len(parts), "rollback": True})
    if EVIDENCE:
        (EVIDENCE / "results.json").write_text(json.dumps(rows, indent=2) + "\n")
    print("PASS", len(rows), "rows", flush=True)
