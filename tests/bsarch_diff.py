"""Differential tests: 7BSA's BSArch-identical packing and unpacking against BSArch v1.1 itself.

record:  python tests/bsarch_diff.py record --bsarch BSArch.exe --wine WINE --tool sevenbsa_bsarch --work DIR
         Packs every case with BSArch (-mt:no) and with sevenbsa_bsarch, compares them, and writes
         BSArch's archive hashes to tests/fixtures/bsarch_reference.json. Needs Wine and BSArch.
check:   python tests/bsarch_diff.py check --tool sevenbsa_bsarch --work DIR
         Packs every case with sevenbsa_bsarch and compares with the recorded BSArch hashes, then
         unpacks each archive and compares every file with BSArch's unpacked output hashes.
"""

import argparse
import re
import hashlib
import json
import os
import shutil
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import bsarch_corpus  # noqa: E402

REFERENCE = HERE / "fixtures" / "bsarch_reference.json"

# (corpus, BSArch switches). Every switch set is packed once with -share:yes and once with -share:no.
CASES = []
for game, codecs in [
    ("tes3", [[]]),
    ("tes4", [[], ["-z"]]),
    ("fo3", [[], ["-z"]]),
    ("sse", [[], ["-z"]]),
    ("fo4", [[], ["-z"]]),
    ("sf1", [[], ["-z"], ["-z:lz4"]]),
]:
    for corpus in ["general", "many", "morrowind"]:
        for z in codecs:
            for share in ["yes", "no"]:
                if corpus != "general" and share == "no" and z:
                    continue
                CASES.append((corpus, [f"-{game}"] + z + [f"-share:{share}"]))
for game, codecs in [
    ("tes4", [["-z"]]),
    ("fo3", [[], ["-z"]]),
    ("sse", [[], ["-z"]]),
    ("tes3", [[]]),
    ("fo4", [["-z"]]),
    ("fo4dds", [[], ["-z"]]),
    ("sf1dds", [[], ["-z"], ["-z:zlib"]]),
]:
    for z in codecs:
        for share in ["yes", "no"]:
            CASES.append(("textures", [f"-{game}"] + z + [f"-share:{share}"]))
# 7-Zip update sequences (scripts/test_7zip.py): every step with 7-Zip's default settings (-z, share).
UPDATE_GAMES = {
    "upd": ["tes3", "tes4", "fo3", "sse", "fo4", "sf1"],
    "tupd": ["fo4dds", "sf1dds", "fo3", "sse"],
}
for prefix, games in UPDATE_GAMES.items():
    for step in ["base", "full", "mod", "ren", "del"]:
        for game in games:
            CASES.append(
                (f"{prefix}_{step}", [f"-{game}"] + ([] if game == "tes3" else ["-z"]) + ["-share:yes"])
            )
    for game in games:  # Add to Archive with level 0 (Store) and with share=off
        if game != "tes3":
            CASES.append((f"{prefix}_full", [f"-{game}", "-share:yes"]))
        CASES.append((f"{prefix}_full", [f"-{game}"] + ([] if game == "tes3" else ["-z"]) + ["-share:no"]))
for step in ["full", "mod", "ren", "del"]:
    CASES.append((f"upd3_{step}", ["-tes3", "-share:yes"]))
# Inputs BSArch refuses or treats specially.
for corpus, games in [
    ("err_baddds", ["fo4dds", "sf1dds", "fo4"]),
    ("err_xbox", ["fo4dds"]),
    ("err_unsupported", ["fo4dds"]),
    ("err_volume", ["fo4dds"]),
    ("err_array", ["sf1dds"]),
    ("err_short", ["fo4dds"]),
    ("err_root", ["tes3", "fo3", "fo4"]),
    ("err_longfolder", ["tes4", "fo4"]),
    ("err_longembed", ["fo3", "sse", "tes4"]),
]:
    for game in games:
        CASES.append((corpus, [f"-{game}"] + ([] if game == "tes3" else ["-z"]) + ["-share:yes"]))
# flag overrides
for sw in [
    ["-fo3", "-z", "-af:0x107"],
    ["-sse", "-z", "-af:0x3", "-ff:0x113"],
    ["-tes4", "-af:0x40", "-ff:0x2"],
    ["-fo3", "-af:0x80"],
]:
    CASES.append(("general", sw + ["-share:yes"]))
    CASES.append(("textures", sw + ["-share:yes"]))


# Archives made by other tools (Archive2, CAO, BSArch Pro, older 7BSA builds, hand-made edge
# cases): 7BSA must unpack exactly the files BSArch unpacks from them.
# bsa/step3/many105.bsa (100,000 files in one folder) is left out: BSArch under Wine needs hours for it.
FOREIGN = sorted(
    p.relative_to(HERE / "fixtures").as_posix()
    for p in (HERE / "fixtures").rglob("*")
    if p.suffix.lower() in (".bsa", ".ba2") and p.name != "many105.bsa"
)


