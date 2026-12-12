"""Deterministic test corpora for the BSArch differential tests.

Every file is generated from SHA-256 in counter mode, so a corpus is byte-for-byte the same on every
machine and Python version. tests/fixtures/bsarch_reference.json records the hashes of the archives
BSArch v1.1 (-mt:no) packs from these corpora; tests/bsarch_diff.py checks 7BSA against them.

    python tests/bsarch_corpus.py <out-dir> [corpus ...]

writes <out-dir>/<corpus>/Data/... for each corpus (default: all).
"""

import hashlib
import os
import struct
import sys
from pathlib import Path

MiB = 1 << 20


def stream(seed, n):
    """n pseudo-random bytes (incompressible)."""
    out = bytearray()
    i = 0
    while len(out) < n:
        out += hashlib.sha256(f"{seed}:{i}".encode()).digest()
        i += 1
    return bytes(out[:n])


WORDS = [
    b"vertex",
    b"normal",
    b"tangent",
    b"bone",
    b"skin",
    b"shape",
    b"index",
    b"block",
    b"NiNode",
    b"BSTriShape",
    b"alpha",
    b"material",
    b"0.000",
    b"1.000",
    b"-1.000",
    b"\x00\x00",
]


def text(seed, n):
    """n bytes of repetitive, compressible data."""
    rnd = stream(seed, n // 4 + 64)
    out = bytearray()
    i = 0
    while len(out) < n:
        out += WORDS[rnd[i % len(rnd)] & 15] + b" " + str(rnd[(i + 1) % len(rnd)]).encode() + b" "
        i += 2
    return bytes(out[:n])


def mixed(seed, n):
    """Half compressible, half random, in 4 KiB runs."""
    out = bytearray()
    k = 0
    while len(out) < n:
        out += (text if k % 2 == 0 else stream)(f"{seed}/{k}", 4096)
        k += 1
    return bytes(out[:n])


# --- DDS -------------------------------------------------------------------------------------

BLOCK = {
    "DXT1": 8,
    "ATI1": 8,
    "BC4U": 8,
    "BC4S": 8,
    "DXT3": 16,
    "DXT5": 16,
    "ATI2": 16,
    "BC5U": 16,
    "BC5S": 16,
}
DX10_BLOCK = {
    70: 8,
    71: 8,
    72: 8,
    79: 8,
    80: 8,
    81: 8,
    73: 16,
    74: 16,
    75: 16,
    76: 16,
    77: 16,
    78: 16,
    82: 16,
    83: 16,
    84: 16,
    94: 16,
    95: 16,
    96: 16,
    97: 16,
    98: 16,
    99: 16,
}
DX10_BPP = {
    2: 128,
    10: 64,
    24: 32,
    28: 32,
    29: 32,
    61: 8,
    49: 16,
    65: 8,
    85: 16,
    86: 16,
    87: 32,
    88: 32,
    91: 32,
    41: 32,
    56: 16,
}


def mip_size(w, h, block=None, bpp=None, mip=0):
    w = max(1, w >> mip)
    h = max(1, h >> mip)
    if block:
        return ((w + 3) // 4) * ((h + 3) // 4) * block
    return ((w * bpp + 7) // 8) * h


def dds(
    seed,
    w,
    h,
    mips,
    fourcc=None,
    dxgi=None,
    rgb=None,
    cube=False,
    dx10_cube=False,
    extra=0,
    payload=None,
    caps2=0,
):
    """A DDS file. fourcc: legacy FourCC; dxgi: DX10 header; rgb: (pf_flags, bits, r, g, b, a)."""
    if fourcc is not None:
        block, bpp = (BLOCK.get(fourcc) if isinstance(fourcc, str) else None), None
        if not isinstance(fourcc, str):  # numeric D3DFMT FourCC (e.g. 113 = A16B16G16R16F)
            bpp = {36: 64, 110: 64, 111: 16, 112: 32, 113: 64, 114: 32, 115: 64, 116: 128}[fourcc]
    elif dxgi is not None:
        block, bpp = DX10_BLOCK.get(dxgi), DX10_BPP.get(dxgi)
    else:
        block, bpp = None, rgb[1]
    n = max(mips, 1)
    size = sum(mip_size(w, h, block, bpp, m) for m in range(n))
    if cube or dx10_cube:
        size *= 6
    flags = 0x1 | 0x2 | 0x4 | 0x1000 | 0x20000 | (0x80000 if block else 0x8)
    pitch = mip_size(w, h, block, bpp) if block else (w * bpp + 7) // 8
    caps = 0x1000 | (0x400008 if mips > 1 else 0) | (0x8 if cube else 0)
    if cube:
        caps2 |= 0xFE00
    if fourcc is not None:
        cc = fourcc.encode() if isinstance(fourcc, str) else struct.pack("<I", fourcc)
        pf = struct.pack("<II4sIIIII", 32, 0x4, cc, 0, 0, 0, 0, 0)
    elif dxgi is not None:
        pf = struct.pack("<II4sIIIII", 32, 0x4, b"DX10", 0, 0, 0, 0, 0)
    else:
        pf = struct.pack("<II4sIIIII", 32, rgb[0], b"\0\0\0\0", rgb[1], rgb[2], rgb[3], rgb[4], rgb[5])
    head = struct.pack("<4sIIIIIII", b"DDS ", 124, flags, h, w, pitch, 0, mips) + b"\0" * 44 + pf
    head += struct.pack("<IIIII", caps, caps2, 0, 0, 0)
    if dxgi is not None:
        head += struct.pack("<IIIII", dxgi, 3, 4 if dx10_cube else 0, 1, 0)
    body = payload if payload is not None else mixed(seed, size)
    assert len(body) == size, (seed, len(body), size)
    return head + body + stream(seed + "/extra", extra)


# --- Corpora ---------------------------------------------------------------------------------


def general():
    f = {}
    f["meshes/architecture/house01.nif"] = text("house", 64 * 1024)
    f["meshes/architecture/House02.nif"] = f["meshes/architecture/house01.nif"]  # shared data
    f["meshes/Actors/Character/_male/skeleton.nif"] = mixed("skeleton", 150_000)
    f["meshes/Actors/Character/animations/walk.hkx"] = mixed("walk", 40_000)
    f["meshes/a_b.nif"] = text("a_b", 3000)
    f["meshes/ab.nif"] = text("ab", 3000)
    f["meshes/AB2.nif"] = text("ab2", 3001)
    f["meshes/[x].nif"] = text("x", 777)
    f["meshes/~t.nif"] = text("t", 555)
    f["meshes/1.nif"] = text("1", 444)
    f["meshes/empty.nif"] = b""
    f["meshes/empty2.nif"] = b""
    f["meshes/one.nif"] = b"\x01"
    f["meshes/noise.bin"] = stream("noise", 256 * 1024)  # incompressible: compressed is larger
    f["meshes/big/terrain.btr"] = text("terrain", 9 * MiB)  # above 8 MiB: zlib level 9
    f["meshes/big/exact8.nif"] = text("exact8", 8 * MiB)  # exactly 8 MiB: libdeflate
    f["meshes/big/over8.nif"] = text("over8", 8 * MiB + 1)  # 8 MiB + 1: zlib
    f["meshes/big/noise12.bin"] = stream("noise12", 12 * MiB)  # incompressible, zlib
    f["meshes/dir.with.dots/file"] = text("dots", 1234)  # no extension, dots in the folder name
    f["textures/clutter/cup_d.dds"] = dds("cup", 64, 64, 7, fourcc="DXT1")
    f["textures/sky/sky_e.dds"] = dds("sky", 64, 64, 7, fourcc="DXT1", cube=True)
    f["sound/fx/door.wav"] = mixed("door", 20_000)
    f["sound/fx/door2.wav"] = f["sound/fx/door.wav"]
    f["sound/voice/mymod.esp/npc/line1.fuz"] = mixed("fuz", 9000)
    f["sound/voice/mymod.esp/npc/line1.lip"] = text("lip", 2000)
    f["sound/voice/mymod.esp/npc/line1_anim.hkx"] = text("lineanim", 3000)
    f["music/song.xwm"] = mixed("song", 30_000)
    f["strings/mymod_english.strings"] = text("strings", 5000)
    f["strings/mymod_english.dlstrings"] = text("dlstrings", 4000)
    f["strings/mymod_english.ilstrings"] = text("ilstrings", 3000)
    f["scripts/myscript.pex"] = mixed("pex", 6000)
    f["scripts/source/myscript.psc"] = text("psc", 7000)
    f["source/scripts/other.psc"] = text("psc2", 7000)
    f["interface/menu.swf"] = mixed("swf", 12_000)
    f["interface/translations/mymod_english.txt"] = text("translations", 800)
    f["materials/armor/plate.bgsm"] = text("bgsm", 600)
    f["seq/mymod.seq"] = stream("seq", 64)
    f["lodsettings/world.lod"] = text("lod", 300)
    f["trees/tree01.spt"] = mixed("spt", 5000)
    f["fonts/f.fnt"] = text("fnt", 900)
    f["menus/main.xml"] = text("menusxml", 1500)
    f["facegen/x.ctl"] = text("ctl", 400)
    f["video/intro.bik"] = stream("bik", 70_000)
    f["grass/g.gid"] = text("gid", 2222)
    f["vis/x.uvd"] = mixed("uvd", 3333)
    f["misc/data.bin"] = text("misc", 4444)
    f["shadersfx/s.fxp"] = text("fxp", 1111)
    f["dialogueviews/d.xml"] = text("dv", 999)
    f["distantlod/x.cmp"] = text("cmp", 1500)
    return f


def textures():
    f = {}
    dxt1 = dds("dxt1", 1024, 1024, 11, fourcc="DXT1")
    f["textures/armor/plate_d.dds"] = dxt1
    f["textures/armor/Plate_Copy_d.dds"] = dxt1  # whole texture shared
    # same mip tail as plate_d (only the last chunk is shared)
    tail = dxt1[128 + 524288 + 131072 :]
    f["textures/armor/plate_b_d.dds"] = dds(
        "dxt1b", 1024, 1024, 11, fourcc="DXT1", payload=stream("dxt1b", 524288 + 131072) + tail
    )
    f["textures/armor/plate_n.dds"] = dds("dxt5", 2048, 1024, 12, fourcc="DXT5")
    f["textures/armor/plate_m.dds"] = dds("ati2", 512, 512, 10, fourcc="ATI2")
    f["textures/armor/plate_s.dds"] = dds("bc4u", 256, 256, 9, fourcc="BC4U")
    f["textures/armor/bc4s.dds"] = dds("bc4s", 128, 128, 8, fourcc="BC4S")
    f["textures/armor/ati1.dds"] = dds("ati1", 128, 128, 8, fourcc="ATI1")
    f["textures/armor/bc5s.dds"] = dds("bc5s", 128, 128, 8, fourcc="BC5S")
    f["textures/armor/dxt3.dds"] = dds("dxt3", 256, 128, 9, fourcc="DXT3")
    f["textures/dx10/bc7.dds"] = dds("bc7", 1024, 512, 11, dxgi=98)
    f["textures/dx10/bc7_srgb.dds"] = dds("bc7s", 256, 256, 9, dxgi=99)
    f["textures/dx10/bc1_srgb.dds"] = dds("bc1s", 512, 512, 10, dxgi=72)
    f["textures/dx10/bc3_unorm.dds"] = dds("bc3dx10", 256, 256, 9, dxgi=77)
    f["textures/dx10/bc6h.dds"] = dds("bc6h", 128, 128, 8, dxgi=95)
    f["textures/dx10/r8.dds"] = dds("r8", 64, 64, 7, dxgi=61)
    f["textures/dx10/rgba_srgb.dds"] = dds("rgbasrgb", 64, 32, 7, dxgi=29)
    f["textures/dx10/r32f.dds"] = dds("r32f", 32, 32, 6, dxgi=41)
    f["textures/dx10/bc7_cube_e.dds"] = dds("bc7cube", 128, 128, 8, dxgi=98, dx10_cube=True)
    f["textures/rgb/bgra.dds"] = dds("bgra", 256, 128, 9, rgb=(0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000))
    f["textures/rgb/rgba.dds"] = dds("rgba", 64, 64, 7, rgb=(0x41, 32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000))
    f["textures/rgb/xrgb.dds"] = dds("xrgb", 64, 64, 7, rgb=(0x40, 32, 0xFF0000, 0xFF00, 0xFF, 0))
    f["textures/rgb/rgb24.dds"] = dds("rgb24", 64, 64, 7, rgb=(0x40, 24, 0xFF0000, 0xFF00, 0xFF, 0))
    f["textures/rgb/rgb24_odd.dds"] = dds(
        "rgb24odd", 33, 17, 1, rgb=(0x40, 24, 0xFF0000, 0xFF00, 0xFF, 0), extra=2
    )
    f["textures/rgb/b5g6r5.dds"] = dds("565", 128, 64, 8, rgb=(0x40, 16, 0xF800, 0x07E0, 0x001F, 0))
    f["textures/rgb/b5g5r5a1.dds"] = dds("5551", 64, 64, 7, rgb=(0x41, 16, 0x7C00, 0x03E0, 0x001F, 0x8000))
    f["textures/rgb/a8.dds"] = dds("a8", 64, 64, 7, rgb=(0x2, 8, 0, 0, 0, 0xFF))
    f["textures/rgb/l8.dds"] = dds("l8", 64, 64, 7, rgb=(0x20000, 8, 0xFF, 0, 0, 0))
    f["textures/rgb/a8l8.dds"] = dds("a8l8", 64, 64, 7, rgb=(0x20001, 16, 0xFF, 0, 0, 0xFF00))
    f["textures/rgb/rgba16f.dds"] = dds("rgba16f", 64, 64, 7, fourcc=113)
    f["textures/sky/sky_e.dds"] = dds("cube", 256, 256, 9, fourcc="DXT1", cube=True)
    f["textures/sky/sky2_e.dds"] = f["textures/sky/sky_e.dds"]  # cubemap name: may share
    f["textures/sky/sky.dds"] = f["textures/sky/sky_e.dds"]  # same data, not a cubemap name
    f["textures/misc/mips0.dds"] = dds("mips0", 64, 64, 0, fourcc="DXT1")
    f["textures/misc/one_mip.dds"] = dds("onemip", 1024, 1024, 1, fourcc="DXT1")
    f["textures/misc/npot.dds"] = dds("npot", 300, 200, 9, fourcc="DXT5")
    f["textures/misc/tiny.dds"] = dds("tiny", 1, 1, 1, fourcc="DXT1")
    f["textures/misc/tall.dds"] = dds("tall", 16, 4096, 13, fourcc="DXT5")
    f["textures/misc/junk.dds"] = dds("junk", 128, 128, 8, fourcc="DXT1", extra=100)
    f["textures/misc/zero_mips_flat.dds"] = dds("flat", 512, 512, 1, fourcc="DXT5", payload=bytes(512 * 512))
    f["textures/big/big_d.dds"] = dds("big", 4096, 4096, 13, fourcc="DXT5")  # 16 MiB mip 0: zlib
    return f


def many():
    """Many files with names that sort differently by case, digits and punctuation."""
    f = {}
    folders = [
        "meshes",
        "Meshes2",
        "meshes_x",
        "textures",
        "a",
        "A_b",
        "ab",
        "b",
        "z",
        "_u",
        "~t",
        "1st",
        "10th",
        "2nd",
    ]
    stems = ["a", "B", "c_d", "cD", "c.d", "e1", "e10", "e2", "_f", "~g", "h-i", "h i", "Zz", "zA"]
    k = 0
    for d in folders:
        for sub in ["", "/sub", "/Sub_2", "/sub1/deeper"]:
            for s in stems:
                k += 1
                if k % 3:
                    continue
                f[f"{d}{sub}/{s}.nif"] = text(f"many{k}", 100 + (k * 37) % 4000)
    return f


def morrowind():
    f = {}
    f["meshes/a.nif"] = text("mw_a", 3000)
    f["meshes/B.nif"] = text("mw_b", 4000)
    f["meshes/_u.nif"] = text("mw_u", 100)
    f["meshes/Zz.nif"] = text("mw_zz", 200)
    f["Icons/x.dds"] = dds("mw_icon", 32, 32, 6, fourcc="DXT1")
    f["Icons/y.dds"] = f["Icons/x.dds"]
    f["bookart/page.tga"] = mixed("tga", 5000)
    f["splash/splash.tga"] = mixed("splash", 9000)
    f["meshes/empty.nif"] = b""
    return f


# Update sequences for the 7-Zip tests: create from *_base, add files (*_full), replace one file's
# content (*_mod), rename a file (*_ren), delete the added files (*_del). Each step's expected
# archive is BSArch's archive of the matching folder.
def upd_base():
    f = {}
    f["meshes/ab.nif"] = text("u_ab", 3000)
    f["meshes/AB2.nif"] = text("u_ab2", 3001)
    f["meshes/a_b.nif"] = text("u_a_b", 2999)
    f["meshes/Actors/skeleton.nif"] = mixed("u_skel", 40_000)
    f["meshes/Actors/_male/body.nif"] = mixed("u_body", 30_000)
    f["meshes/empty.nif"] = b""
    f["meshes/big/terrain.btr"] = text("u_terrain", 9 * MiB)
    f["meshes/noise.bin"] = stream("u_noise", 20_000)
    f["sound/fx/door.wav"] = mixed("u_door", 8000)
    f["sound/fx/door2.wav"] = f["sound/fx/door.wav"]
    f["sound/voice/mod.esp/npc/l1.fuz"] = mixed("u_fuz", 5000)
    f["sound/voice/mod.esp/npc/l1.lip"] = text("u_lip", 900)
    f["strings/mod_english.strings"] = text("u_str", 2000)
    f["scripts/s.pex"] = mixed("u_pex", 3000)
    f["interface/menu.swf"] = mixed("u_swf", 6000)
    f["misc/data.bin"] = text("u_misc", 1500)
    return f


UPD_ADDED = ["meshes/zz_added/new1.nif", "meshes/AddedFile.nif", "sound/fx/added.wav", "scripts/added.pex"]


def upd_full():
    f = upd_base()
    f["meshes/zz_added/new1.nif"] = text("u_new1", 5000)
    f["meshes/AddedFile.nif"] = f["meshes/ab.nif"]  # shares data with an existing file
    f["sound/fx/added.wav"] = mixed("u_added", 4000)
    f["scripts/added.pex"] = mixed("u_addedpex", 2500)
    return f


def upd_mod():
    f = upd_full()
    f["meshes/ab.nif"] = text("u_ab_changed", 3500)
    return f


def upd_ren():
    f = upd_mod()
    f["meshes/renamed.nif"] = f.pop("meshes/AB2.nif")
    return f


def upd_del():
    f = upd_ren()
    for p in UPD_ADDED:
        del f[p]
    return f


# Morrowind archives store lower-case names, and BSArch sorts Morrowind file lists by case-sensitive
# name. So after the first step, the files that come out of the archive have lower-case names: these
# are the folders BSArch would pack for the Morrowind steps.
def lower_names(files, keep=()):
    return {(k if k in keep else k.lower()): v for k, v in files.items()}


def upd3_full():
    return lower_names(upd_full(), keep=UPD_ADDED)


def upd3_mod():
    return lower_names(upd_mod())


def upd3_ren():
    return lower_names(upd_ren())


def upd3_del():
    return lower_names(upd_del())


def tupd_base():
    f = {}
    f["textures/armor/plate_d.dds"] = dds("t_plate", 256, 256, 9, fourcc="DXT1")
    f["textures/armor/plate_n.dds"] = dds("t_platen", 128, 128, 8, fourcc="DXT5")
    f["textures/armor/Plate_Copy_d.dds"] = f["textures/armor/plate_d.dds"]
    f["textures/dx10/bc7.dds"] = dds("t_bc7", 64, 64, 7, dxgi=98)
    f["textures/rgb/rgb24.dds"] = dds("t_rgb24", 32, 32, 6, rgb=(0x40, 24, 0xFF0000, 0xFF00, 0xFF, 0))
    f["textures/rgb/bgra.dds"] = dds("t_bgra", 32, 32, 6, rgb=(0x41, 32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000))
    f["textures/sky/sky_e.dds"] = dds("t_cube", 64, 64, 7, fourcc="DXT1", cube=True)
    f["textures/big/big_d.dds"] = dds("t_big", 2048, 2048, 12, fourcc="DXT5")
    return f


TUPD_ADDED = ["textures/added/new_d.dds", "textures/armor/AddedCopy_d.dds"]


def tupd_full():
    f = tupd_base()
    f["textures/added/new_d.dds"] = dds("t_new", 128, 64, 8, fourcc="DXT1")
    f["textures/armor/AddedCopy_d.dds"] = f["textures/armor/plate_n.dds"]
    return f


def tupd_mod():
    f = tupd_full()
    f["textures/armor/plate_n.dds"] = dds("t_platen_changed", 128, 128, 8, fourcc="DXT5")
    return f


def tupd_ren():
    f = tupd_mod()
    f["textures/armor/renamed_d.dds"] = f.pop("textures/rgb/bgra.dds")
    return f


def tupd_del():
    f = tupd_ren()
    for p in TUPD_ADDED:
        del f[p]
    return f


# Inputs BSArch refuses (or handles specially); 7BSA must refuse the same ones.
def err_baddds():
    return {
        "textures/broken.dds": b"DDS " + bytes(60),
        "textures/ok.dds": dds("e_ok", 64, 64, 7, fourcc="DXT1"),
    }


def err_xbox():
    d = bytearray(dds("e_xbox", 64, 64, 7, dxgi=71))
    d[84:88] = b"XBOX"
    return {"textures/xbox.dds": bytes(d[:148]) + bytes(16) + bytes(d[148:])}


def err_unsupported():  # 24-bit RGB with masks BSArch doesn't know
    return {"textures/odd.dds": dds("e_odd", 32, 32, 6, rgb=(0x40, 24, 0xFF, 0xFF00, 0xFF0000, 0))}


def err_volume():
    d = bytearray(dds("e_vol", 32, 32, 6, fourcc="DXT1"))
    d[112:116] = (0x200000).to_bytes(4, "little")
    return {"textures/volume.dds": bytes(d)}


def err_array():
    d = bytearray(dds("e_arr", 32, 32, 6, dxgi=98))
    d[140:144] = (2).to_bytes(4, "little")
    return {"textures/array.dds": bytes(d)}


def err_short():
    return {"textures/short.dds": dds("e_short", 256, 256, 9, fourcc="DXT5")[:-100]}


def err_root():  # a file outside any folder: only Morrowind archives take it
    return {"root.nif": text("e_root", 500), "meshes/a.nif": text("e_a", 500)}


def err_longfolder():  # folder part longer than a BSA folder record allows
    return {("a" * 100) + "/" + ("b" * 100) + "/" + ("c" * 60) + "/x.nif": text("e_long", 300)}


def err_longembed():  # texture-only BSA: embedded names can't exceed 255 bytes
    return {"textures/" + ("d" * 120) + "/" + ("e" * 120) + "/x.dds": dds("e_le", 16, 16, 5, fourcc="DXT1")}


CORPORA = {
    "general": general,
    "textures": textures,
    "many": many,
    "morrowind": morrowind,
    "upd_base": upd_base,
    "upd_full": upd_full,
    "upd_mod": upd_mod,
    "upd_ren": upd_ren,
    "upd_del": upd_del,
    "upd3_full": upd3_full,
    "upd3_mod": upd3_mod,
    "upd3_ren": upd3_ren,
    "upd3_del": upd3_del,
    "tupd_base": tupd_base,
    "tupd_full": tupd_full,
    "tupd_mod": tupd_mod,
    "tupd_ren": tupd_ren,
    "tupd_del": tupd_del,
    "err_baddds": err_baddds,
    "err_xbox": err_xbox,
    "err_unsupported": err_unsupported,
    "err_volume": err_volume,
    "err_array": err_array,
    "err_short": err_short,
    "err_root": err_root,
    "err_longfolder": err_longfolder,
    "err_longembed": err_longembed,
}


def write(root, name):
    files = CORPORA[name]()
    data = Path(root) / name / "Data"
    for rel, content in files.items():
        p = data / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(content)
    return data


if __name__ == "__main__":
    out = sys.argv[1]
    for name in sys.argv[2:] or list(CORPORA):
        print(write(out, name))
