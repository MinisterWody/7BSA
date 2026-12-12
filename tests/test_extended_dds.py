"""Expanded DDS differential fixtures. No game assets.
Usage: python3 test_extended_dds.py BUILD_DIR [WINE BSARCH STOCK7Z EVIDENCE_DIR]
Without Windows arguments: native roundtrip, chunk metadata and DDS header checks.
With Windows arguments: complete BSArch/stock-host texture codec matrix.
"""

import ctypes, ctypes.util, hashlib, json, os, re, shutil, struct, subprocess, sys, tempfile
from pathlib import Path


def surface(f, w, h):
    if f in (70, 71, 72, 79, 80, 81):
        return ((w + 3) // 4) * ((h + 3) // 4) * 8, ((w + 3) // 4) * 8
    if 73 <= f <= 78 or 82 <= f <= 84 or 94 <= f <= 99:
        return ((w + 3) // 4) * ((h + 3) // 4) * 16, ((w + 3) // 4) * 16
    if f in (68, 69, 107):
        pitch = (w + 1) // 2 * 4
        return pitch * h, pitch
    if f in (108, 109):
        pitch = (w + 1) // 2 * 8
        return pitch * h, pitch
    if f in (103, 106, 104, 105):
        pitch = (w + 1) // 2 * (2 if f in (103, 106) else 4)
        return pitch * (h + (h + 1) // 2), pitch
    if f == 110:
        pitch = (w + 3) // 4 * 4
        return pitch * h * 2, pitch
    bpp = next(
        (
            v
            for a, b, v in [
                (1, 4, 128),
                (5, 8, 96),
                (9, 22, 64),
                (23, 47, 32),
                (48, 59, 16),
                (60, 65, 8),
                (66, 66, 1),
                (67, 67, 32),
                (85, 86, 16),
                (87, 93, 32),
                (100, 101, 32),
                (102, 102, 64),
                (111, 113, 8),
                (114, 115, 16),
            ]
            if a <= f <= b
        ),
        None,
    )
    if not bpp:
        raise ValueError(f)
    pitch = (w * bpp + 7) // 8
    return pitch * h, pitch


def dds(f, w, h, m, cube=False, legacy=None):
    lengths = [surface(f, max(1, w >> i), max(1, h >> i))[0] for i in range(m)]
    n = sum(lengths) * (6 if cube else 1)
    hdr = bytearray(128 if legacy else 148)
    hdr[:4] = b"DDS "

    def put(o, v):
        struct.pack_into("<I", hdr, o, v)

    bc = 70 <= f <= 84 or 94 <= f <= 99
    for o, v in [
        (4, 124),
        (8, 0x1007 | 0x20000 | (0x80000 if bc else 8)),
        (12, h),
        (16, w),
        (20, lengths[0] if bc else surface(f, w, h)[1]),
        (28, m),
        (76, 32),
        (80, 4),
        (108, 0x1000 | (0x400008 if m > 1 else 0) | (8 if cube else 0)),
        (112, 0xFE00 if cube else 0),
    ]:
        put(o, v)
    if legacy:
        if isinstance(legacy, bytes):
            hdr[84:88] = legacy
        else:
            for o, v in zip([80, 84, 88, 92, 96, 100, 104], legacy):
                put(o, v)
    else:
        hdr[84:88] = b"DX10"
        for o, v in [(128, f), (132, 3), (136, 4 if cube else 0), (140, 1)]:
            put(o, v)
    # distinct payload per mip/face; compressed enough and nonzero
    seed = hashlib.sha256(bytes(hdr)).digest()
    payload = (seed * ((n + 31) // 32))[:n]
    return bytes(hdr) + payload, lengths


def generate(src):
    (src / "textures").mkdir(parents=True, exist_ok=True)
    manifest = {}

    def add(name, f, w, h, m, cube=False, legacy=None):
        data, sizes = dds(f, w, h, m, cube, legacy)
        path = src / "textures" / f"{name}.dds"
        path.write_bytes(data)
        manifest[path.name] = {
            "f": f,
            "w": w,
            "h": h,
            "m": m,
            "cube": cube,
            "sizes": sizes,
            "size": len(data) - (128 if legacy else 148),
            "sha": hashlib.sha256(data[128 if legacy else 148 :]).hexdigest(),
        }

    for f in range(1, 116):
        add(f"fmt{f:03}", f, 8, 8, 4)
    for w0, h0, m0 in [
        (1, 1, 1),
        (3, 7, 3),
        (7, 3, 3),
        (511, 512, 9),
        (512, 512, 10),
        (1024, 256, 11),
        (2048, 128, 12),
        (1024, 1024, 11),
        (2048, 2048, 12),
        (513, 513, 10),
        (4096, 64, 13),
        (17, 1, 5),
        (1, 17, 5),
    ]:
        add(f"dim{w0}x{h0}", 71, w0, h0, m0)
    for f in [71, 77, 83, 98, 28, 61]:
        add(f"cube{f}", f, 32, 32, 6, True)
    for name, f, cc in [
        ("dxt1", 71, b"DXT1"),
        ("dxt2", 74, b"DXT2"),
        ("dxt3", 74, b"DXT3"),
        ("dxt4", 77, b"DXT4"),
        ("dxt5", 77, b"DXT5"),
        ("ati1", 80, b"ATI1"),
        ("ati2", 83, b"ATI2"),
        ("bc4s", 81, b"BC4S"),
        ("bc5s", 84, b"BC5S"),
        ("rgbg", 68, b"RGBG"),
        ("grgb", 69, b"GRGB"),
        ("yuy2", 107, b"YUY2"),
    ]:
        add("legacy_" + name, f, 8, 8, 4, legacy=cc)
    for n, f, cc in [
        ("rgba", 28, (0x41, 0, 32, 255, 65280, 16711680, 4278190080)),
        ("bgra", 87, (0x41, 0, 32, 16711680, 65280, 255, 4278190080)),
        ("l8", 61, (0x20000, 0, 8, 255, 0, 0, 0)),
        ("a8", 65, (2, 0, 8, 0, 0, 0, 255)),
        ("r16f", 54, (4, 111, 0, 0, 0, 0, 0)),
        ("rg16f", 34, (4, 112, 0, 0, 0, 0, 0)),
        ("rgba16f", 10, (4, 113, 0, 0, 0, 0, 0)),
        ("r32f", 41, (4, 114, 0, 0, 0, 0, 0)),
        ("rg32f", 16, (4, 115, 0, 0, 0, 0, 0)),
        ("rgba32f", 2, (4, 116, 0, 0, 0, 0, 0)),
        ("rgba16", 11, (4, 36, 0, 0, 0, 0, 0)),
        ("rgba16s", 13, (4, 110, 0, 0, 0, 0, 0)),
    ]:
        add("legacy_" + n, f, 8, 8, 4, legacy=cc)
    for fmt in [
        1,
        5,
        9,
        19,
        20,
        21,
        22,
        28,
        66,
        68,
        69,
        100,
        101,
        102,
        103,
        104,
        105,
        106,
        107,
        108,
        109,
        110,
        115,
    ]:
        add(f"large{fmt:03}", fmt, 513, 513, 10)
    shutil.copyfile(src / "textures/dim1024x1024.dds", src / "textures/duplicate.dds")
    manifest["duplicate.dds"] = dict(manifest["dim1024x1024.dds"])
    return manifest


def decode_lz4(data, size):
    lib = ctypes.CDLL(ctypes.util.find_library("lz4"))
    fn = lib.LZ4_decompress_safe
    fn.argtypes = [ctypes.c_char_p, ctypes.c_void_p, ctypes.c_int, ctypes.c_int]
    fn.restype = ctypes.c_int
    dst = ctypes.create_string_buffer(size)
    assert fn(data, dst, len(data), size) == size
    return dst.raw


def parsearc(a):
    data = a.read_bytes()
    ver, count, nt = struct.unpack_from("<I4xIQ", data, 4)
    pos = {1: 24, 2: 32, 3: 36, 7: 24, 8: 24}[ver]
    names = []
    for i in range(count):
        n = struct.unpack_from("<H", data, nt)[0]
        nt += 2
        names.append(data[nt : nt + n].decode().replace("\\", "/").split("/")[-1])
        nt += n
    result = {}
    import zlib

    for name in names:
        rec = struct.unpack_from("<I4sIBBHHHBBBB", data, pos)
        pos += 24
        _, _, _, _, nc, hs, h, wi, m, f, flags, tile = rec
        chunks = []
        payload = b""
        for i in range(nc):
            off, pk, raw, sm, em, tail = struct.unpack_from("<QIIHHI", data, pos)
            pos += 24
            chunk = data[off : off + (pk or raw)]
            if pk:
                if ver == 3:
                    chunk = decode_lz4(chunk, raw)
                else:
                    chunk = zlib.decompress(chunk)
            assert len(chunk) == raw
            chunks.append([sm, em, raw, pk, off])
            payload += chunk
        result[name] = {
            "f": f,
            "w": wi,
            "h": h,
            "m": m,
            "cube": bool(flags & 1),
            "flags": flags,
            "tile": tile,
            "chunks": chunks,
            "size": len(payload),
            "sha": hashlib.sha256(payload).hexdigest(),
        }
    return result


def verify_dir(path, names, manifest, strict_pitch=False):
    result = []
    expected = set(names)
    found = {x.name: x for x in path.rglob("*.dds")}
    assert set(found) == expected, (expected - set(found), set(found) - expected)
    for n, pth in found.items():
        data = pth.read_bytes()
        off = 148 if data[84:88] == b"DX10" else 128
        ok = hashlib.sha256(data[off:]).hexdigest() == manifest[n]["sha"]
        m = manifest[n]
        header = struct.unpack_from("<III", data, 12)
        if strict_pitch:
            # BSArch's header: legacy (128 bytes) for the formats a DDS_PIXELFORMAT describes.
            legacy = m["f"] in (28, 49, 61, 65, 71, 74, 77, 80, 81, 83, 84, 85, 86, 87, 88)
            assert off == (128 if legacy else 148), (n, off)
            fmt = m["f"]
            if not legacy:
                fmt, dim, misc, ar = struct.unpack_from("<IIII", data, 128)
                assert (fmt, dim, bool(misc & 4), ar) == (m["f"], 3, m["cube"], 1)
            pitch = m["sizes"][0] if 70 <= fmt <= 84 or 94 <= fmt <= 99 else surface(fmt, m["w"], m["h"])[1]
            assert header == (m["h"], m["w"], pitch), (n, header, pitch)
            assert struct.unpack_from("<I", data, 28)[0] == m["m"]
        if not ok:
            result.append(n)
    return result


def compare(actual, expected):
    assert set(actual) == set(expected)
    for n, v in actual.items():
        m = expected[n]
        for k in ("f", "w", "h", "m", "cube", "size", "sha"):
            assert v[k] == m[k], (n, k, v[k], m[k])
        assert v["tile"] == 8 and v["flags"] == int(m["cube"]), n
        end = 0
        for start, stop, size, pk, offset in v["chunks"]:
            assert start == end
            assert size == sum(m["sizes"][start : stop + 1]) * (6 if m["cube"] else 1), (n, start, stop, size)
            end = stop + 1
        assert end == m["m"]


def layout(a):
    return {k: [x[:3] for x in v["chunks"]] for k, v in a.items()}


def main():
    build = Path(sys.argv[1]).resolve()
    external = len(sys.argv) > 2
    if external:
        wine, bs, stock, ev = map(lambda x: Path(x).resolve(), sys.argv[2:6])
        ev.mkdir(parents=True, exist_ok=True)
    else:
        ev = None

    def logrun(label, cmd, cwd=None):
        p = subprocess.run(
            list(map(str, cmd)), cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=120
        )
        if ev:
            (ev / (label + ".log")).write_bytes(p.stdout)
            (ev / (label + ".command.json")).write_text(
                json.dumps({"command": list(map(str, cmd)), "cwd": str(cwd), "exit": p.returncode})
            )
        return p

    def wp(p):
        return "Z:" + str(p).replace("/", "\\")

    def bsrun(label, args, cwd):
        return logrun(label, [wine, bs, *args], cwd)

    def seven(label, args, cwd):
        return logrun(label, [wine, stock, *args], cwd)

    with tempfile.TemporaryDirectory(prefix="extended-dds-") as tmp:
        t = Path(tmp)
        src = t / "dds"
        manifest = generate(src)
        # BSArch rejects these premultiplied-alpha legacy formats; no conversion.
        negatives = ["legacy_dxt2.dds", "legacy_dxt4.dds"]
        for n in negatives:
            one = t / "negative"
            (one / "textures").mkdir(parents=True, exist_ok=True)
            (src / "textures" / n).rename(one / "textures" / n)
            a = t / "negative.ba2"
            p = logrun(
                n + "-native",
                [
                    build / "sevenbsa_pack_backend",
                    "DX10",
                    1,
                    "store",
                    "yes",
                    1,
                    512,
                    2**63 - 1,
                    "-",
                    "-",
                    one,
                    a,
                ],
            )
            assert p.returncode != 0
            a.unlink(missing_ok=True)
            if external:
                p = bsrun(n + "-bs", ["pack", "negative", wp(a), "-fo4dds", "-z", "-mt:no"], t)
                assert p.returncode != 0 and not a.exists()
            shutil.rmtree(one)
            del manifest[n]
        if ev:
            (ev / "manifest.json").write_text(json.dumps(manifest, indent=2))
        rows = []
        serial = {}
        for profile in ("fo4dds", "sf1dds"):
            for method in ("store", "default", "zlib", "lz4", "lz4f"):
                for share in ("yes", "no"):
                    for mt in ("no", "yes"):
                        label = f"{profile}-{method}-{share}-{mt}"
                        rejected = method == "lz4f" or (profile == "fo4dds" and method == "lz4")
                        version = 1 if profile == "fo4dds" else 2 if method == "zlib" else 3
                        native = "store" if method == "store" else "lz4" if version == 3 else "libdeflate"
                        a = t / "reference.ba2"
                        b = t / "ours.ba2"
                        c = t / "native.ba2"
                        for p in (a, b, c):
                            p.unlink(missing_ok=True)
                        # Stock native backend rejects wrong codec/version before opening output.
                        if external:
                            args = [
                                "pack",
                                "dds",
                                wp(a),
                                "-" + profile,
                                "-mt:" + mt,
                                "-share:" + share,
                                "-split:0",
                            ]
                            if method != "store":
                                args += ["-z" if method == "default" else "-z:" + method]
                            ref = bsrun(label + "-bs-pack", args, t)
                            assert (ref.returncode == 0 and a.exists()) != rejected, (
                                label,
                                ref.stdout[-500:],
                            )
                            stockmethod = method if rejected else native
                            p = seven(
                                label + "-stock-pack",
                                [
                                    "a",
                                    "-tBA2-DX10-v" + str(version),
                                    "-m0=" + stockmethod,
                                    "-mmt=" + ("on" if mt == "yes" else "off"),
                                    "-mshare=" + ("on" if share == "yes" else "off"),
                                    "-y",
                                    wp(b),
                                    "*",
                                ],
                                src,
                            )
                            assert (p.returncode == 0 and b.exists()) != rejected, (label, p.stdout[-1000:])
                            if rejected:
                                assert not b.exists() and not a.exists()
                                rows.append({"case": label, "rejected": True})
                                if ev:
                                    (ev / "results.json").write_text(json.dumps(rows, indent=2))
                                continue
                        elif rejected:
                            continue
                        if not external:
                            p = logrun(
                                label + "-native-pack",
                                [
                                    build / "sevenbsa_pack_backend",
                                    "DX10",
                                    version,
                                    native,
                                    share,
                                    4 if mt == "yes" else 1,
                                    512,
                                    2**63 - 1,
                                    "-",
                                    "-",
                                    src,
                                    c,
                                ],
                            )
                            assert p.returncode == 0, (label, p.stdout)
                            b = c
                        actual = parsearc(b)
                        compare(actual, manifest)
                        sha = hashlib.sha256(b.read_bytes()).hexdigest()
                        key = (profile, method, share)
                        if mt == "no":
                            serial[key] = sha
                        else:
                            assert serial[key] == sha, label
                        row = {
                            "case": label,
                            "rejected": False,
                            "ours_size": b.stat().st_size,
                            "ours_sha256": sha,
                            "members": len(actual),
                            "chunks": sum(len(v["chunks"]) for v in actual.values()),
                        }
                        d = t / "decoded"
                        if external:
                            expected = parsearc(a)
                            compare(expected, manifest)
                            assert layout(actual) == layout(expected), label
                            row.update(
                                reference_size=a.stat().st_size,
                                reference_sha256=hashlib.sha256(a.read_bytes()).hexdigest(),
                            )
                            d.mkdir()
                            p = bsrun(label + "-bs-unpack", ["unpack", wp(b), wp(d), "-mt:" + mt], t)
                            assert p.returncode == 0 and not verify_dir(d, manifest, manifest), label
                            shutil.rmtree(d)
                            p = seven(label + "-stock-unpack", ["x", wp(a), "-y", "-o" + wp(d)], t)
                            assert p.returncode == 0 and not verify_dir(d, manifest, manifest, True), label
                            shutil.rmtree(d)
                            if ev:
                                (ev / (label + "-records.json")).write_text(
                                    json.dumps({"ours": actual, "reference": expected})
                                )
                        else:
                            p = logrun(
                                label + "-native-unpack",
                                [build / "sevenbsa_extract", "extract", b, d, 4, 512],
                            )
                            assert p.returncode == 0 and not verify_dir(d, manifest, manifest, True), label
                            shutil.rmtree(d)
                        rows.append(row)
                        if ev:
                            (ev / "results.json").write_text(json.dumps(rows, indent=2))
                        print(label, "PASS", row, flush=True)
        print("PASS", len(rows), "cases", flush=True)


if __name__ == "__main__":
    main()