def load_reference():
    """{case id: {"ok", "sha256", "size", "unpacked": {path: sha256}}}"""
    if not REFERENCE.exists():
        return {}
    raw = json.loads(REFERENCE.read_text())
    sets = raw["unpacked_sets"]
    out = {}
    for cid, e in list(raw["cases"].items()) + [
        ("unpack:" + k, v) for k, v in raw.get("foreign", {}).items()
    ]:
        e = dict(e)
        if "unpacked" in e:
            e["unpacked"] = sets[e["unpacked"]]
        out[cid] = e
    return out


def save_reference(reference):
    # Unpacked file lists repeat across cases: store each distinct list once.
    sets, cases, foreign = {}, {}, {}
    for cid, e in sorted(reference.items()):
        e = dict(e)
        if "unpacked" in e:
            key = hashlib.sha256(json.dumps(e["unpacked"], sort_keys=True).encode()).hexdigest()[:16]
            sets[key] = e["unpacked"]
            e["unpacked"] = key
        if cid.startswith("unpack:"):
            foreign[cid[len("unpack:") :]] = e
        else:
            cases[cid] = e
    REFERENCE.write_text(
        json.dumps(
            {
                "bsarch": "BSArch v1.1 x64 (2026-11-20 build), -mt:no",
                "cases": cases,
                "foreign": foreign,
                "unpacked_sets": sets,
            },
            indent=1,
            sort_keys=True,
        )
        + "\n"
    )


def case_id(corpus, switches):
    return corpus + "_" + "_".join(s.lstrip("-").replace(":", "-") for s in switches)


def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def tree_hashes(root):
    out = {}
    for p in sorted(Path(root).rglob("*")):
        if p.is_file():
            out[p.relative_to(root).as_posix().lower()] = sha(p)
    return out


def winpath(p):
    return "Z:" + str(Path(p).resolve()).replace("/", "\\")


def run_bsarch(args, wine, bsarch, cmd, src, dst, switches):
    r = subprocess.run(
        [wine, bsarch, cmd, winpath(src), winpath(dst)]
        + switches
        + (["-mt:no"] if cmd == "pack" else ["-mt:no"]),
        capture_output=True,
        text=True,
        errors="replace",
    )
    ok = r.returncode == 0 and "Error" not in r.stdout and Path(dst).exists()
    return ok, r.stdout + r.stderr


