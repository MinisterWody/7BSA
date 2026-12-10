"""End-to-end numeric DDS verification: all DDS fixture inputs plus pair/conversion.
Usage: test_dds_workflow.py BUILD [WINE BSARCH EVIDENCE]
"""

import hashlib, json, shutil, struct, subprocess, sys, tempfile
from pathlib import Path
from test_extended_dds import generate, compare, parsearc, dds

ROOT = Path(__file__).resolve().parents[1]


def main():
    build = Path(sys.argv[1]).resolve()
    ext = len(sys.argv) > 2
    if ext:
        wine, bs, ev = map(lambda x: Path(x).resolve(), sys.argv[2:5])
        ev.mkdir(parents=True, exist_ok=True)
    rows = []

    def run(label, args, ok=True, cwd=None):
        p = subprocess.run(
            list(map(str, args)), cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120
        )
        if ext:
            (ev / (label + ".log")).write_bytes(p.stdout)
        assert (p.returncode == 0) == ok, (label, p.returncode, p.stdout)

    def wp(p):
        return "Z:" + str(p).replace("/", "\\")

    with tempfile.TemporaryDirectory(prefix="b7-dds-workflow-") as tmp:
        t = Path(tmp)
        src = t / "data"
        manifest = generate(src)
        neg = t / "negative"
        (neg / "textures").mkdir(parents=True)
        for n in ("legacy_dxt2.dds", "legacy_dxt4.dds"):
            (src / "textures" / n).rename(neg / "textures" / n)
            del manifest[n]
        assert len(manifest) == 180

        def pack(label, profile, codec, source, ok=True, extra=()):
            out = t / label
            run(
                label,
                [
                    sys.executable,
                    ROOT / "tools/archive_manage.py",
                    "--bin-dir",
                    build,
                    "--profile",
                    profile,
                    "--codec",
                    codec,
                    "--name",
                    "pair" if profile.endswith("pair") else "archive.ba2",
                    "--output",
                    out,
                    "--threads",
                    4,
                    *extra,
                    *source,
                ],
                ok,
            )
            if not ok:
                assert not out.exists()
                return
            m = json.loads((out / "manifest.json").read_text())
            arc = next(out / a["file"] for a in m["archives"] if a["kind"] == "DX10")
            actual = parsearc(arc)
            compare(actual, manifest)
            for n, v in manifest.items():
                assert m["members"]["textures/" + n]["identity"] == [
                    v["size"],
                    v["sha"],
                    v["w"],
                    v["h"],
                    v["m"],
                    v["f"],
                    v["cube"],
                ]
            rows.append(
                {
                    "case": label,
                    "profile": profile,
                    "codec": codec,
                    "members": len(actual),
                    "archive_sha256": hashlib.sha256(arc.read_bytes()).hexdigest(),
                }
            )
            return arc

        a = pack("fo4-store", "fo4dds", "store", [src])
        pack("fo4-zlib", "fo4dds", "zlib", [src])
        pack("sf1-store", "sf1dds", "store", [src])
        pack("sf1-zlib", "sf1dds", "zlib", [src])
        pack("sf1-lz4", "sf1dds", "lz4", [src])
        pack("convert", "sf1dds", "lz4", [a])
        general = t / "general"
        general.mkdir()
        (general / "scripts").mkdir()
        (general / "scripts/test.pex").write_bytes(b"test" * 100)
        pack("pair", "fo4pair", "default", [general, src], extra=["--require-pair"])
        pack("invalid", "fo4dds", "store", [neg], False)
        if ext:
            # Fresh BSArch compressed numeric-only input, exact semantic payload comparison in both directions.
            small = t / "numeric"
            (small / "textures").mkdir(parents=True)
            numeric = {
                n: v
                for n, v in manifest.items()
                if n
                in {
                    "legacy_" + x + ".dds"
                    for x in ("r16f", "rg16f", "rgba16f", "r32f", "rg32f", "rgba32f", "rgba16", "rgba16s")
                }
            }
            assert len(numeric) == 8
            for n in numeric:
                shutil.copyfile(src / "textures" / n, small / "textures" / n)
            for profile in ("fo4dds", "sf1dds"):
                ref = t / (profile + "-ref.ba2")
                run(
                    profile + "-bs-pack",
                    [wine, bs, "pack", "numeric", wp(ref), "-" + profile, "-z", "-mt:no"],
                    cwd=t,
                )
                compare(parsearc(ref), numeric)
                out = t / (profile + "-read")
                run(profile + "-ours-read", [build / "sevenbsa_extract", "extract", ref, out])
                for n, v in numeric.items():
                    b = (out / "textures" / n).read_bytes()
                    assert hashlib.sha256(b[148:]).hexdigest() == v["sha"]
                ours = t / (profile + "-ours")
                run(
                    profile + "-ours-pack",
                    [
                        sys.executable,
                        ROOT / "tools/archive_manage.py",
                        "--bin-dir",
                        build,
                        "--profile",
                        profile,
                        "--codec",
                        "default",
                        "--name",
                        "numeric.ba2",
                        "--output",
                        ours,
                        small,
                    ],
                )
                compare(parsearc(ours / "numeric.ba2"), numeric)
                read = t / (profile + "-bs-read")
                read.mkdir()
                run(profile + "-bs-read", [wine, bs, "unpack", wp(ours / "numeric.ba2"), wp(read), "-mt:no"])
                for n, v in numeric.items():
                    b = (read / "textures" / n).read_bytes()
                    off = 148 if b[84:88] == b"DX10" else 128
                    assert hashlib.sha256(b[off:]).hexdigest() == v["sha"]
                rows.append({"case": profile + "-fresh-bsarch", "members": 8, "cross_extracted": 16})
    if ext:
        (ev / "dds-workflow.json").write_text(json.dumps(rows, indent=2) + "\n")
    print(
        "PASS 7 full 180-texture public workflow cases (1260 members), 2 unsupported inputs rejected"
        + ("; 32 fresh cross-extracted numeric DDS members" if ext else "")
    )


if __name__ == "__main__":
    main()
