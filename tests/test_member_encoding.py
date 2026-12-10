#!/usr/bin/env python3
"""Strict member encodings: all ten profiles, 3 encodings, store/default; independent names/hashes."""

import hashlib, json, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

src = Path(__file__).resolve().parents[1]
bin_dir = Path(sys.argv[1]).resolve()
exe = ".exe" if sys.platform == "win32" else ""
extract = bin_dir / ("sevenbsa_extract" + exe)
pack = bin_dir / ("sevenbsa_pack_backend" + exe)
profiles = ["tes3", "tes4", "fo3", "fnv", "tes5", "sse", "fo4", "fo4dds", "sf1", "sf1dds"]
names = {
    "cp1252": ["café", "straße", "€uro", "Étage", "œuvre"],
    "cp1250": ["żółć", "Łódź", "český", "őrség", "€uro"],
    "utf8": ["日本語", "тест", "emoji😀", "é", "é"],
}
fixture = src / "tests/fixtures/bsarch_all_formats/texture/textures/c.dds"


def run(args, ok=True):
    p = subprocess.run(list(map(str, args)), capture_output=True, timeout=120)
    assert (p.returncode == 0) == ok, (args, p.returncode, p.stdout, p.stderr)
    return p


def inv(root, tex=False):
    out = {}
    for f in root.rglob("*"):
        if f.is_file():
            data = f.read_bytes()
            if tex:
                data = data[148 if data[84:88] == b"DX10" else 128 :]
            out[f.relative_to(root).as_posix()] = (len(data), hashlib.sha256(data).hexdigest())
    return out


def tes3(entries):
    names = bytearray()
    offsets = []
    records = bytearray()
    data = bytearray()
    for path, payload in entries:
        offsets.append(len(names))
        names += path + b"\0"
        records += struct.pack("<II", len(payload), len(data))
        data += payload
    return (
        struct.pack("<III", 0x100, 12 * len(entries) + len(names), len(entries))
        + records
        + b"".join(struct.pack("<I", x) for x in offsets)
        + names
        + b"\0" * (8 * len(entries))
        + data
    )


def legacy_hash(stem, ext=b"", signed=False):
    if not stem:
        return 0

    def roll(s):
        h = 0
        for c in s:
            h = (h * 0x1003F + (c - 256 if signed and c >= 128 else c)) & 0xFFFFFFFF
        return h

    lo = (stem[0] << 24) | (len(stem) << 16) | stem[-1]
    if len(stem) > 2:
        lo |= stem[-2] << 8
    lo |= {b".kf": 0x80, b".nif": 0x8000, b".dds": 0x8080, b".wav": 0x80000000}.get(ext, 0)
    return (((roll(stem[1:-2]) + roll(ext)) & 0xFFFFFFFF) << 32) | lo


