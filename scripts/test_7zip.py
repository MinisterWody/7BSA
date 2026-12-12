"""End-to-end test of 7BSA.dll inside a real, unmodified 7-Zip console (7z.exe).

usage: python scripts/test_7zip.py SEVENZIP_DIR [--wine CMD]

SEVENZIP_DIR is a 7-Zip folder (7z.exe, 7z.dll) with Formats/7BSA.dll installed.
On Windows 7z.exe runs directly; elsewhere it runs through Wine (default command "wine").
Any 7BSA.ini in Formats/ is removed: the test writes its own.
"""

import hashlib, json, os, shutil, struct, subprocess, sys, tempfile, time
from pathlib import Path

import argparse

ap = argparse.ArgumentParser()
ap.add_argument("sevenzip_dir")
ap.add_argument("--wine", default="wine")
args = ap.parse_args()
SZ = Path(args.sevenzip_dir).resolve()
SRC = Path(__file__).resolve().parents[1]
FIX = SRC / "tests/fixtures/bsarch_all_formats"
M = json.loads((FIX / "manifest.json").read_text())
LAUNCH = [] if os.name == "nt" else args.wine.split()
FAILS = []
PASSES = 0


def check(cond, what):
    global PASSES
    if cond:
        PASSES += 1
        print("PASS", what, flush=True)
    else:
        FAILS.append(what)
        print("FAIL", what, flush=True)


def win(p):
    p = Path(p).resolve()
    return str(p) if os.name == "nt" else "Z:" + str(p).replace("/", "\\")


def sz(*args, cwd=None, ok=True):
    p = subprocess.run([*LAUNCH, str(SZ / "7z.exe"), *args], cwd=cwd, capture_output=True, timeout=300)
    out = p.stdout.decode("utf-8", "replace") + p.stderr.decode("utf-8", "replace")
    if ok is not None and (p.returncode == 0) != ok:
        print(out)
    return p.returncode, out


GAMES = {
    # name: (extension, kind, BSArch profile, input set)
    "BA2 FO4/76 - Main": ("ba2", "GNRL", "fo4", "general"),
    "BA2 FO4/76 - Textures": ("ba2", "DX10", "fo4dds", "texture"),
    "BA2 Starfield - Main": ("ba2", "GNRL", "sf1", "general"),
    "BA2 Starfield - Textures": ("ba2", "DX10", "sf1dds", "texture"),
    "BSA FO3/NV, Skyrim LE": ("bsa", "BSA", "tes5", "general"),
    "BSA Morrowind": ("bsa", "TES3", "tes3", "general"),
    "BSA Oblivion": ("bsa", "BSA", "tes4", "general"),
    "BSA Skyrim SE/AE": ("bsa", "BSA", "sse", "general"),
}


def header(path):
    b = Path(path).read_bytes()[:40]
    if b[:4] == b"BTDX":
        return ("BTDX", struct.unpack("<I", b[4:8])[0], b[8:12].decode())
    if b[:4] == b"BSA\0":
        v, _, af = struct.unpack("<3I", b[4:16])
        ff = struct.unpack("<I", b[32:36])[0]
        return ("BSA", v, af, ff)
    if b[:4] == b"\0\1\0\0":
        return ("TES3",)
    return ("?", b[:8].hex())


def payloads(folder, texture):
    """Relative lowercase path -> (size, sha256) of payload (DDS header stripped for textures)."""
    out = {}
    for f in Path(folder).rglob("*"):
        if f.is_file():
            b = f.read_bytes()
            if texture and f.suffix.lower() == ".dds":
                b = b[148 if b[84:88] == b"DX10" else 128 :]
            out[f.relative_to(folder).as_posix().lower()] = (len(b), hashlib.sha256(b).hexdigest())
    return out


def expected(input_set, texture):
    exp = {}
    for p, e in M["input_manifests"][input_set].items():
        exp[p.lower()] = (e["payload_size"], e["payload_sha256"]) if texture else (e["size"], e["sha256"])
    return exp


def roundtrip(arc, out, input_set, texture, what):
    rc, log = sz("x", "-y", "-o" + win(out), win(arc))
    check(rc == 0 and payloads(out, texture) == expected(input_set, texture), what)


