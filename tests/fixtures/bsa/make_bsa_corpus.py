#!/usr/bin/env python3
"""Generate synthetic TES4-family BSA v103/v104/v105 reader fixtures.

This generator is deliberately independent of the C++ reader. It uses Python's
zlib and python-lz4 frame encoder, computes Bethesda BSA hashes, and emits a
manifest with exact extracted SHA-256 values.
"""
from __future__ import annotations

import hashlib
import json
import struct
import zlib
from dataclasses import dataclass
from pathlib import Path

import lz4.frame

ROOT = Path(__file__).resolve().parent
OUT = ROOT


def bsa_hash(name: str, is_folder: bool) -> int:
    name = name.replace('/', '\\').lower()
    ext = ''
    if not is_folder:
        dot = name.rfind('.')
        if dot >= 0:
            ext = name[dot:]
            name = name[:dot]
    n = name.encode('latin1')
    hb = bytearray(4)
    hb[0] = n[-1] if n else 0
    hb[1] = n[-2] if len(n) >= 3 else 0
    hb[2] = len(n) & 0xFF
    hb[3] = n[0] if n else 0
    h1 = struct.unpack('<I', hb)[0]
    if ext == '.kf':
        h1 |= 0x80
    elif ext == '.nif':
        h1 |= 0x8000
    elif ext == '.dds':
        h1 |= 0x8080
    elif ext == '.wav':
        h1 |= 0x80000000
    h2 = 0
    for b in n[1:max(1, len(n)-2)]:
        h2 = (h2 * 0x1003F + b) & 0xFFFFFFFF
    h3 = 0
    for b in ext.encode('latin1'):
        h3 = (h3 * 0x1003F + b) & 0xFFFFFFFF
    return (((h2 + h3) & 0xFFFFFFFF) << 32) | h1


@dataclass
class Item:
    path: str
    data: bytes
    toggle: bool = False
    lz4_linked: bool = True


