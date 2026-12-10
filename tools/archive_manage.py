#!/usr/bin/env python3
"""Multi-source Bethesda archive packing. Native codecs; private staged inputs.

A new output directory is published only after every archive passes readback.
No writes to source paths. ASCII by default; opt-in strict legacy code pages or UTF-8.
"""

import argparse
import fnmatch
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import sys
import tempfile

PROFILES = {
    "tes3": ("TES3", 256),
    "tes4": ("BSA", 103),
    "fo3": ("BSA", 104),
    "fnv": ("BSA", 104),
    "tes5": ("BSA", 104),
    "sse": ("BSA", 105),
    "fo4": ("GNRL", 1),
    "fo4dds": ("DX10", 1),
    "sf1": ("GNRL", 2),
    "sf1dds": ("DX10", 3),
}
PAIR_PROFILES = {"fo4pair": ("fo4", "fo4dds"), "sf1pair": ("sf1", "sf1dds")}
LIMIT = 2 << 30
MAX_U64 = (1 << 64) - 1


def effective_cpu_count():
    """Respect process CPU affinity and visible cgroup-v2 CPU quotas.
    Explicit thread settings are never rewritten. Quotas are rounded up to
    permit use of a fractional CPU. Unknown layouts fall back to affinity.
    """
    count = getattr(os, "process_cpu_count", os.cpu_count)() or 1
    if hasattr(os, "sched_getaffinity"):
        try:
            count = min(count, len(os.sched_getaffinity(0)))
        except OSError:
            pass
    if sys.platform.startswith("linux"):
        try:
            root = Path("/sys/fs/cgroup")
            rel = next(
                line.split(":", 2)[2]
                for line in Path("/proc/self/cgroup").read_text().splitlines()
                if line.startswith("0::")
            )
            # Never follow an unexpected path outside the visible cgroup root.
            rel = Path(rel.lstrip("/"))
            if ".." in rel.parts:
                raise ValueError("unexpected cgroup path")
            group = root / rel
            if not group.is_dir():
                group = root
            for directory in (group, *group.parents):
                if directory != root and root not in directory.parents:
                    break
                try:
                    quota, period = (directory / "cpu.max").read_text().split()
                    if quota != "max":
                        q, p = int(quota), int(period)
                        if q > 0 and p > 0:
                            count = min(count, (q + p - 1) // p)
                except (OSError, ValueError):
                    pass
        except (OSError, StopIteration, ValueError):
            pass
    return max(1, min(64, count))


def ascii_lower(name):
    return name.translate(str.maketrans("ABCDEFGHIJKLMNOPQRSTUVWXYZ", "abcdefghijklmnopqrstuvwxyz"))


def safe_name(name, encoding="ascii"):
    name = name.replace("\\", "/")
    if any(ord(c) < 32 or 127 <= ord(c) <= 159 or c in ':*?"<>|' for c in name):
        raise ValueError(f"unsafe or non-ASCII path: {name!r}")
    name = ascii_lower(name)
    name.encode(encoding, errors="strict")
    for c in name.split("/"):
        if (
            not c
            or c in (".", "..")
            or c[-1] in ". "
            or c.split(".")[0]
            in {
                "con",
                "prn",
                "aux",
                "nul",
                "conin$",
                "conout$",
                *(f"{p}{i}" for p in ("com", "lpt") for i in "0123456789¹²³"),
            }
        ):
            raise ValueError(f"unsafe path component: {name!r}")
    return name


def walk(root, encoding="ascii", excluded=()):
    for base, dirs, files in os.walk(root, followlinks=False):
        for d in dirs:
            if (Path(base) / d).is_symlink():
                raise ValueError(f"symlink input directory: {Path(base)/d}")
        for f in files:
            p = Path(base) / f
            if excluded and p.resolve() in excluded:
                continue
            if not stat.S_ISREG(p.lstat().st_mode):
                raise ValueError(f"nonregular input: {p}")
            yield safe_name(p.relative_to(root).as_posix(), encoding), p


def sha(path, skip=0):
    with path.open("rb") as f:
        f.seek(skip)
        return hashlib.file_digest(f, "sha256").hexdigest()


def identity(path, texture=False):
    if not texture:
        return (path.stat().st_size, sha(path))
    with path.open("rb") as f:
        h = f.read(148)
    if len(h) < 128 or h[:4] != b"DDS ":
        raise ValueError(f"not a DDS file: {path}")
    offset = 148 if h[84:88] == b"DX10" else 128
    if len(h) < offset:
        raise ValueError(f"short DDS header: {path}")
    height, width = struct.unpack_from("<II", h, 12)
    mips = max(1, struct.unpack_from("<I", h, 28)[0])
    # Compare semantic DDS format and cube status in addition to pixels.
    # Legacy DDS and DX10 headers intentionally have different bytes.
    if offset == 148:
        dxgi, dimension, misc, array, _ = struct.unpack_from("<5I", h, 128)
        if dimension != 3 or array != 1:
            raise ValueError(f"unsupported DDS dimensionality: {path}")
        cube = bool(misc & 4)
    else:
        pf, cc, bits, r, g, b, a = struct.unpack_from("<7I", h, 80)
        dxgi = 0
        if pf & 4:
            dxgi = {
                b"DXT1": 71,
                b"DXT3": 74,
                b"DXT5": 77,
                b"ATI1": 80,
                b"BC4U": 80,
                b"BC4S": 81,
                b"ATI2": 83,
                b"BC5U": 83,
                b"BC5S": 84,
                b"RGBG": 68,
                b"GRGB": 69,
                b"YUY2": 107,
            }.get(h[84:88], 0)
            if not dxgi:
                # Legacy numeric D3DFORMAT identifiers supported by the C++
                # DX10 writer. Match its semantic readback map.
                dxgi = {36: 11, 110: 13, 111: 54, 112: 34, 113: 10, 114: 41, 115: 16, 116: 2}.get(cc, 0)
        if not dxgi and pf & 0x40:
            dxgi = {
                (32, 0xFF, 0xFF00, 0xFF0000, 0xFF000000): 28,
                (32, 0xFF0000, 0xFF00, 0xFF, 0xFF000000): 87,
                (32, 0xFF0000, 0xFF00, 0xFF, 0): 88,
                (32, 0x3FF00000, 0xFFC00, 0x3FF, 0xC0000000): 24,
                (32, 0xFFFF, 0xFFFF0000, 0, 0): 35,
                (32, 0xFFFFFFFF, 0, 0, 0): 41,
                (16, 0xF800, 0x7E0, 0x1F, 0): 85,
                (16, 0x7C00, 0x3E0, 0x1F, 0x8000): 86,
                (16, 0xF00, 0xF0, 0xF, 0xF000): 115,
                (16, 0xFF, 0, 0, 0xFF00): 49,
                (16, 0xFFFF, 0, 0, 0): 56,
                (8, 0xFF, 0, 0, 0): 61,
            }.get((bits, r, g, b, a), 0)
        if not dxgi and pf & 0x20000:
            dxgi = {(16, 0xFFFF, 0, 0, 0): 56, (16, 0xFF, 0, 0, 0xFF00): 49, (8, 0xFF, 0, 0, 0): 61}.get(
                (bits, r, g, b, a), 0
            )
        if not dxgi and pf & 2 and bits == 8 and a == 255:
            dxgi = 65
        cube = bool(struct.unpack_from("<I", h, 112)[0] & 0x200)
    if not dxgi:
        raise ValueError(f"unrecognized DDS pixel format: {path}")
    return (path.stat().st_size - offset, sha(path, offset), width, height, mips, dxgi, cube)


def invoke(args, limit_ok=False, *, env=None):
    p = subprocess.run([str(x) for x in args], capture_output=True, text=True, encoding="utf-8", env=env)
    if p.returncode and not (limit_ok and p.returncode == 3):
        raise RuntimeError(f"{Path(args[0]).name} exit {p.returncode}: {p.stderr.strip()}")
    return p


def get_codec(profile, codec, backend):
    kind, version = PROFILES[profile]
    if profile == "tes3":
        return kind, version, "store"
    if codec == "default":
        codec = "lz4f" if profile == "sse" else "lz4" if profile == "sf1dds" else "zlib"
    allowed = (
        {"store", "lz4f"}
        if profile == "sse"
        else {"store", "zlib", "lz4"} if profile.startswith("sf1") else {"store", "zlib"}
    )
    if codec not in allowed:
        raise ValueError(f"{codec} unsupported for {profile}")
    if profile.startswith("sf1") and codec != "store":
        version = 3 if codec == "lz4" else 2
    return kind, version, backend if codec == "zlib" else codec


def is_archive(path):
    with path.open("rb") as f:
        magic = f.read(4)
    if magic in (b"BSA\0", b"BTDX", b"\0\1\0\0"):
        return True
    if path.suffix.lower() in (".bsa", ".ba2"):
        raise ValueError(f"invalid archive magic: {path}")
    return False


def bounded_int(low, high):
    def parse(value):
        try:
            n = int(value, 0)
        except ValueError:
            raise argparse.ArgumentTypeError("invalid integer")
        if not low <= n <= high:
            raise argparse.ArgumentTypeError(f"expected {low}..{high}")
        return n

    return parse


def main(argv=None):
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument(
        "--encoding",
        choices=("ascii", "cp1252", "cp1250", "utf8"),
        default="ascii",
        help="strict output member-name encoding",
    )
    p.add_argument(
        "--source-encoding",
        choices=("ascii", "cp1252", "cp1250", "utf8"),
        help="archive input name encoding; defaults to output encoding",
    )
    p.add_argument("--bin-dir", required=True, type=Path)
    p.add_argument("--profile", required=True, choices=(*PROFILES, *PAIR_PROFILES))
    p.add_argument("--codec", choices=("store", "default", "zlib", "lz4", "lz4f"), default="store")
    p.add_argument("--main-codec", choices=("store", "default", "zlib", "lz4", "lz4f"))
    p.add_argument("--texture-codec", choices=("store", "default", "zlib", "lz4", "lz4f"))
    p.add_argument(
        "--loose-routing",
        choices=("auto", "main", "textures"),
        default="auto",
        help="pair only: AUTO streams DDS under textures/; main preserves all loose bytes",
    )
    p.add_argument(
        "--conflicts",
        choices=("later", "error"),
        default="later",
        help="reject different-content or type-conflicting duplicates with error",
    )
    p.add_argument("--require-pair", action="store_true", help="reject if either pair group is empty")
    p.add_argument("--zlib-backend", choices=("libdeflate", "zlib"), default="libdeflate")
    p.add_argument(
        "--libdeflate-level",
        type=lambda s: (
            s if s in ("auto", "content", "best", "segmented", "segmented-linked") else bounded_int(1, 12)(s)
        ),
        default=12,
        help="libdeflate compression level 1..12, auto, content, best, segmented or segmented-linked (default 12)",
    )
    p.add_argument(
        "--libdeflate-max-mib",
        type=bounded_int(1, 256),
        default=None,
        help="maximum buffered input or segmented fragment size; larger members use streaming zlib except in segmented or segmented-linked mode (fixed default 32 MiB; adaptive modes 128 MiB; explicit up to 256 MiB)",
    )
    p.add_argument(
        "--force-compression",
        action="store_true",
        help="keep compressed payloads even when larger than stored bytes",
    )
    p.add_argument("--share", choices=("yes", "no"), default="yes")
    p.add_argument("--threads", type=lambda s: s if s == "auto" else bounded_int(1, 64)(s), default=1)
    p.add_argument("--lz4-level", type=lambda s: s if s == "auto" else bounded_int(1, 12)(s), default=12)
    p.add_argument("--memory-mib", type=bounded_int(1, 16384), default=512)
    p.add_argument(
        "--process-limit-mib",
        type=bounded_int(1, 16384),
        help="optional native process address-space/commit limit, not RSS",
    )
    p.add_argument("--af", type=bounded_int(0, 0xFFFFFFFF))
    p.add_argument("--ff", type=bounded_int(0, 0xFFFFFFFF))
    split = p.add_mutually_exclusive_group()
    split.add_argument("--split-gib", type=bounded_int(0, 16384))
    split.add_argument("--split-bytes", type=bounded_int(0, MAX_U64))
    p.add_argument("--mask-scope", choices=("path", "basename"), default="path")
    p.add_argument(
        "--exclude-source-file",
        action="append",
        type=Path,
        default=[],
        help="exclude exact loose paths during directory scans",
    )
    p.add_argument(
        "--include",
        action="append",
        default=[],
        help="comma-separated, ASCII case-insensitive wildcard masks",
    )
    p.add_argument("--exclude", action="append", default=[])
    p.add_argument(
        "--file-root",
        type=Path,
        help="root for direct loose inputs; default is parent directory name + filename",
    )
    p.add_argument("--output", required=True, type=Path, help="new output directory")
    p.add_argument(
        "--name", required=True, help="archive basename (merged.ba2), or pair stem (Merged) without extension"
    )
    p.add_argument(
        "sources", nargs="+", type=Path, help="folders, files or archives in priority order (last wins)"
    )
    a = p.parse_args(argv)
    native_env = (
        None
        if a.process_limit_mib is None
        else dict(os.environ, SEVENBSA_PROCESS_LIMIT_MIB=str(a.process_limit_mib))
    )

    def native(args, limit_ok=False):
        return invoke(args, limit_ok, env=native_env)

    if a.threads == "auto":
        a.threads = effective_cpu_count()
    if a.libdeflate_max_mib is None:
        a.libdeflate_max_mib = (
            128 if a.libdeflate_level in ("auto", "content", "best", "segmented", "segmented-linked") else 32
        )
    source_encoding = a.source_encoding or a.encoding
    enc_args = [] if a.encoding == "ascii" else [a.encoding]
    pair = a.profile in PAIR_PROFILES
    if not pair and (a.main_codec or a.texture_codec or a.require_pair or a.loose_routing != "auto"):
        raise ValueError("pair-specific option requires fo4pair or sf1pair")
    if pair:
        profiles = PAIR_PROFILES[a.profile]
        configs = {
            k: (p, *get_codec(p, c or a.codec, a.zlib_backend))
            for k, p, c in zip(("GNRL", "DX10"), profiles, (a.main_codec, a.texture_codec))
        }
        kind, version, method = "PAIR", None, None
    else:
        kind, version, method = get_codec(a.profile, a.codec, a.zlib_backend)
        configs = {kind: (a.profile, kind, version, method)}
    if (a.libdeflate_level != 12 or a.libdeflate_max_mib != 32) and not any(
        c[3] == "libdeflate" for c in configs.values()
    ):
        raise ValueError("libdeflate tuning requires a libdeflate target")
    if a.lz4_level != 12 and not any(c[3] in ("lz4", "lz4f") for c in configs.values()):
        raise ValueError("LZ4 tuning requires an LZ4 target")
    legacy = kind in ("BSA", "TES3")
    if kind != "BSA" and (a.af is not None or a.ff is not None):
        raise ValueError("archive/file flags require TES4-family BSA")
    if (
        safe_name(a.name, "utf8") != ascii_lower(a.name)
        or "/" in a.name
        or "\\\\" in a.name
        or (not pair and Path(a.name).suffix.lower() != (".bsa" if legacy else ".ba2"))
        or (pair and Path(a.name).suffix.lower() in (".bsa", ".ba2"))
    ):
        raise ValueError("invalid output basename or extension")
    requested = (
        a.split_bytes
        if a.split_bytes is not None
        else (a.split_gib << 30 if a.split_gib is not None else (LIMIT if legacy else 0))
    )
    if legacy and requested > LIMIT:
        raise ValueError("legacy archive cap cannot exceed 2 GiB")
    cap = requested or (LIMIT if legacy else MAX_U64)
    allow_split = bool(requested)
    output = a.output.absolute()
    if os.path.lexists(output) or not output.parent.is_dir():
        raise ValueError("output must be a new directory with an existing parent")
    inputs = []
    for path in a.sources:
        if path.is_symlink():
            raise ValueError(f"symlink source: {path}")
        path = path.resolve(strict=True)
        if path.is_dir() and output.resolve().is_relative_to(path):
            raise ValueError("output cannot be inside a source directory")
        if not path.is_dir() and not path.is_file():
            raise ValueError(f"nonregular source: {path}")
        inputs.append(path)
    exe = ".exe" if os.name == "nt" else ""
    extract = a.bin_dir.resolve() / ("sevenbsa_extract" + exe)
    pack = a.bin_dir.resolve() / ("sevenbsa_pack_backend" + exe)
    includes = [
        ascii_lower(x.strip()).replace("\\", "/") for s in a.include for x in s.split(",") if x.strip()
    ]
    excludes = [ascii_lower(x).replace("\\", "/") for s in a.exclude for x in s.split(",") if x]
    if (a.include and not includes) or (a.exclude and not excludes):
        raise ValueError("empty mask list")
    excluded_paths = {p.resolve() for p in a.exclude_source_file}

    def selected(name):
        if a.mask_scope == "basename":
            name = name.rsplit("/", 1)[-1]
        return (not includes or any(fnmatch.fnmatchcase(name, m) for m in includes)) and not any(
            fnmatch.fnmatchcase(name, m) for m in excludes
        )

    with tempfile.TemporaryDirectory(prefix=".sevenbsa-manage-", dir=output.parent) as tmp:
        tmp = Path(tmp)
        stage = tmp / "snapshot"
        stage.mkdir()
        result = tmp / "result"
        result.mkdir()
        chosen = {}
        overridden = []
        folded = {}

        def register(name):
            parts = name.split("/")
            for i in range(1, len(parts) + 1):
                part = "/".join(parts[:i])
                key = part.casefold()
                if key in folded and folded[key] != part:
                    raise ValueError(f"case-folded path collision: {part!r}")
                folded[key] = part

        # Snapshot only selected payloads. Validate all archive path names before
        # extracting selected members, and never write to the original.
        for i, path in enumerate(inputs):
            archive_kind = None
            if path.is_dir():
                entries = walk(path, a.encoding, excluded_paths)
                archive = False
            elif is_archive(path):
                with path.open("rb") as f:
                    header = f.read(36)
                # Hash-only BSA extraction is a salvage operation, not a
                # lossless conversion of engine lookup names.
                if header[:4] == b"BSA\0":
                    metadata = json.loads(native([extract, "info", path]).stdout)
                    if not (metadata["directory_names_present"] and metadata["file_names_present"]):
                        raise ValueError(
                            f"cannot repack BSA with omitted name tables; extract and verify names manually first: {path}"
                        )
                if header[:4] == b"BTDX" and struct.unpack_from("<Q", header, 16)[0] == 0:
                    raise ValueError(
                        f"cannot repack BA2 without a filename table; extract and verify names manually first: {path}"
                    )
                if pair:
                    if header[:4] == b"BTDX":
                        if header[8:12] not in (b"GNRL", b"DX10"):
                            raise ValueError(f"unsupported BA2 type: {path}")
                        archive_kind = header[8:12].decode("ascii")
                    else:
                        # BSA/TES3 members are general data; do not silently
                        # reinterpret a DDS originally stored as a general file.
                        archive_kind = "GNRL"
                destination = tmp / f"source-{i}"
                selection_args = []
                if includes or excludes:
                    listing = native([extract, "list", path, a.threads, a.memory_mib, source_encoding]).stdout
                    selection_file = tmp / f"selection-{i}.txt"
                    matches = [
                        line.split("\t", 1)[1]
                        for line in listing.split("\n")
                        if line and selected(ascii_lower(line.split("\t", 1)[1]))
                    ]
                    selection_file.write_text(
                        "".join(n + "\n" for n in matches), encoding="utf-8", newline="\n"
                    )
                    selection_args = ["--selection-file", selection_file]
                native(
                    [
                        extract,
                        "extract",
                        path,
                        destination,
                        a.threads,
                        a.memory_mib,
                        source_encoding,
                        *selection_args,
                    ]
                )
                entries = walk(destination, a.encoding)
                archive = True
            else:
                member = (
                    path.relative_to(a.file_root.resolve(strict=True)).as_posix()
                    if a.file_root
                    else path.parent.name + "/" + path.name
                )
                entries = [(safe_name(member, a.encoding), path)]
                archive = False
            seen = set()
            snapshot = stage / str(i)
            snapshot.mkdir()
            for name, source in entries:
                if name in seen:
                    raise ValueError(f"duplicate normalized path within source: {name}")
                seen.add(name)
                if not selected(name):
                    continue
                register(name)
                dest = snapshot / name
                dest.parent.mkdir(parents=True, exist_ok=True)
                if archive:
                    os.link(source, dest)
                else:
                    before = source.stat()
                    shutil.copyfile(source, dest)
                    after = source.stat()
                    if (before.st_size, before.st_mtime_ns) != (after.st_size, after.st_mtime_ns):
                        raise ValueError(f"input changed during staging: {source}")
                target_kind = kind
                if pair:
                    target_kind = archive_kind or (
                        "DX10"
                        if a.loose_routing == "textures"
                        or (
                            a.loose_routing == "auto"
                            and name.startswith("textures/")
                            and name.endswith(".dds")
                        )
                        else "GNRL"
                    )
                    if target_kind == "DX10" and not name.endswith(".dds"):
                        raise ValueError(f"non-DDS selected for Textures: {name}")
                if name in chosen:
                    old, old_source, old_kind = chosen[name]
                    identical = old_kind == target_kind and identity(old, old_kind == "DX10") == identity(
                        dest, target_kind == "DX10"
                    )
                    if not identical and a.conflicts == "error":
                        raise ValueError(f"conflicting member: {name}")
                    overridden.append(
                        {
                            "path": name,
                            "old_source": old_source,
                            "new_source": i,
                            "old_kind": old_kind,
                            "new_kind": target_kind,
                            "identical": identical,
                        }
                    )
                chosen[name] = (dest, i, target_kind)
            if archive:
                shutil.rmtree(destination)
        if not chosen:
            raise ValueError("no selected files")
        for name in chosen:
            parts = name.split("/")
            if any("/".join(parts[:i]) in chosen for i in range(1, len(parts))):
                raise ValueError(f"file/directory collision: {name}")
        names = sorted(chosen)
        expected = {name: identity(chosen[name][0], chosen[name][2] == "DX10") for name in names}
        groups = {k: [name for name in names if chosen[name][2] == k] for k in configs}
        if pair and a.require_pair and not all(groups.values()):
            raise ValueError("both Main and Textures must have selected members")
        # Split only on the explicit native size-limit signal. Recursive
        # bisection is deterministic; it is not BSArch's exact grouping.
        # Full readback against snapshot hashes is mandatory.
        archives = []

        def create(group, target_kind):
            profile, _, target_version, target_method = configs[target_kind]
            number = 1 + sum(x["kind"] == target_kind for x in archives)
            suffix = "Main" if target_kind == "GNRL" else "Textures"
            base = Path(f"{a.name} - {suffix}.ba2" if pair else a.name)
            filename = (
                base.name
                if number == 1
                else f"{a.name}{number} - {suffix}.ba2" if pair else f"{base.stem}{number}{base.suffix}"
            )
            candidate = result / filename
            with tempfile.TemporaryDirectory(prefix="part-", dir=tmp) as part:
                part = Path(part)
                for name in group:
                    target = part / name
                    target.parent.mkdir(parents=True, exist_ok=True)
                    os.link(chosen[name][0], target)
                backend_method = (
                    f"libdeflate:{a.libdeflate_level}:{a.libdeflate_max_mib}"
                    if target_method == "libdeflate"
                    and (a.libdeflate_level != 12 or a.libdeflate_max_mib != 32)
                    else target_method
                )
                if target_method in ("lz4", "lz4f") and a.lz4_level != 12:
                    backend_method = f"{target_method}:{a.lz4_level}"
                cmd = [
                    pack,
                    target_kind,
                    target_version,
                    backend_method + ("-force" if a.force_compression and target_method != "store" else ""),
                    a.share,
                    a.threads,
                    a.memory_mib,
                    cap,
                    "-" if a.af is None else a.af,
                    "-" if a.ff is None else a.ff,
                    part,
                    candidate,
                    *enc_args,
                ]
                r = native(cmd, limit_ok=True)
            if r.returncode == 3:
                candidate.unlink(missing_ok=True)
                if not allow_split or len(group) == 1:
                    raise ValueError(f"archive size limit exceeded (cannot split {len(group)} member(s))")
                middle = len(group) // 2
                create(group[:middle], target_kind)
                create(group[middle:], target_kind)
                return
            if candidate.stat().st_size > cap:
                raise RuntimeError("native writer exceeded cap")
            verify = tmp / f"readback-{target_kind}-{number}"
            native([extract, "extract", candidate, verify, a.threads, a.memory_mib, *enc_args])
            actual = {name: identity(path, target_kind == "DX10") for name, path in walk(verify, a.encoding)}
            if actual != {name: expected[name] for name in group}:
                raise RuntimeError("archive readback inventory/hash mismatch")
            shutil.rmtree(verify)
            archives.append(
                {
                    "file": filename,
                    "size": candidate.stat().st_size,
                    "sha256": sha(candidate),
                    "members": len(group),
                    "paths": group,
                    "kind": target_kind,
                    "profile": profile,
                    "version": target_version,
                    "codec": target_method,
                }
            )

        for target_kind, group in groups.items():
            if group:
                create(group, target_kind)
        manifest = {
            "profile": a.profile,
            "kind": kind,
            "version": version,
            "codec": method,
            "share": a.share,
            "force_compression": a.force_compression,
            "libdeflate_level": a.libdeflate_level,
            "libdeflate_max_mib": a.libdeflate_max_mib,
            "lz4_level": a.lz4_level,
            "threads": a.threads,
            "encoding": a.encoding,
            "source_encoding": source_encoding,
            "cap_bytes": cap,
            "sources": [str(x) for x in inputs],
            "overrides": overridden,
            "archives": archives,
            "members": {
                name: {"source": chosen[name][1], "identity": expected[name], "kind": chosen[name][2]}
                for name in names
            },
            "groups": {k: len(v) for k, v in groups.items()},
            "routing": a.loose_routing if pair else None,
            "conflict_policy": a.conflicts,
        }
        (result / "manifest.json").write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
        if os.path.lexists(output):
            raise ValueError("output appeared during packing")
        result.rename(output)
    print(
        json.dumps(
            {
                "archives": len(archives),
                "members": len(names),
                "bytes": sum(x["size"] for x in archives),
                "output": str(output),
            }
        )
    )


if __name__ == "__main__":
    try:
        main()
    except Exception as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
