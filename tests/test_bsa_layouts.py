"""BSA alternate metadata layouts; native checks and optional fresh BSArch/stock readback.
Usage: test_bsa_layouts.py BUILD [WINE BSARCH STOCK7Z EVIDENCE]
All fixtures are synthetic. Name recovery supersedes the old hash-only rejection;
this historical layout test now checks the inconsistent presence flag instead.
"""

import hashlib, json, struct, subprocess, sys, tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def variants(original):
    v, tab, flags, nf, n, fl, nl, ff = struct.unpack_from("<8I", original, 4)
    stride = 24 if v == 105 else 16
    pos = tab + stride * nf
    blocks = []
    recs = []
    offsets = []
    for i in range(nf):
        start = pos
        cnt = struct.unpack_from("<I", original, tab + i * stride + 8)[0]
        offsets.append(tab + i * stride + (16 if v == 105 else 12))
        pos += 1 + original[pos]
        recs.extend(pos + j * 16 for j in range(cnt))
        pos += cnt * 16
        blocks.append(start)
    fmt = "<Q" if v == 105 else "<I"
    for physical in (False, True):
        for names in (0, 1, 2, 3):
            b = bytearray(original)
            struct.pack_into("<I", b, 12, (flags & ~3) | names)
            if physical:
                for p, block in zip(offsets, blocks):
                    struct.pack_into(fmt, b, p, block)
            yield f'{"physical" if physical else "biased"}-flags{names}', b, True
    b = bytearray(original)
    struct.pack_into(fmt, b, offsets[0], blocks[0] + nl + 1)
    yield "bad-offset", b, False
    b = bytearray(original)
    struct.pack_into(fmt, b, offsets[0], blocks[0])
    yield "mixed-offsets", b, False
    b = bytearray(original[:pos] + original[pos + nl :])
    struct.pack_into("<I", b, 12, flags | 2)
    struct.pack_into("<I", b, 28, 0)
    for p, block in zip(offsets, blocks):
        struct.pack_into(fmt, b, p, block)
    for p in recs:
        struct.pack_into("<I", b, p + 12, struct.unpack_from("<I", b, p + 12)[0] - nl)
    yield "absent-file-names-flag-set", b, False
    b = bytearray(original)
    struct.pack_into("<I", b, 24, 0)
    struct.pack_into("<I", b, 12, flags & ~1)
    yield "missing-directory-length", b, False
    b = bytearray(original)
    b[pos + nl - 1] = ord("x")
    yield "unterminated-last-name", b, False
    b = bytearray(original)
    struct.pack_into("<I", b, recs[0] + 12, 1)
    yield "payload-overlaps-metadata", b, False


def inv(d):
    return {
        p.relative_to(d).as_posix().lower(): [p.stat().st_size, hashlib.sha256(p.read_bytes()).hexdigest()]
        for p in d.rglob("*")
        if p.is_file()
    }


def main():
    build = Path(sys.argv[1]).resolve()
    ext = len(sys.argv) > 2
    if ext:
        wine, bs, stock, ev = map(lambda x: Path(x).resolve(), sys.argv[2:6])
        ev.mkdir(parents=True, exist_ok=True)
    rows = []

    def run(label, args, ok=True):
        p = subprocess.run(list(map(str, args)), stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=60)
        if ext:
            (ev / (label + ".log")).write_bytes(p.stdout)
        assert (p.returncode == 0) == ok, (label, p.returncode, p.stdout)
        return p.returncode

    def wp(p):
        return "Z:" + str(p).replace("/", "\\")

    with tempfile.TemporaryDirectory(prefix="b7-layouts-") as tmp:
        t = Path(tmp)
        for fixture in sorted((ROOT / "tests/fixtures/bsa").glob("synthetic_v*.bsa")):
            data = fixture.read_bytes()
            ver = struct.unpack_from("<I", data, 4)[0]
            base = t / f"{ver}-baseline"
            run(f"{ver}-baseline", [build / "sevenbsa_extract", "extract", fixture, base])
            expected = inv(base)
            assert len(expected) == 3
            for label, b, ok in variants(data):
                ident = f"{ver}-{label}"
                arc = t / (ident + ".bsa")
                arc.write_bytes(b)
                out = t / (ident + "-native")
                rc = run(ident + "-native", [build / "sevenbsa_extract", "extract", arc, out], ok)
                row = {
                    "case": ident,
                    "expected_accept": ok,
                    "native_exit": rc,
                    "archive_sha256": hashlib.sha256(b).hexdigest(),
                }
                if ok:
                    assert inv(out) == expected
                    row["members"] = expected
                    if ext:
                        bsout = t / (ident + "-bs")
                        bsout.mkdir()
                        run(ident + "-bs", [wine, bs, "unpack", wp(arc), wp(bsout), "-mt:no"])
                        assert inv(bsout) == expected
                        sout = t / (ident + "-stock")
                        run(ident + "-stock-test", [wine, stock, "t", wp(arc)])
                        run(ident + "-stock", [wine, stock, "x", wp(arc), "-o" + wp(sout), "-y"])
                        assert inv(sout) == expected
                        row["bsarch_match"] = row["stock_match"] = True
                else:
                    assert not out.exists()
                rows.append(row)
    if ext:
        (ev / "layouts.json").write_text(json.dumps(rows, indent=2) + "\n")
    print(
        f'PASS {sum(r["expected_accept"] for r in rows)} accepted layouts / {sum(not r["expected_accept"] for r in rows)} rejected layouts; {sum(len(r.get("members",{})) for r in rows)} native members'
        + (" plus BSArch and stock 7-Zip readback" if ext else "")
    )


if __name__ == "__main__":
    main()