tmp = Path(tempfile.mkdtemp(prefix="7bsa-e2e-"))
try:
    ini = SZ / "Formats/7BSA.ini"
    if ini.exists():
        ini.unlink()

    # 1. Format registration: all 8 entries present and creatable.
    rc, info = sz("i")
    for name in GAMES:
        line = next((l for l in info.splitlines() if name in l), "")
        check(" C" in line[:12] and name in line, f"format listed + creatable: {name}")

    # 2. Reading: every BSArch reference archive (all games/versions) opens and extracts exactly.
    for i, a in enumerate(M["references"]):
        k = "DX10" if a["profile"].endswith("dds") else "TES3" if a["profile"] == "tes3" else "x"
        src = FIX / "reference" / a["file"]
        out = tmp / f"ref{i}"
        rc, log = sz("x", "-y", "-o" + win(out), win(src))
        inp = "texture" if k == "DX10" else "general"
        ok = rc == 0 and payloads(out, k == "DX10") == expected(inp, k == "DX10")
        if not ok:
            check(False, f"extract BSArch reference {a['profile']} {a['file']}")
    check(True, f"extracted all {len(M['references'])} BSArch reference archives (failures listed above)")

    # 3. BSArch identity. tests/fixtures/bsarch_reference.json holds the SHA-256 of the archives
    # BSArch v1.1 (-mt:no) packs from the generated test folders (tests/bsarch_corpus.py), and of
    # every file BSArch unpacks from them. With default settings 7-Zip must produce exactly those
    # archives (create, add, replace, rename, delete), and must unpack exactly those files.
    sys.path.insert(0, str(SRC / "tests"))
    import bsarch_corpus  # noqa: E402
    import bsarch_diff  # noqa: E402

    REF = bsarch_diff.load_reference()
    FORMAT = {
        "tes3": "BSA Morrowind",
        "tes4": "BSA Oblivion",
        "fo3": "BSA FO3/NV, Skyrim LE",
        "sse": "BSA Skyrim SE/AE",
        "fo4": "BA2 FO4/76 - Main",
        "fo4dds": "BA2 FO4/76 - Textures",
        "sf1": "BA2 Starfield - Main",
        "sf1dds": "BA2 Starfield - Textures",
    }
    corpora = tmp / "corpora"
    for name in bsarch_corpus.CORPORA:
        bsarch_corpus.write(corpora, name)

    def data(corpus):
        return corpora / corpus / "Data"

    def ref(corpus, game, z=True, share=True):
        switches = (
            [f"-{game}"] + (["-z"] if z and game != "tes3" else []) + [f"-share:{'yes' if share else 'no'}"]
        )
        return REF[bsarch_diff.case_id(corpus, switches)]

    def sha256(p):
        return hashlib.sha256(Path(p).read_bytes()).hexdigest() if Path(p).exists() else None

    def same_as_bsarch(arc, r, what):
        check(sha256(arc) == r["sha256"], f"{what}: byte-identical to BSArch")
        out = tmp / ("x-" + arc.name)
        shutil.rmtree(out, ignore_errors=True)
        rc, _ = sz("x", "-y", "-o" + win(out), win(arc))
        got = {f.relative_to(out).as_posix().lower(): sha256(f) for f in out.rglob("*") if f.is_file()}
        check(rc == 0 and got == r["unpacked"], f"{what}: unpacks to BSArch's files ({len(got)} files)")
        shutil.rmtree(out, ignore_errors=True)

    # 3a. Creating archives with no settings (7z.exe without -m) from every test folder.
    for corpus, games in [
        ("general", ["tes3", "tes4", "fo3", "sse", "fo4", "sf1"]),
        ("textures", ["fo4dds", "sf1dds", "fo3", "sse"]),
        ("many", ["tes3", "fo4", "sse"]),
        ("morrowind", ["tes3"]),
    ]:
        for game in games:
            fmt = FORMAT[game]
            arc = tmp / f"create-{corpus}-{game}.{'ba2' if fmt.startswith('BA2') else 'bsa'}"
            extra = ["-mfilter=off"] if game in ("fo4", "sf1") else []
            rc, _ = sz("a", "-t" + fmt, *extra, win(arc), "*", cwd=data(corpus))
            same_as_bsarch(arc, ref(corpus, game), f"create {corpus} as {fmt}")
            arc.unlink(missing_ok=True)

    # 3b. Add to Archive levels: 5 (Normal) = BSArch -z, 0 (Store) = BSArch without -z; share=off.
    for corpus, game in [
        ("upd_full", "fo4"),
        ("upd_full", "sse"),
        ("upd_full", "tes4"),
        ("tupd_full", "fo4dds"),
        ("tupd_full", "sf1dds"),
        ("upd_full", "sf1"),
        ("upd_full", "tes3"),
        ("tupd_full", "fo3"),
    ]:
        fmt = FORMAT[game]
        ext = "ba2" if fmt.startswith("BA2") else "bsa"
        for label, switches, r in [
            ("level 5", ["-mx=5"], ref(corpus, game)),
            ("level 0", ["-mx=0"], ref(corpus, game, z=False)),
            ("share=off", ["-mshare=off"], ref(corpus, game, share=False)),
        ]:
            arc = tmp / f"level-{game}-{label.replace(' ', '').replace('=', '')}.{ext}"
            rc, _ = sz("a", "-t" + fmt, "-mmt=3", *switches, win(arc), "*", cwd=data(corpus))
            same_as_bsarch(arc, r, f"{fmt} {label}")
            arc.unlink(missing_ok=True)

    # 3b2. Every compression level on every entry: each archive unpacks to BSArch's files; 0 and 5 are
    # BSArch's own archives; 6-9 (and 2-4 for zlib) are never bigger than the level below, 6-9 never
    # bigger than 5.
    for corpus, game in [
        ("upd_full", "fo4"),
        ("tupd_full", "fo4dds"),
        ("upd_full", "sf1"),
        ("tupd_full", "sf1dds"),
        ("upd_full", "sse"),
        ("tupd_full", "sse"),
        ("upd_full", "fo3"),
        ("upd_full", "tes4"),
        ("upd_full", "tes3"),
    ]:
        fmt = FORMAT[game]
        ext = "ba2" if fmt.startswith("BA2") else "bsa"
        extra = ["-mfilter=off"] if game in ("fo4", "sf1") else []
        sizes = {}
        for level in range(10):
            arc = tmp / f"lvl-{corpus}-{game}-{level}.{ext}"
            rc, _ = sz("a", "-t" + fmt, f"-mx={level}", *extra, win(arc), "*", cwd=data(corpus))
            what = f"{fmt} level {level} ({corpus})"
            if level in (0, 5):
                same_as_bsarch(arc, ref(corpus, game, z=level == 5), what)
            else:
                r = ref(corpus, game)
                out = tmp / ("x-" + arc.name)
                shutil.rmtree(out, ignore_errors=True)
                rc2, _ = sz("x", "-y", "-o" + win(out), win(arc))
                got = {f.relative_to(out).as_posix().lower(): sha256(f) for f in out.rglob("*") if f.is_file()}
                check(rc == 0 and rc2 == 0 and got == r["unpacked"], f"{what}: unpacks to BSArch's files")
                shutil.rmtree(out, ignore_errors=True)
            sizes[level] = arc.stat().st_size if arc.exists() else None
            arc.unlink(missing_ok=True)
        lz4 = game in ("sf1dds", "sse")  # levels 2-4 keep the lower levels' blocks only for zlib
        for level in (6, 7, 8, 9) if lz4 else (2, 3, 4, 6, 7, 8, 9):
            ok = sizes[level] is not None and sizes[level] <= sizes[level - 1] and (level < 6 or sizes[level] <= sizes[5])
            check(ok, f"{fmt} level {level} ({corpus}): {sizes[level]} bytes, level {level - 1} {sizes[level - 1]}, level 5 {sizes[5]}")

    # 3c. Changing an archive's contents: every step must give BSArch's archive of the new contents,
    # with 7BSA.ini [Update] CopyUnchanged=0 (the default: everything is compressed again) and with
    # CopyUnchanged=1 (files the update keeps keep their stored data). The archives here are made by
    # 7BSA in BSArch mode, so both must give the same bytes.
    for copy in (0, 1):
        ini.write_text(f"[Update]\r\nCopyUnchanged={copy}\r\n")
        for prefix, games, added, modified, renamed in [
            (
                "upd",
                ["tes3", "tes4", "fo3", "sse", "fo4", "sf1"],
                bsarch_corpus.UPD_ADDED,
                "meshes/ab.nif",
                ("meshes/AB2.nif", "meshes/renamed.nif"),
            ),
            (
                "tupd",
                ["fo4dds", "sf1dds", "fo3", "sse"],
                bsarch_corpus.TUPD_ADDED,
                "textures/armor/plate_n.dds",
                ("textures/rgb/bgra.dds", "textures/armor/renamed_d.dds"),
            ),
        ]:
            for game in games:
                fmt = FORMAT[game]
                # Morrowind archives store lower-case names: later steps see the old files that way.
                later = "upd3" if game == "tes3" else prefix
                arc = tmp / f"update-{prefix}-{game}.{'ba2' if fmt.startswith('BA2') else 'bsa'}"
                rc, _ = sz("a", "-t" + fmt, win(arc), "*", cwd=data(f"{prefix}_base"))
                same_as_bsarch(arc, ref(f"{prefix}_base", game), f"{fmt}: create (CopyUnchanged={copy})")
                rc, _ = sz("a", "-t" + fmt, win(arc), *added, cwd=data(f"{prefix}_full"))
                same_as_bsarch(arc, ref(f"{later}_full", game), f"{fmt}: add files (CopyUnchanged={copy})")
                # 7-Zip replaces a file only when it is newer than the archive.
                changed = data(f"{prefix}_mod") / modified
                os.utime(changed, (arc.stat().st_mtime + 60, arc.stat().st_mtime + 60))
                rc, _ = sz("u", "-t" + fmt, win(arc), modified, cwd=data(f"{prefix}_mod"))
                same_as_bsarch(
                    arc, ref(f"{later}_mod", game), f"{fmt}: replace a file (CopyUnchanged={copy})"
                )
                rc, _ = sz(
                    "rn", "-t" + fmt, win(arc), renamed[0].replace("/", "\\"), renamed[1].replace("/", "\\")
                )
                same_as_bsarch(arc, ref(f"{later}_ren", game), f"{fmt}: rename a file (CopyUnchanged={copy})")
                rc, _ = sz("d", "-t" + fmt, win(arc), *[p.replace("/", "\\") for p in added])
                same_as_bsarch(arc, ref(f"{later}_del", game), f"{fmt}: delete files (CopyUnchanged={copy})")
                # An archive packed without -z stays uncompressed when files are added.
                arc2 = tmp / f"update-store-{prefix}-{game}.{'ba2' if fmt.startswith('BA2') else 'bsa'}"
                rc, _ = sz("a", "-t" + fmt, "-mx=0", win(arc2), "*", cwd=data(f"{prefix}_base"))
                rc, _ = sz("a", "-t" + fmt, win(arc2), *added, cwd=data(f"{prefix}_full"))
                same_as_bsarch(
                    arc2,
                    ref(f"{later}_full", game, z=False),
                    f"{fmt}: add files to an uncompressed archive (CopyUnchanged={copy})",
                )
                arc.unlink(missing_ok=True)
                arc2.unlink(missing_ok=True)

    # 3d. CopyUnchanged=1 on archives made by other tools. Every file the update keeps must keep its
    # stored data exactly where that data has BSArch's layout (compressed exactly where BSArch
    # compresses, the same texture chunks), and get BSArch's data (as with CopyUnchanged=0) where it
    # doesn't. Both settings must unpack to the same files.
    def ba2_blobs(path):
        """Archive path -> per block: (compressed, start mip, end mip, stored bytes)."""
        b = Path(path).read_bytes()
        ver, kind, count, names_at = struct.unpack_from("<I4sIQ", b, 4)
        pos = {2: 32, 3: 36}.get(ver, 24)
        recs = []
        for _ in range(count):
            if kind == b"GNRL":
                off, packed, unpacked = struct.unpack_from("<QII", b, pos + 16)
                recs.append([(packed != 0, 0, 0, b[off : off + (packed or unpacked)])])
                pos += 36
            else:
                chunks = b[pos + 13]
                pos += 24
                rec = []
                for _ in range(chunks):
                    off, packed, unpacked, first, last = struct.unpack_from("<QIIHH", b, pos)
                    rec.append((packed != 0, first, last, b[off : off + (packed or unpacked)]))
                    pos += 24
                recs.append(rec)
        out, p = {}, names_at
        for rec in recs:
            (n,) = struct.unpack_from("<H", b, p)
            out[b[p + 2 : p + 2 + n].decode("latin-1").replace("\\", "/").lower()] = rec
            p += 2 + n
        return out

    def tree(folder):
        return {f.relative_to(folder).as_posix().lower(): sha256(f) for f in folder.rglob("*") if f.is_file()}

    added_dir = tmp / "foreign-added"
    (added_dir / "misc").mkdir(parents=True, exist_ok=True)
    (added_dir / "misc" / "added by 7bsa.txt").write_bytes(b"added by the end-to-end test\r\n" * 100)
    (added_dir / "textures" / "added").mkdir(parents=True, exist_ok=True)
    shutil.copy(
        SRC
        / "tests/fixtures/dx10/source_primary"
        / next(
            f.relative_to(SRC / "tests/fixtures/dx10/source_primary")
            for f in sorted((SRC / "tests/fixtures/dx10/source_primary").rglob("*.dds"))
        ),
        added_dir / "textures" / "added" / "added.dds",
    )
    for rel, fmt, new in [
        ("parity/full_gnrl/archive2_v8_default_gnrl.ba2", "BA2 FO4/76 - Main", "misc\\added by 7bsa.txt"),
        ("parity/full_gnrl/cao_7_fo4ng_v8_gnrl.ba2", "BA2 FO4/76 - Main", "misc\\added by 7bsa.txt"),
        ("parity/full_gnrl/bethesda7z_core_v8_gnrl.ba2", "BA2 FO4/76 - Main", "misc\\added by 7bsa.txt"),
        ("dx10/archive2_v8_dx10_primary.ba2", "BA2 FO4/76 - Textures", "textures\\added\\added.dds"),
        ("dx10/archive2_v8_dx10_raw.ba2", "BA2 FO4/76 - Textures", "textures\\added\\added.dds"),
        ("dx10/bethesda7z_v8_dx10_primary.ba2", "BA2 FO4/76 - Textures", "textures\\added\\added.dds"),
        ("bsa/bsarchpro/pro103.bsa", "BSA Oblivion", "misc\\added by 7bsa.txt"),
        ("bsa/bsarchpro/pro104.bsa", "BSA FO3/NV, Skyrim LE", "misc\\added by 7bsa.txt"),
        ("bsa/bsarchpro/pro105.bsa", "BSA Skyrim SE/AE", "misc\\added by 7bsa.txt"),
    ]:
        src = SRC / "tests/fixtures" / rel
        results = {}
        for copy in (0, 1):
            ini.write_text(f"[Update]\r\nCopyUnchanged={copy}\r\n")
            arc = tmp / f"foreign{copy}-{src.name}"
            shutil.copy(src, arc)
            rc, log = sz("a", "-t" + fmt, win(arc), new, cwd=added_dir)
            out = tmp / f"foreign{copy}-x-{src.name}"
            shutil.rmtree(out, ignore_errors=True)
            rc2, _ = sz("x", "-y", "-o" + win(out), win(arc))
            results[copy] = (rc, rc2, arc, tree(out) if rc2 == 0 else None)
        (rc0, x0, a0, t0), (rc1, x1, a1, t1) = results[0], results[1]
        check(
            rc0 == 0 and rc1 == 0 and x0 == 0 and x1 == 0 and t0 == t1 and t0,
            f"{rel}: add a file with CopyUnchanged=0 and =1, same files unpacked ({len(t0 or {})})",
        )
        if src.suffix == ".ba2" and t0 == t1 and t0:
            old_b, b0, b1 = ba2_blobs(src), ba2_blobs(a0), ba2_blobs(a1)
            kept = rebuilt = wrong = 0
            for name, rec in old_b.items():
                # BSArch's layout: the blocks CopyUnchanged=0 wrote (compressed where, which mips).
                same_layout = len(rec) == len(b0[name]) and all(c[:3] == d[:3] for c, d in zip(rec, b0[name]))
                if same_layout and b1[name] == rec:
                    kept += 1
                elif not same_layout and b1[name] == b0[name]:
                    rebuilt += 1
                else:
                    wrong += 1
            check(
                wrong == 0 and kept > 0,
                f"{rel}: CopyUnchanged=1 kept the stored data of the {kept} files in BSArch's layout, "
                f"gave the other {rebuilt} BSArch's data ({wrong} wrong)",
            )
        a0.unlink(missing_ok=True)
        a1.unlink(missing_ok=True)

    # 3e. Standard output can't seek: the packer spools the data first and must give the same bytes.
    for corpus, game in [("upd_full", "fo4"), ("tupd_full", "fo4dds"), ("upd_full", "sse")]:
        fmt = FORMAT[game]
        arc = tmp / f"stdout-{game}.{'ba2' if fmt.startswith('BA2') else 'bsa'}"
        p = subprocess.run(
            [*LAUNCH, str(SZ / "7z.exe"), "a", "-t" + fmt, "-so", "-an", "*"],
            cwd=data(corpus),
            capture_output=True,
            timeout=300,
        )
        arc.write_bytes(p.stdout)
        same_as_bsarch(arc, ref(corpus, game), f"{fmt}: create on standard output")
        arc.unlink(missing_ok=True)
    ini.unlink()

    # 3f. BSArch's folder rules for files added from disk. BSArch never packs some file types from a
    # folder (.esp, .ba2, Thumbs.db, .psd, ...), and it names files from the game folders down, so
    # picking the mod's folder or a Data folder itself must give the archive of its contents.
    junk = [
        "MyMod.esp",
        "MyMod - Main.ba2",
        "meshes/backup.bak",
        "meshes/ref.JPG",
        "meshes/model.blend",
        "scripts/old.tmp",
        "textures/armor/Thumbs.db",
        "textures/src.psd",
        "interface/notes.docx",
    ]

    def with_junk(corpus, folder):
        shutil.copytree(data(corpus), folder)
        for j in junk:
            (folder / j).parent.mkdir(parents=True, exist_ok=True)
            (folder / j).write_bytes(b"not for the archive " + j.encode())

    for corpus, game in [
        ("upd_full", "fo4"),
        ("tupd_full", "fo4dds"),
        ("upd_full", "sf1"),
        ("tupd_full", "sf1dds"),
        ("upd_full", "sse"),
        ("tupd_full", "fo3"),
        ("upd_full", "tes4"),
        ("upd_full", "tes3"),
    ]:
        fmt = FORMAT[game]
        ext = "ba2" if fmt.startswith("BA2") else "bsa"
        base = tmp / f"rules-{game}"
        with_junk(corpus, base / "MyMod")
        shutil.copytree(base / "MyMod", base / "Data")
        extra = ["-mfilter=off"] if game in ("fo4", "sf1") else []
        for label, cwd, item in [
            ("mod folder picked", base, "MyMod"),
            ("Data folder picked", base, "Data"),
            ("mod folder contents", base / "MyMod", "*"),
        ]:
            arc = base / f"{label.replace(' ', '-')}.{ext}"
            rc, _ = sz("a", "-t" + fmt, *extra, win(arc), item, cwd=cwd)
            same_as_bsarch(arc, ref(corpus, game), f"{fmt}: {label}, skipped file types left out")
        shutil.rmtree(base, ignore_errors=True)
    main = "-tBA2 FO4/76 - Main"
    base = tmp / "rules-update"
    with_junk("upd_full", base / "MyMod")
    # "Delete files after compression" deletes the packed files and leaves the skipped ones.
    shutil.copytree(base / "MyMod", base / "sdel" / "MyMod")
    arc = base / "sdel.ba2"
    rc, _ = sz("a", main, "-mfilter=off", "-sdel", win(arc), "MyMod", cwd=base / "sdel")
    left = sorted(f.relative_to(base / "sdel" / "MyMod").as_posix() for f in (base / "sdel").rglob("*") if f.is_file())
    check(rc == 0 and left == sorted(junk), f"-sdel deletes the packed files only (left: {left})")
    same_as_bsarch(arc, ref("upd_full", "fo4"), "-sdel archive")
    # Adding the mod folder again after a change: its files replace the archive's files of the same
    # names, giving the archive of the changed folder.
    arc, fresh = base / "update.ba2", base / "fresh.ba2"
    sz("a", main, "-mfilter=off", win(arc), "*", cwd=base / "MyMod")
    os.utime(arc, (time.time() - 86400 * 400,) * 2)
    with open(base / "MyMod/meshes/ab.nif", "ab") as f:
        f.write(b"changed")
    rc, _ = sz("a", main, "-mfilter=off", win(arc), "MyMod", cwd=base)
    sz("a", main, "-mfilter=off", win(fresh), "*", cwd=base / "MyMod")
    _, listing = sz("l", "-slt", win(arc))
    check(
        rc == 0 and sha256(arc) == sha256(fresh) and "MyMod\\" not in listing,
        "adding the mod folder to its archive replaces the files it holds",
    )
    # Adding only a skipped file type changes nothing.
    shutil.copy(arc, base / "before.ba2")
    os.utime(arc, (time.time() - 86400 * 400,) * 2)
    (base / "psd/meshes").mkdir(parents=True)
    (base / "psd/meshes/notes.psd").write_bytes(b"psd")
    rc, _ = sz("a", main, win(arc), "meshes", cwd=base / "psd")
    check(rc == 0 and sha256(arc) == sha256(base / "before.ba2"), "adding only a .psd leaves the archive as it was")
    # A loose file next to the game folders: BSArch refuses ("File is missing the folder part").
    (base / "MyMod/readme.txt").write_text("read me")
    arc = base / "loose.ba2"
    rc, log = sz("a", main, "-mfilter=off", win(arc), "MyMod", cwd=base, ok=False)
    check(rc != 0 and "A7BA0004" in log and not arc.exists(), "a loose file in the picked mod folder is refused")
    shutil.rmtree(base, ignore_errors=True)

    # 4. Writing with default compression: correct version/flags, exact round trip.
    want = {
        "BA2 FO4/76 - Main": ("BTDX", 1, "GNRL"),
        "BA2 FO4/76 - Textures": ("BTDX", 1, "DX10"),
        "BA2 Starfield - Main": ("BTDX", 2, "GNRL"),
        "BA2 Starfield - Textures": ("BTDX", 3, "DX10"),
        "BSA FO3/NV, Skyrim LE": ("BSA", 104, 0x97),
        "BSA Morrowind": ("TES3",),
        "BSA Oblivion": ("BSA", 103, 0x697),
        "BSA Skyrim SE/AE": ("BSA", 105, 0x97),
    }
    for name, (ext, kind, prof, inp) in GAMES.items():
        arc = tmp / f"def-{prof}.{ext}"
        rc, log = sz("a", "-t" + name, "-mmt=4", win(arc), "*", cwd=FIX / inp)
        h = header(arc) if arc.exists() else None
        check(rc == 0 and h is not None and h[: len(want[name])] == want[name], f"default header {name}: {h}")
        roundtrip(arc, tmp / f"def-{prof}-x", inp, kind == "DX10", f"default round trip: {name}")
    # 5. Starfield codec switch via Parameters.
    arc = tmp / "sf-main-lz4.ba2"
    rc, _ = sz("a", "-tBA2 Starfield - Main", "-mm=lz4", win(arc), "*", cwd=FIX / "general")
    check(rc == 0 and header(arc) == ("BTDX", 3, "GNRL"), "Starfield Main m=lz4 -> v3")
    roundtrip(arc, tmp / "sf-main-lz4-x", "general", False, "Starfield Main v3 round trip")
    arc = tmp / "sf-tex-zlib.ba2"
    rc, _ = sz("a", "-tBA2 Starfield - Textures", "-mm=zlib", win(arc), "*", cwd=FIX / "texture")
    check(rc == 0 and header(arc) == ("BTDX", 2, "DX10"), "Starfield Textures m=zlib -> v2")
    roundtrip(arc, tmp / "sf-tex-zlib-x", "texture", True, "Starfield Textures v2 round trip")

    # 6. Main/Textures pair from one mixed mod folder.
    mod = tmp / "mod"
    shutil.copytree(FIX / "general", mod)
    shutil.copytree(FIX / "texture", mod, dirs_exist_ok=True)
    for game in ["FO4/76", "Starfield"]:
        tag = game.split("/")[0]
        main, tex = tmp / f"{tag} - Main.ba2", tmp / f"{tag} - Textures.ba2"
        rc1, _ = sz("a", f"-tBA2 {game} - Main", win(main), "*", cwd=mod)
        rc2, _ = sz("a", f"-tBA2 {game} - Textures", win(tex), "*", cwd=mod)
        sz("x", "-y", "-o" + win(tmp / f"{tag}-main-x"), win(main))
        sz("x", "-y", "-o" + win(tmp / f"{tag}-tex-x"), win(tex))
        pm = payloads(tmp / f"{tag}-main-x", False)
        pt = payloads(tmp / f"{tag}-tex-x", True)
        check(rc1 == 0 and pm == expected("general", False), f"{game} Main = everything except .dds")
        check(rc2 == 0 and pt == expected("texture", True), f"{game} Textures = only .dds")
    # filter=off puts everything given into the Main archive.
    arc = tmp / "nofilter.ba2"
    rc, _ = sz("a", "-tBA2 FO4/76 - Main", "-mfilter=off", win(arc), "*", cwd=mod)
    sz("x", "-y", "-o" + win(tmp / "nofilter-x"), win(arc))
    check(
        rc == 0
        and len(payloads(tmp / "nofilter-x", False))
        == len(expected("general", False)) + len(expected("texture", False)),
        "filter=off keeps .dds files in Main",
    )
    # Textures on a folder with no .dds: fails, leaves no archive behind.
    arc = tmp / "empty-tex.ba2"
    rc, log = sz("a", "-tBA2 FO4/76 - Textures", win(arc), "*", cwd=FIX / "general", ok=False)
    check(
        rc != 0 and not arc.exists(),
        f"Textures with no .dds fails cleanly (rc={rc}, leftover={arc.exists()})",
    )
    print("   7-Zip message:", " | ".join(l for l in log.splitlines() if l.strip())[-300:])
    # BSA games keep every file (no split).
    arc = tmp / "sse-mixed.bsa"
    rc, _ = sz("a", "-tBSA Skyrim SE/AE", win(arc), "*", cwd=mod)
    sz("x", "-y", "-o" + win(tmp / "sse-mixed-x"), win(arc))
    check(
        rc == 0
        and len(payloads(tmp / "sse-mixed-x", False))
        == len(expected("general", False)) + len(expected("texture", False)),
        "BSA entries keep .dds files",
    )

    # 7. Properties the stock Add to Archive dialog sends.
    arc = tmp / "dialogprops.ba2"
    rc, log = sz(
        "a",
        "-tBA2 FO4/76 - Main",
        "-mx=9",
        "-mmt=8",
        "-mmemuse=p50",
        "-mtm=on",
        "-mtc=off",
        "-mta=off",
        "-mtp=1",
        win(arc),
        "*",
        cwd=FIX / "general",
    )
    check(rc == 0, "dialog properties accepted (x, mt, memuse %, tm/tc/ta/tp)")
    arc = tmp / "dialogprops2.ba2"
    rc, log = sz("a", "-tBA2 FO4/76 - Main", "-mmemuse=1g", win(arc), "*", cwd=FIX / "general")
    check(rc == 0, "memuse as size accepted")
    arc = tmp / "badparam.ba2"
    rc, log = sz("a", "-tBA2 FO4/76 - Main", "-mnotathing=1", win(arc), "*", cwd=FIX / "general", ok=False)
    check(rc != 0 and not arc.exists(), "unknown parameter rejected")

    # 8. Updating existing next-gen archives keeps their version, and adds .dds files as given.
    for src, kind in [
        (SRC / "tests/fixtures/parity/full_gnrl/archive2_v8_default_gnrl.ba2", "GNRL"),
        (SRC / "tests/fixtures/dx10/archive2_v8_dx10_primary.ba2", "DX10"),
    ]:
        arc = tmp / ("upd-" + src.name)
        shutil.copy(src, arc)
        rc0, before = sz("l", "-slt", win(arc))
        n0 = before.count("\nPath = ")
        add = FIX / ("texture" if kind == "DX10" else "general")
        newfile = "textures/c.dds" if kind == "DX10" else "meshes/a.nif"
        # add under a new name so it is a genuine addition
        stage = tmp / f"stage-{kind}"
        (stage / Path(newfile).parent).mkdir(parents=True, exist_ok=True)
        tgt = stage / Path(newfile).parent / ("added_" + Path(newfile).name)
        shutil.copy(add / newfile, tgt)
        # 7-Zip's console picks the first format matching ".ba2" for updates, so name the type.
        rc, log = sz(
            "u",
            "-tBA2 FO4/76 - " + ("Textures" if kind == "DX10" else "Main"),
            win(arc),
            tgt.relative_to(stage).as_posix(),
            cwd=stage,
        )
        rc2, after = sz("l", "-slt", win(arc))
        check(
            rc == 0 and header(arc)[1] == 8 and after.count("\nPath = ") == n0 + 1,
            f"update v8 {kind}: version kept, file added ({n0} -> {after.count(chr(10)+'Path = ')})",
        )
        rc3, _ = sz("t", win(arc))
        check(rc3 == 0, f"7-Zip Test passes on updated v8 {kind}")
    # Adding a .dds into an existing Main archive is not filtered.
    arc = tmp / "upd-main.ba2"
    shutil.copy(tmp / "FO4 - Main.ba2", arc)
    rc, _ = sz("u", "-tBA2 FO4/76 - Main", win(arc), "textures/c.dds", cwd=FIX / "texture")
    rc2, after = sz("l", win(arc))
    check(rc == 0 and "c.dds" in after, "update of existing Main archive adds .dds as given")

    # 10. Failures report a searchable 7BSA error code ("Error #A7BA00xx"; README "Error codes").
    def expect_code(code, what, *args, cwd=FIX / "general", arc=None):
        target = arc or tmp / f"err-{code}.ba2"
        before = hashlib.sha256(target.read_bytes()).hexdigest() if target.exists() else None
        rc, log = sz(*args[:-1], win(target), args[-1], cwd=cwd, ok=False)
        after = hashlib.sha256(target.read_bytes()).hexdigest() if target.exists() else None
        check(rc != 0 and f"Error #{code}" in log and after == before, f"error {code}: {what}")

    # A mesh dropped into an existing texture archive: refused, archive unchanged.
    tex_arc = tmp / "err-tex.ba2"
    shutil.copy(tmp / "FO4 - Textures.ba2", tex_arc)
    expect_code(
        "A7BA0001",
        "non-.dds file into a texture archive",
        "u",
        "-tBA2 FO4/76 - Textures",
        "meshes/a.nif",
        arc=tex_arc,
    )
    expect_code(
        "A7BA0001",
        "Textures with filter=off on a mixed folder",
        "a",
        "-tBA2 FO4/76 - Textures",
        "-mfilter=off",
        "*",
        cwd=mod,
    )
    expect_code("A7BA0003", "Textures on a folder without .dds", "a", "-tBA2 FO4/76 - Textures", "*")
    bad = tmp / "baddds"
    (bad / "textures").mkdir(parents=True)
    (bad / "textures" / "broken.dds").write_bytes(b"DDS " + b"\x00" * 60)
    expect_code(
        "A7BA0002", "invalid .dds into a texture archive", "a", "-tBA2 FO4/76 - Textures", "*", cwd=bad
    )
    uni = tmp / "unicode"
    (uni / "meshes").mkdir(parents=True)
    (uni / "meshes" / "t\u00ebst.nif").write_bytes(b"x" * 100)
    expect_code(
        "A7BA0004", "non-ASCII name with the default ASCII encoding", "a", "-tBA2 FO4/76 - Main", "*", cwd=uni
    )
    expect_code(
        "A7BA000C",
        "codec not valid for the archive version",
        "a",
        "-tBSA Skyrim SE/AE",
        "-mm=zlib",
        "*",
        arc=tmp / "err-codec.bsa",
    )
    # Deleting every file: BSArch can't write an archive without files; the archive stays as it was.
    emptied = tmp / "err-emptied.bsa"
    sz("a", "-tBSA Skyrim SE/AE", win(emptied), "*", cwd=FIX / "general")
    expect_code(
        "A7BA0003", "deleting every file from an archive", "d", "-tBSA Skyrim SE/AE", "*", arc=emptied
    )
    # A file outside any folder can't go into a BSA or BA2 (BSArch: "File is missing the folder part").
    loose = tmp / "loose"
    loose.mkdir()
    (loose / "root.nif").write_bytes(b"x" * 100)
    expect_code("A7BA0004", "file outside any folder", "a", "-tBA2 FO4/76 - Main", "*", cwd=loose)
    expect_code("A7BA0010", "unknown Parameters option", "a", "-tBA2 FO4/76 - Main", "-mnotathing=1", "*")
    expect_code(
        "A7BA0011",
        "invalid Parameters value",
        "a",
        "-tBA2 FO4/76 - Textures",
        "-mchunks=9",
        "*",
        cwd=FIX / "texture",
    )
    expect_code("A7BA0012", "option not valid for this entry", "a", "-tBA2 FO4/76 - Main", "-maf=1", "*")
    expect_code("A7BA0013", "conflicting options", "a", "-tBA2 FO4/76 - Main", "-mld=9", "*")

    # 9. 7BSA.ini hides entries from Add to Archive; hidden games still open and extract.
    ini.write_text(
        "[Add to Archive]\nFallout4Main=1\nFallout4Textures=1\nStarfieldMain=0\nStarfieldTextures=0\n"
        "Fallout3NV_SkyrimLE=0\nMorrowind=0\nOblivion=0\nSkyrimSE=0\n"
    )
    rc, info = sz("i")
    for name in GAMES:
        line = next((l for l in info.splitlines() if name in l), "")
        creatable = " C" in line[:12]
        check(
            bool(line) and creatable == name.startswith("BA2 FO4"),
            f"ini: {name} {'shown' if creatable else 'hidden'}",
        )
    arc = tmp / "hidden.bsa"
    rc, _ = sz("a", "-tBSA Skyrim SE/AE", win(arc), "*", cwd=FIX / "general", ok=False)
    check(rc != 0 and not arc.exists(), "ini: hidden entry cannot create")
    rc, _ = sz("x", "-y", "-o" + win(tmp / "hidden-x"), win(tmp / "def-sse.bsa"))
    check(
        rc == 0 and payloads(tmp / "hidden-x", False) == expected("general", False),
        "ini: hidden game still extracts",
    )
    arc = tmp / "shown.ba2"
    rc, _ = sz("a", "-tBA2 FO4/76 - Main", win(arc), "*", cwd=FIX / "general")
    check(rc == 0, "ini: shown entry still creates")
    ini.write_text("; comments only\n")
    rc, info = sz("i")
    check(
        all(" C" in next((l for l in info.splitlines() if n in l), "")[:12] for n in GAMES),
        "ini without keys: everything shown",
    )
    ini.unlink()
finally:
    shutil.rmtree(tmp, ignore_errors=True)

print(f"\n{PASSES} passed, {len(FAILS)} failed")
for f in FAILS:
    print("  FAILED:", f)
sys.exit(1 if FAILS else 0)
