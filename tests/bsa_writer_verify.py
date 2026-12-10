#!/usr/bin/env python3
"""Independent decoding and source-hash validation for the synthetic hardening corpus."""

import hashlib, json, struct
from pathlib import Path
from bsa_independent_verify import parse

ROOT = Path(__file__).resolve().parent / "fixtures/bsa/step3"


def verify():
    m = json.loads((ROOT / "manifest.json").read_text())
    total = 0
    for name, meta in m.items():
        path = ROOT / name
        assert hashlib.sha256(path.read_bytes()).hexdigest() == meta["sha256"], name
        v, flags, entries = parse(path)
        if "entries" in meta:
            got = [
                dict(path=p.replace("\\", "/"), size=len(d), sha256=hashlib.sha256(d).hexdigest())
                for p, d, _, _ in entries
            ]
            assert got == meta["entries"], name
        else:
            assert len(entries) == meta["count"], name
            for i, (p, d, _, _) in enumerate(entries):
                assert p == f"misc\\f{i:06}.dat" and d == struct.pack("<I", i), name
        total += len(entries)
        print(f"PASS {name}: v{v}, {len(entries)} entries")
    print(
        f"PASS {len(m)} archives / {total} entries, independent Python zlib/lz4 decoding and expected bytes or SHA-256"
    )
    for v, name in [
        (103, "synthetic_v103_mixed"),
        (104, "synthetic_v104_embed_mixed"),
        (105, "synthetic_v105_lz4_mixed"),
    ]:
        av, _, a = parse(ROOT.parent / "bsarchpro" / f"pro{v}.bsa")
        bv, _, b = parse(ROOT.parent / (name + ".bsa"))
        assert av == bv == v and {p: d for p, d, _, _ in a} == {p: d for p, d, _, _ in b}
        print(f"PASS BSArchPro v{v}: exact source bytes for {len(a)} members")


if __name__ == "__main__":
    verify()
