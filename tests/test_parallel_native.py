"""Verify deterministic parallel creation against the serial native writer.

All source inputs are synthetic and come from the BSArch reference corpus.
Each accepted profile/flag case is repeated at six thread counts and with a
budget that forces serial fallback. Equality compares complete archive bytes,
not only decoded content. The serial corpus test independently verifies the
decoded payloads.
"""

import csv, hashlib, json, os, subprocess, sys, tempfile
from pathlib import Path

tool = Path(sys.argv[1]).resolve()
root = Path(__file__).parent / "fixtures/bsarch_all_formats"
manifest = json.loads((root / "manifest.json").read_text())
rows = []


def run(case, out, threads, budget):
    k = case["kind"]
    src = root / ("texture" if k == "DX10" else "general")
    env = dict(os.environ, SEVENBSA_TEST_THREADS=str(threads), SEVENBSA_TEST_WORKMEM=str(budget))
    args = [
        str(tool),
        "pack",
        k,
        str(src),
        str(out),
        case["backend"],
        str(case["version"]),
        "share" + case["share"],
        str(32 << 20),
        *case.get("flags", []),
    ]
    p = subprocess.run(args, env=env, capture_output=True, timeout=60)
    if p.returncode:
        raise RuntimeError(f"{args}: {p.stderr!r}")
    size, workers, reservation = map(int, p.stdout.split())
    data = out.read_bytes()
    if size != len(data) or reservation > budget or workers > threads:
        raise RuntimeError("invalid writer statistics")
    if threads == 1 or budget == 1 << 20:
        if workers != 1 or reservation != 0:
            raise RuntimeError("expected serial path")
    elif workers < 2:
        raise RuntimeError("test corpus should schedule multiple workers")
    return data, workers, reservation


with tempfile.TemporaryDirectory() as tmp:
    arc = Path(tmp) / "out.bin"
    for case in manifest["cases"]:
        if case["rejected"]:
            continue
        ref, _, _ = run(case, arc, 1, 512 << 20)
        for threads, budget in [
            (1, 512 << 20),
            (2, 512 << 20),
            (4, 512 << 20),
            (8, 512 << 20),
            (16, 512 << 20),
            (32, 512 << 20),
            (32, 1 << 20),
        ]:
            data, workers, reservation = run(case, arc, threads, budget)
            if data != ref:
                raise RuntimeError("parallel bytes differ: " + case["id"])
            rows.append(
                dict(
                    case=case["id"],
                    threads=threads,
                    budget=budget,
                    scheduled_workers=workers,
                    reservation=reservation,
                    size=len(data),
                    sha256=hashlib.sha256(data).hexdigest(),
                    exact_serial_match=True,
                )
            )
if len(sys.argv) > 2:
    with open(sys.argv[2], "w", newline="") as f:
        writer = csv.DictWriter(f, fieldnames=rows[0])
        writer.writeheader()
        writer.writerows(rows)
print(f"PASS: {len(rows)} deterministic profile/flag runs, including low-memory fallback")
