"""Native standalone parallel extraction parity; no game assets or Wine needed."""

import hashlib, json, pathlib, re, struct, subprocess, sys, tempfile, shutil

P = pathlib.Path
tool = P(sys.argv[1]).resolve()
root = P(__file__).parent / "fixtures/bsarch_all_formats"
manifest = json.loads((root / "manifest.json").read_text())


def run(*args, ok=True):
    r = subprocess.run([str(tool), *map(str, args)], capture_output=True, text=True, timeout=60)
    if (r.returncode == 0) != ok:
        raise RuntimeError(f"{args}: {r.returncode}\n{r.stdout}\n{r.stderr}")
    return r


def digest(b):
    return hashlib.sha256(b).hexdigest()


def compare(out, exp, texture):
    files = {}
    for f in out.rglob("*"):
        if not f.is_file():
            continue
        b = f.read_bytes()
        name = f.relative_to(out).as_posix()
        payload = b
        if texture:
            # BSArch's DDS header: 128 bytes for legacy-describable formats, 148 with DX10.
            assert b[:4] == b"DDS "
            payload = b[148 if b[84:88] == b"DX10" else 128 :]
        files[name] = (len(payload), digest(payload), len(b), digest(b))
    assert {k: v[:2] for k, v in files.items()} == {
        k: (v["payload_size"], v["payload_sha256"]) for k, v in exp.items()
    }
    return files


def stats(r):
    return {k: int(v) for k, v in re.findall(r"(\w+)=(\d+)", r.stdout)}


def tes3(entries):
    # Minimal independent TES3 layout, hashes deliberately zero: reader
    # accepts named entries with nonmatching stored hashes.
    names = bytearray()
    offsets = []
    records = bytearray()
    data = bytearray()
    for path, b in entries:
        offsets.append(len(names))
        names += path.encode("ascii") + b"\0"
        records += struct.pack("<II", len(b), len(data))
        data += b
    return (
        struct.pack("<III", 0x100, 12 * len(entries) + len(names), len(entries))
        + records
        + b"".join(struct.pack("<I", x) for x in offsets)
        + names
        + b"\0" * (8 * len(entries))
        + data
    )


with tempfile.TemporaryDirectory() as tmp:
    t = P(tmp)
    count = members = tests = throttled = 0
    for a in manifest["references"]:
        arc = root / "reference" / a["file"]
        assert digest(arc.read_bytes()) == a["sha256"]
        tex = a["profile"].endswith("dds")
        exp = manifest["input_manifests"]["texture" if tex else "general"]
        listing = run("list", arc).stdout.splitlines()
        assert set(line.split("\t", 1)[1] for line in listing) == set(exp)
        baseline = None
        for n, budget in [(1, 512), (2, 512), (4, 512), (8, 512), (16, 512), (32, 512), (32, 16)]:
            out = t / "out"
            result = run("extract", arc, out, n, budget)
            s = stats(result)
            assert s["members"] == len(exp) and s["peak_reservation"] <= budget * (1 << 20)
            assert 0 < s["peak_workers"] <= n
            files = compare(out, exp, tex)
            if baseline is None:
                baseline = files
            else:
                assert files == baseline
            shutil.rmtree(out)
            if n == 32 and budget == 16 and s["peak_workers"] < min(32, len(exp)):
                throttled += 1
            count += 1
            members += len(files)
        s = stats(run("test", arc, 8, 512))
        assert s["members"] == len(exp) and s["bytes"] == sum(x[2] for x in baseline.values())
        tests += 1
    # Adversarial paths and collisions, existing destinations, insufficient
    # budgets, corruption after a valid record, and cleanup of staged files.
    for i, entries in enumerate(
        [
            [("a/../evil", b"x")],
            [("/evil", b"x")],
            [("C:/evil", b"x")],
            [("foo/A.txt", b"x"), ("FOO/a.txt", b"y")],
            [("file", b"x"), ("file/child", b"y")],
            [("con.txt", b"x")],
            [("a//b", b"x")],
            [("foo./x", b"x")],
        ]
    ):
        bad = t / f"bad{i}.bsa"
        bad.write_bytes(tes3(entries))
        out = t / "badout"
        run("extract", bad, out, 4, 512, ok=False)
        assert not out.exists() and not list(t.glob(".sevenbsa-stage-*"))
    good = t / "good.bsa"
    good.write_bytes(tes3([("a/x", b"a"), ("a/y", b"b")]))
    out = t / "existing"
    out.mkdir()
    (out / "sentinel").write_bytes(b"preserve")
    run("extract", good, out, 4, 512, ok=False)
    assert (out / "sentinel").read_bytes() == b"preserve"
    run("extract", good, t / "low", 4, 1, ok=False)
    assert not (t / "low").exists()
    for n, b in [(0, 512), (65, 512), (1, 0), (1, 16385), ("-1", 512), ("1x", 512)]:
        run("test", good, n, b, ok=False)
    # Mutate a compressed v1 General payload in place, preserving metadata.
    a = next(
        a
        for a in manifest["references"]
        if a["profile"] == "fo4"
        and (root / "reference" / a["file"]).read_bytes()[4:8] == b"\x01\0\0\0"
        and any(
            struct.unpack_from("<I", (root / "reference" / a["file"]).read_bytes(), 24 + 36 * i + 24)[0]
            for i in range(struct.unpack_from("<I", (root / "reference" / a["file"]).read_bytes(), 12)[0])
        )
    )
    b = bytearray((root / "reference" / a["file"]).read_bytes())
    for i in range(struct.unpack_from("<I", b, 12)[0]):
        pos = 24 + 36 * i
        off, packed, raw = struct.unpack_from("<QII", b, pos + 16)
        if packed:
            b[off : off + packed] = b"\xff" * packed
            break
    corrupt = t / "corrupt.ba2"
    corrupt.write_bytes(b)
    run("extract", corrupt, t / "corrupt-out", 8, 512, ok=False)
    assert not (t / "corrupt-out").exists() and not list(t.glob(".sevenbsa-stage-*"))
    run("test", corrupt, 8, 512, ok=False)
    print(
        f"PASS: {count} extraction runs, {members} members, {tests} test-mode runs, {throttled} throttled cases; negative paths/options/corruption passed"
    )
