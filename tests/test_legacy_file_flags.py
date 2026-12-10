#!/usr/bin/env python3
"""Compare automatic file flags to captured BSArch reference headers."""

import json, shutil, struct, subprocess, sys, tempfile
from pathlib import Path

src = Path(__file__).resolve().parents[1]
pack = Path(sys.argv[1]).resolve() / (
    "sevenbsa_pack_backend.exe" if sys.platform == "win32" else "sevenbsa_pack_backend"
)
refs = json.loads((src / "tests/fixtures/legacy_file_flags/bsarch_reference.json").read_text())
rows = []
with tempfile.TemporaryDirectory() as tmp:
    t = Path(tmp)
    data = t / "data"
    for case in refs:
        root = data / case["folder"]
        root.mkdir(parents=True)
        f = root / ("asset" if case["ext"] == "noext" else "asset." + case["ext"])
        f.write_bytes(b"fixture")
        out = t / "ours.bsa"
        p = subprocess.run(
            [
                str(x)
                for x in (pack, "BSA", case["version"], "store", "yes", 1, 512, 2 << 30, "-", "-", data, out)
            ],
            capture_output=True,
        )
        assert p.returncode == 0, (case, p.stderr)
        with out.open("rb") as h:
            header = h.read(36)
        actual = struct.unpack_from("<I", header, 32)[0]
        if case["flags"] is not None:
            assert actual == case["flags"], (case, actual)
        # BSArch ignores .jpg files. Preserve our explicit data acceptance.
        else:
            assert case["ext"] == "jpg"
        rows.append({**case, "ours": actual})
        out.unlink()
        shutil.rmtree(data)
    print(
        json.dumps(
            {
                "reference_cases": len(refs),
                "comparable": sum(x["flags"] is not None for x in refs),
                "intentional_jpg_acceptance": sum(x["flags"] is None for x in refs),
                "results": rows,
            },
            indent=2,
        )
    )