with tempfile.TemporaryDirectory(prefix="b7-encoding-") as tmp:
    t = Path(tmp)
    rows = []
    bad = []
    for encoding, files in names.items():
        for profile in profiles:
            tex = profile.endswith("dds")
            root = t / "input"
            directory = (
                root
                / ("textures" if tex else "meshes")
                / ("répertoire" if encoding == "cp1252" else "folder")
            )
            directory.mkdir(parents=True)
            for i, n in enumerate(files):
                p = directory / (n + (".dds" if tex else ".txt"))
                if tex:
                    shutil.copyfile(fixture, p)
                else:
                    p.write_bytes((n.encode("utf8") + b"\0") * (i + 1))
            expected = inv(root, tex)
            for codec in ("store", "default"):
                out = t / "packed"
                name = "test.ba2" if profile.startswith(("fo4", "sf1")) else "test.bsa"
                args = [
                    sys.executable,
                    src / "tools/archive_manage.py",
                    "--bin-dir",
                    bin_dir,
                    "--profile",
                    profile,
                    "--encoding",
                    encoding,
                    "--codec",
                    codec,
                    "--threads",
                    4,
                    "--output",
                    out,
                    "--name",
                    name,
                    root,
                ]
                run(args)
                a = out / name
                dest = t / "read"
                for threads in (1, 4):
                    run([extract, "extract", a, dest, threads, 512, encoding])
                    assert inv(dest, tex) == expected
                    shutil.rmtree(dest)
                raw = json.loads(run([extract, "dump", a]).stdout)
                actual = {x["path"].replace("\\", "/").encode("latin1") for x in raw["entries"]}
                assert actual == {n.encode(encoding) for n in expected}
                if raw["type"] == "BSA":
                    signed = raw["version"] == 103
                    for entry in raw["entries"]:
                        path = entry["path"].replace("/", "\\").encode("latin1")
                        folder, file = path.rsplit(b"\\", 1)
                        stem, ext = file.rsplit(b".", 1)
                        assert entry["folder_hash"] == legacy_hash(folder, signed=signed)
                        assert entry["file_hash"] == legacy_hash(stem, b"." + ext, signed)
                rows.append(
                    {
                        "profile": profile,
                        "encoding": encoding,
                        "codec": codec,
                        "members": len(expected),
                        "bytes": a.stat().st_size,
                        "sha256": hashlib.sha256(a.read_bytes()).hexdigest(),
                    }
                )
                shutil.rmtree(out)
            shutil.rmtree(root)
    # Explicitly convert a CP1250 archive to UTF-8.
    root = t / "input"
    root.mkdir()
    (root / "meshes").mkdir()
    (root / "meshes/żółć.txt").write_bytes(b"content")

    def manage(out, encoding, source, source_encoding=None):
        args = [
            sys.executable,
            src / "tools/archive_manage.py",
            "--bin-dir",
            bin_dir,
            "--profile",
            "fo4",
            "--output",
            out,
            "--name",
            "test.ba2",
            "--encoding",
            encoding,
        ]
        if source_encoding:
            args += ["--source-encoding", source_encoding]
        return run([*args, source])

    manage(t / "legacy", "cp1250", root)
    manage(t / "utf8", "utf8", t / "legacy/test.ba2", "cp1250")
    run([extract, "extract", t / "utf8/test.ba2", t / "converted", 4, 512, "utf8"])
    assert inv(t / "converted") == inv(root)
    # No lossy conversion, dangerous names, malformed UTF-8 or undefined byte.
    for i, (encoding, entries) in enumerate(
        [
            ("ascii", [(b"a/caf\xe9.txt", b"x")]),
            ("cp1252", [(b"a/\x81.txt", b"x")]),
            ("cp1250", [(b"a/\x81.txt", b"x")]),
            ("utf8", [(b"a/\xc0\xaf.txt", b"x")]),
            ("utf8", [(b"a/\xed\xa0\x80.txt", b"x")]),
            ("utf8", [(b"a/\xf4\x90\x80\x80.txt", b"x")]),
            ("utf8", [(b"a/\xe2\x82.txt", b"x")]),
            ("cp1252", [(b"a/com\xb9.txt", b"x")]),
            ("utf8", [(b"a/conin$.txt", b"x")]),
            ("utf8", [(b"a/../evil", b"x")]),
            ("utf8", [(b"a/stra\xc3\x9fe.txt", b"x"), (b"a/strasse.txt", b"y")]),
            ("utf8", [(b"\xc3\x89/x.txt", b"x"), (b"\xc3\xa9/y.txt", b"y")]),
            ("utf8", [(b"\xc3\x89", b"x"), (b"\xc3\xa9/y.txt", b"y")]),
            ("cp1252", [(b"a/??.txt", b"x")]),
            ("utf8", [(b"a/\xc2\x85.txt", b"x")]),
        ]
    ):
        a = t / f"bad-{i}.bsa"
        a.write_bytes(tes3(entries))
        out = t / "bad-out"
        p = run([extract, "extract", a, out, 4, 512, encoding], False)
        assert not out.exists() and not list(t.glob(".sevenbsa-stage-*"))
        bad.append({"encoding": encoding, "case": i, "error": p.stderr.decode("utf8", "replace").strip()})
    # Output CP1252 cannot represent Polish names; no output directory published.
    for encoding in ("ascii", "cp1252"):
        out = t / "bad-pack"
        p = run(
            [
                sys.executable,
                src / "tools/archive_manage.py",
                "--bin-dir",
                bin_dir,
                "--profile",
                "fo4",
                "--encoding",
                encoding,
                "--output",
                out,
                "--name",
                "test.ba2",
                root,
            ],
            False,
        )
        assert not out.exists()
        bad.append(
            {
                "encoding": encoding,
                "case": "unrepresentable input",
                "error": p.stderr.decode("utf8", "replace").strip(),
            }
        )
    result = {
        "roundtrip_archives": len(rows),
        "independent_extractions": len(rows) * 2,
        "payload_checks": sum(x["members"] for x in rows) * 2,
        "encoding_conversion": 1,
        "negative_cases": bad,
        "archives": rows,
    }
    print(json.dumps(result, ensure_ascii=True, indent=2))
