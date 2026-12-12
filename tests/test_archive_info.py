"""Compare diagnostic JSON to independent direct reads of reference records."""

import json, struct, subprocess, sys
from pathlib import Path

tool = Path(sys.argv[1]).resolve()
root = Path(__file__).parent / "fixtures/bsarch_all_formats"
manifest = json.loads((root / "manifest.json").read_text())


def norm(s):
    return s.replace("\\", "/").lower()


def string(b, pos):
    end = b.index(0, pos)
    return b[pos:end].decode("latin1"), end + 1


def run(mode, arc):
    return json.loads(subprocess.check_output([str(tool), mode, str(arc)], text=True))


members = chunks = 0
for ref in manifest["references"]:
    arc = root / "reference" / ref["file"]
    b = arc.read_bytes()
    d = run("dump", arc)
    info = run("info", arc)
    entries = d.pop("entries")
    assert d == info
    assert d["archive_bytes"] == len(b) and d["members"] == len(entries)
    expected = []
    if b[:4] == b"BTDX":
        ver, kind, n, nt = struct.unpack_from("<I4sIQ", b, 4)
        assert d["version"] == ver and d["type"] == kind.decode() and d["name_table_offset"] == nt
        pos = {2: 32, 3: 36}.get(ver, 24)
        namepos = nt
        for i in range(n):
            nh, ext, dh, mod, nc, chs = struct.unpack_from("<I4sIBBH", b, pos)
            length = struct.unpack_from("<H", b, namepos)[0]
            namepos += 2
            name = b[namepos : namepos + length].decode("latin1")
            namepos += length
            e = dict(
                path=norm(name),
                name_hash=nh,
                extension=ext.rstrip(b"\0").decode("latin1"),
                dir_hash=dh,
                mod_index=mod,
                chunk_count=nc,
                chunk_header_size=chs,
            )
            if kind == b"GNRL":
                off, pk, raw, tail = struct.unpack_from("<QIII", b, pos + 16)
                pos += 36
                e.update(offset=off, packed_size_field=pk, decoded_size=raw, stored_size=pk or raw, tail=tail)
            else:
                h, w, mips, dxgi, flags, tile = struct.unpack_from("<HHBBBB", b, pos + 16)
                pos += 24
                e.update(
                    height=h,
                    width=w,
                    mips=mips,
                    dxgi=dxgi,
                    flags=flags,
                    tile_mode=tile,
                    chunks=[],
                    stored_size=0,
                    # BSArch's unpacked DDS header: 128 bytes for these DXGI formats, else 148.
                    decoded_size=(
                        128 if dxgi in (28, 49, 61, 65, 71, 74, 77, 80, 81, 83, 84, 85, 86, 87, 88) else 148
                    ),
                )
                for _ in range(nc):
                    off, pk, raw, sm, em, tail = struct.unpack_from("<QIIHHI", b, pos)
                    pos += 24
                    e["chunks"].append(
                        dict(
                            offset=off,
                            packed_size_field=pk,
                            decoded_size=raw,
                            start_mip=sm,
                            end_mip=em,
                            tail=tail,
                        )
                    )
                    e["stored_size"] += pk or raw
                    e["decoded_size"] += raw
                    chunks += 1
            expected.append(e)
    elif b[:4] == b"BSA\0":
        ver, table, flags, nf, n, fl, nl, ff = struct.unpack_from("<8I", b, 4)
        assert (d["version"], d["type"], d["archive_flags"], d["file_flags"], d["folder_count"]) == (
            ver,
            "BSA",
            flags,
            ff,
            nf,
        )
        assert d["compressed_by_default"] == bool(flags & 4)
        embed = ver >= 104 and bool(flags & 256)
        assert d["embedded_names"] == embed
        stride = 24 if ver == 105 else 16
        records = []
        pos = table + nf * stride
        for i in range(nf):
            fh, count = struct.unpack_from("<QI", b, table + i * stride)
            length = b[pos]
            pos += 1
            folder = b[pos : pos + length - 1].decode("latin1")
            pos += length
            for _ in range(count):
                h, sz, off = struct.unpack_from("<QII", b, pos)
                pos += 16
                records.append((folder, fh, h, sz, off))
        assert len(records) == n
        for folder, fh, h, sz, off in records:
            name, pos = string(b, pos)
            stored = sz & 0x3FFFFFFF
            body = off
            if embed:
                body += 1 + b[body]
            comp = bool(flags & 4) ^ bool(sz & 0x40000000)
            raw = struct.unpack_from("<I", b, body)[0] if comp else stored - (body - off)
            expected.append(
                dict(
                    path=norm(folder + "/" + name if folder else name),
                    folder_hash=fh,
                    file_hash=h,
                    offset=off,
                    stored_size=stored,
                    decoded_size=raw,
                    compressed=comp,
                    compression_toggle=bool(sz & 0x40000000),
                    unknown_size_flag=bool(sz & 0x80000000),
                    synthetic_path=False,
                    embedded_name_recovered=False,
                )
            )
    else:
        ver, ho, n = struct.unpack_from("<III", b)
        assert ver == 256 and d["type"] == "TES3" and d["version"] == 256
        hs = 12 + ho
        ns = 12 + 12 * n
        ds = hs + 8 * n
        for i in range(n):
            raw, off = struct.unpack_from("<II", b, 12 + 8 * i)
            name, _ = string(b, ns + struct.unpack_from("<I", b, 12 + 8 * n + 4 * i)[0])
            h = struct.unpack_from("<Q", b, hs + 8 * i)[0]
            expected.append(dict(path=norm(name), hash=h, offset=ds + off, stored_size=raw, decoded_size=raw))
    for e in entries:
        e["path"] = norm(e["path"])
    assert entries == expected, (arc, entries, expected)
    assert d["logical_stored_bytes"] == sum(x["stored_size"] for x in expected)
    assert d["decoded_file_bytes"] == sum(x["decoded_size"] for x in expected)
    assert d["compressed_members"] == sum(
        bool(
            x.get(
                "compressed",
                x.get("packed_size_field", 0) or any(c["packed_size_field"] for c in x.get("chunks", [])),
            )
        )
        for x in expected
    )
    members += len(entries)
print(
    f'PASS: {len(manifest["references"])} info/dump archives, {members} member records, {chunks} DX10 chunk records'
)