def make_payloads():
    return {
        'meshes\\alpha.nif': b'Gamebryo File Format, Version 20.2.0.7\n' + bytes(range(64)) * 4,
        'misc\\repeat.txt': (b'Bethesda7z-BSA-repeat-' * 4096) + b'END',
        'misc\\empty.dat': b'',
        'sound\\raw.wav': b'RIFF' + struct.pack('<I', 4096) + b'WAVEfmt ' + bytes((i * 13 + 7) & 0xFF for i in range(4096)),
        'textures\\large.dds': b'DDS ' + (bytes(range(251)) * 900),
        'scripts\\linked.bin': bytes((i * 17 + (i // 97) * 3) & 0xFF for i in range(190_000)),
    }


def compress_body(version: int, data: bytes, linked: bool) -> bytes:
    if version >= 105:
        encoded = lz4.frame.compress(
            data,
            block_size=lz4.frame.BLOCKSIZE_MAX64KB,
            block_linked=linked,
            compression_level=0,
            content_checksum=True,
            block_checksum=True,
            store_size=True,
        )
    else:
        encoded = zlib.compress(data, 6)
    return struct.pack('<I', len(data)) + encoded


def build_bsa(version: int, items: list[Item], *, compressed_default: bool,
              embed_names: bool = False, extra_archive_flags: int = 0) -> bytes:
    assert version in (103, 104, 105)
    groups: dict[str, list[Item]] = {}
    for item in items:
        p = item.path.replace('/', '\\').lower()
        folder, _, filename = p.rpartition('\\')
        if not folder or not filename:
            raise ValueError(f'path must include folder and filename: {p}')
        groups.setdefault(folder, []).append(Item(p, item.data, item.toggle, item.lz4_linked))

    folders = []
    for folder, files in groups.items():
        files.sort(key=lambda i: bsa_hash(i.path.rsplit('\\', 1)[1], False))
        folders.append((folder, bsa_hash(folder, True), files))
    folders.sort(key=lambda t: t[1])

    flat = [(folder, fh, item) for folder, fh, files in folders for item in files]
    total_folder_name_length = sum(len(folder.encode('latin1')) + 1 for folder, _, _ in folders)
    total_file_name_length = sum(len(item.path.rsplit('\\', 1)[1].encode('latin1')) + 1 for _, _, item in flat)

    flags = 0x1 | 0x2 | extra_archive_flags
    if compressed_default:
        flags |= 0x4
    if embed_names and version >= 104:
        flags |= 0x100

    folder_record_size = 24 if version == 105 else 16
    header_size = 36
    folder_table_size = len(folders) * folder_record_size
    folder_blocks_start = header_size + folder_table_size

    folder_block_positions = []
    pos = folder_blocks_start
    for folder, _, files in folders:
        folder_block_positions.append(pos)
        pos += 1 + len(folder.encode('latin1')) + 1 + len(files) * 16
    name_table_start = pos
    data_start = name_table_start + total_file_name_length

    bodies = []
    data_pos = data_start
    file_meta = []
    for folder, fh, item in flat:
        filename = item.path.rsplit('\\', 1)[1]
        compressed = compressed_default ^ item.toggle
        body = bytearray()
        if embed_names and version >= 104:
            full = item.path.encode('latin1')
            if len(full) > 255:
                raise ValueError('embedded path too long')
            body.append(len(full))
            body += full
        if compressed:
            body += compress_body(version, item.data, item.lz4_linked)
        else:
            body += item.data
        if len(body) > 0x3FFFFFFF:
            raise ValueError('body too large')
        size_word = len(body) | (0x40000000 if item.toggle else 0)
        file_meta.append((folder, fh, filename, item, size_word, data_pos))
        bodies.append(bytes(body))
        data_pos += len(body)

    out = bytearray()
    out += b'BSA\0'
    out += struct.pack('<I', version)
    out += struct.pack('<I', 36)
    out += struct.pack('<I', flags)
    out += struct.pack('<I', len(folders))
    out += struct.pack('<I', len(flat))
    out += struct.pack('<I', total_folder_name_length)
    out += struct.pack('<I', total_file_name_length)
    out += struct.pack('<I', 0x103)  # broad synthetic content flags
    assert len(out) == 36

    for (folder, fh, files), block_pos in zip(folders, folder_block_positions):
        out += struct.pack('<Q', fh)
        out += struct.pack('<I', len(files))
        stored_offset = block_pos + total_file_name_length
        if version == 105:
            out += struct.pack('<I', 0)
            out += struct.pack('<Q', stored_offset)
        else:
            out += struct.pack('<I', stored_offset)

    meta_iter = iter(file_meta)
    ordered_meta = []
    for folder, fh, files in folders:
        fb = folder.encode('latin1')
        out.append(len(fb) + 1)
        out += fb + b'\0'
        for _ in files:
            m = next(meta_iter)
            ordered_meta.append(m)
            _, _, filename, _, size_word, offset = m
            out += struct.pack('<QII', bsa_hash(filename, False), size_word, offset)

    for _, _, filename, _, _, _ in ordered_meta:
        out += filename.encode('latin1') + b'\0'
    for body in bodies:
        out += body
    assert len(out) == data_pos
    return bytes(out)


def main():
    payload = make_payloads()
    cases = [
        (
            'synthetic_v103_mixed.bsa', 103,
            [Item('meshes\\alpha.nif', payload['meshes\\alpha.nif']),
             Item('misc\\repeat.txt', payload['misc\\repeat.txt'], toggle=True),
             Item('misc\\empty.dat', payload['misc\\empty.dat'], toggle=True)],
            dict(compressed_default=False, embed_names=False, extra_archive_flags=0x100),
        ),
        (
            'synthetic_v104_embed_mixed.bsa', 104,
            [Item('meshes\\alpha.nif', payload['meshes\\alpha.nif']),
             Item('sound\\raw.wav', payload['sound\\raw.wav'], toggle=True),
             Item('misc\\empty.dat', payload['misc\\empty.dat'])],
            dict(compressed_default=True, embed_names=True),
        ),
        (
            'synthetic_v105_lz4_mixed.bsa', 105,
            [Item('textures\\large.dds', payload['textures\\large.dds'], lz4_linked=False),
             Item('scripts\\linked.bin', payload['scripts\\linked.bin'], lz4_linked=True),
             Item('sound\\raw.wav', payload['sound\\raw.wav'], toggle=True)],
            dict(compressed_default=True, embed_names=True),
        ),
    ]

    manifest = {'format': 'Bethesda TES4-family BSA synthetic differential corpus', 'cases': []}
    for name, version, items, opts in cases:
        blob = build_bsa(version, items, **opts)
        (OUT / name).write_bytes(blob)
        manifest['cases'].append({
            'archive': name,
            'version': version,
            'archive_sha256': hashlib.sha256(blob).hexdigest(),
            'archive_size': len(blob),
            'compressed_default': opts['compressed_default'],
            'embed_names': bool(opts.get('embed_names', False) and version >= 104),
            'v103_0x100_set_but_not_embed': bool(version == 103 and opts.get('extra_archive_flags', 0) & 0x100),
            'files': [
                {
                    'path': i.path.replace('/', '\\').lower(),
                    'size': len(i.data),
                    'sha256': hashlib.sha256(i.data).hexdigest(),
                    'compression_toggle': i.toggle,
                    'effective_compressed': bool(opts['compressed_default'] ^ i.toggle),
                    'lz4_linked': i.lz4_linked if version == 105 and (opts['compressed_default'] ^ i.toggle) else None,
                }
                for i in items
            ],
        })
    (OUT / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n', encoding='utf-8')
    print(json.dumps(manifest, indent=2))


if __name__ == '__main__':
    main()