def run_tool(tool, cmd, src, dst, switches):
    r = subprocess.run(
        [tool, cmd, str(src), str(dst)] + switches, capture_output=True, text=True, errors="replace"
    )
    return r.returncode == 0, r.stdout + r.stderr


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("mode", choices=["record", "check"])
    ap.add_argument("--tool", required=True)
    ap.add_argument("--work", required=True)
    ap.add_argument("--bsarch")
    ap.add_argument("--wine")
    ap.add_argument("--only", default="")
    ap.add_argument("--threads", default="8")
    ap.add_argument("--extra", default="", help="more switches for the tool's pack/repack, e.g. -spool")
    ap.add_argument(
        "--repack",
        action="store_true",
        help="also repack each identical archive with the tool, with and without -copy (not Morrowind), "
        "and require BSArch's archive again; with -copy every file's stored data must be kept",
    )
    a = ap.parse_args()
    extra = a.extra.split()
    work = Path(a.work)
    work.mkdir(parents=True, exist_ok=True)
    corpora = {}
    for name in bsarch_corpus.CORPORA:
        data = work / name / "Data"
        if not data.exists():
            bsarch_corpus.write(work, name)
        corpora[name] = data

    reference = load_reference()
    failures = 0
    checked = 0
    for corpus, switches in CASES:
        cid = case_id(corpus, switches)
        if a.only and a.only not in cid:
            continue
        ext = ".ba2" if any(s in switches for s in ["-fo4", "-fo4dds", "-sf1", "-sf1dds"]) else ".bsa"
        mine = work / "out" / (cid + ".mine" + ext)
        mine.parent.mkdir(parents=True, exist_ok=True)
        if mine.exists():
            mine.unlink()
        ok_mine, log_mine = run_tool(
            a.tool, "pack", corpora[corpus], mine, switches + [f"-mt:{a.threads}"] + extra
        )
        entry = reference.get(cid)
        if a.mode == "record":
            theirs = work / "out" / (cid + ".bsarch" + ext)
            if theirs.exists():
                theirs.unlink()
            ok_theirs, log_theirs = run_bsarch(a, a.wine, a.bsarch, "pack", corpora[corpus], theirs, switches)
            entry = {"ok": ok_theirs}
            if ok_theirs:
                entry["sha256"] = sha(theirs)
                entry["size"] = theirs.stat().st_size
                unpacked = work / "unpack" / cid
                shutil.rmtree(unpacked, ignore_errors=True)
                unpacked.mkdir(parents=True)
                ok_u, log_u = run_bsarch(a, a.wine, a.bsarch, "unpack", theirs, unpacked, [])
                if not ok_u:
                    print(f"{cid}: BSArch unpack failed\n{log_u}")
                entry["unpacked"] = tree_hashes(unpacked)
            else:
                entry["error"] = [l for l in log_theirs.splitlines() if l.strip()][-1:]
            reference[cid] = entry
        checked += 1
        if entry is None:
            print(f"SKIP {cid}: no reference")
            continue
        if not entry["ok"]:
            if ok_mine:
                failures += 1
                print(f"FAIL {cid}: BSArch refused ({entry.get('error')}), 7BSA packed it")
            else:
                print(
                    f"ok   {cid}: both refuse ({log_mine.strip().splitlines()[-1] if log_mine.strip() else ''})"
                )
            continue
        if not ok_mine:
            failures += 1
            print(f"FAIL {cid}: 7BSA failed: {log_mine.strip()}")
            continue
        got = sha(mine)
        if got != entry["sha256"]:
            failures += 1
            print(f"FAIL {cid}: archive differs ({mine.stat().st_size} vs {entry['size']} bytes)")
            continue
        # Unpack with 7BSA and compare every file with BSArch's unpacked files.
        unpacked = work / "unpack_mine" / cid
        shutil.rmtree(unpacked, ignore_errors=True)
        unpacked.mkdir(parents=True)
        ok_u, log_u = run_tool(a.tool, "unpack", mine, unpacked, [])
        mine_tree = tree_hashes(unpacked) if ok_u else {}
        if mine_tree != entry["unpacked"]:
            failures += 1
            diff = sorted(set(mine_tree.items()) ^ set(entry["unpacked"].items()))
            print(f"FAIL {cid}: unpacked files differ: {diff[:6]} {log_u.strip()}")
            continue
        repacked = ""
        if a.repack and "-tes3" not in switches:
            bad = False
            for copy in ([], ["-copy"]):
                rp = work / "repack" / (cid + (".copy" if copy else ".plain") + ext)
                rp.parent.mkdir(parents=True, exist_ok=True)
                if rp.exists():
                    rp.unlink()
                ok_r, log_r = run_tool(
                    a.tool, "repack", mine, rp, switches + copy + [f"-mt:{a.threads}"] + extra
                )
                m = re.search(r"(\d+) files, \d+ shared, (\d+) copied", log_r)
                if not ok_r or sha(rp) != entry["sha256"]:
                    bad = True
                    print(f"FAIL {cid}: repack{' -copy' if copy else ''} differs: {log_r.strip()[-300:]}")
                elif copy and (not m or m.group(1) != m.group(2)):
                    bad = True
                    print(f"FAIL {cid}: repack -copy did not keep every file's data: {log_r.strip()}")
            if bad:
                failures += 1
                continue
            repacked = ", repacked identically (also with -copy)"
        print(f"ok   {cid}: {entry['size']} bytes, {len(entry['unpacked'])} files identical{repacked}")
    # Unpacking archives made by other tools.
    for rel in FOREIGN:
        cid = "unpack:" + rel
        if a.only and a.only not in cid:
            continue
        arc = HERE / "fixtures" / rel
        mine_dir = work / "foreign_mine" / rel
        shutil.rmtree(mine_dir, ignore_errors=True)
        mine_dir.mkdir(parents=True)
        ok_mine, log_mine = run_tool(a.tool, "unpack", arc, mine_dir, [])
        mine_tree = tree_hashes(mine_dir) if ok_mine else None
        if a.mode == "record":
            theirs = work / "foreign_bsarch" / rel
            shutil.rmtree(theirs, ignore_errors=True)
            theirs.mkdir(parents=True)
            ok_t, log_t = run_bsarch(a, a.wine, a.bsarch, "unpack", arc, theirs, [])
            reference[cid] = (
                {"ok": ok_t, "unpacked": tree_hashes(theirs)}
                if ok_t
                else {"ok": False, "error": [l for l in log_t.splitlines() if l.strip()][-1:]}
            )
        entry = reference.get(cid)
        checked += 1
        if entry is None:
            print(f"SKIP {cid}: no reference")
            continue
        if not entry["ok"]:
            print(
                f"ok   {cid}: BSArch cannot unpack it ({entry.get('error')}); 7BSA {'unpacks' if ok_mine else 'refuses'}"
            )
            continue
        if mine_tree != entry["unpacked"]:
            failures += 1
            diff = sorted(set((mine_tree or {}).items()) ^ set(entry["unpacked"].items()))
            print(f"FAIL {cid}: unpacked files differ: {diff[:6]} {log_mine.strip()[-200:]}")
            continue
        print(f"ok   {cid}: {len(entry['unpacked'])} files identical")
    if a.mode == "record":
        save_reference(reference)
    print(f"{checked} cases, {failures} failures")
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
