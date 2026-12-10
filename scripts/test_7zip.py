"""End-to-end test of 7BSA.dll inside a real, unmodified 7-Zip console (7z.exe).

usage: python scripts/test_7zip.py SEVENZIP_DIR [--wine CMD]

SEVENZIP_DIR is a 7-Zip folder (7z.exe, 7z.dll) with Formats/7BSA.dll installed.
On Windows 7z.exe runs directly; elsewhere it runs through Wine (default command "wine").
Any 7BSA.ini in Formats/ is removed: the test writes its own.
"""

import hashlib, json, os, shutil, struct, subprocess, sys, tempfile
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

    # 3. Writing: each game entry, uncompressed, must be byte-identical to BSArch's output.
    for name, (ext, kind, prof, inp) in GAMES.items():
        arc = tmp / f"store-{prof}.{ext}"
        rc, log = sz("a", "-t" + name, "-mx=0", win(arc), "*", cwd=FIX / inp)
        cases = [
            c
            for c in M["cases"]
            if c["profile"] == prof and c["method"] == "store" and c["share"] == "yes" and not c["rejected"]
        ]
        got = hashlib.sha256(arc.read_bytes()).hexdigest() if arc.exists() else None
        if kind == "DX10":
            # The core has always written DX10 120 bytes smaller than BSArch (recorded in the
            # manifest as native_sha256); the plugin must produce exactly the core's bytes.
            check(
                rc == 0 and got in {c["native_sha256"] for c in cases},
                f"store byte-identical to core reference: {name} {header(arc) if arc.exists() else ''}",
            )
        else:
            check(
                rc == 0 and got in {c["reference_sha256"] for c in cases},
                f"store byte-identical to BSArch: {name} {header(arc) if arc.exists() else ''}",
            )
        roundtrip(arc, tmp / f"store-{prof}-x", inp, kind == "DX10", f"store round trip: {name}")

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
