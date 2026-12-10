#!/usr/bin/env python3
"""BSArch-style non-GUI front end for 7BSA's verified native tools.

Usage:
  sevenbsa.py pack SOURCE[+SOURCE...] ARCHIVE -GAME [OPTIONS]
  sevenbsa.py unpack ARCHIVE [DIRECTORY] [-mt:yes|no]
  sevenbsa.py ARCHIVE [-list] [-dump]
  sevenbsa.py test ARCHIVE [-mt:yes|no]

GAME: tes3 tes4 fo3 fnv tes5 sse fo4 fo4dds sf1 sf1dds
PACK: -z[:zlib|lz4|lz4f] -split:N -f:MASK[,MASK...] -share:yes|no
      -mt:yes|no -af:HEX -ff:HEX
Extra options: --bin-dir DIR --threads N|auto --memory-mib N --process-limit-mib N --encoding NAME
               --source-encoding NAME --zlib-backend NAME --replace
               --split-bytes N (small-cap tests and precise limits)
               --force-compression (retain expanding compressed streams)
               --libdeflate-level N|auto|content|best|segmented|segmented-linked --libdeflate-max-mib N --lz4-level N|auto
Existing files are protected unless --replace is specified. Sources with literal
'+' can be supplied using `pack - ARCHIVE --source PATH` (repeat --source).
The destination directory must be caller-controlled; not crash-atomic across
multiple files and not protected against concurrent filesystem manipulation.
"""

import argparse
import json
import os
from pathlib import Path
import shutil
import stat
import subprocess
import sys
import tempfile
from archive_manage import PROFILES, bounded_int, MAX_U64, effective_cpu_count


def run(args, *, env=None):
    p = subprocess.run(
        [str(x) for x in args], check=True, stdout=subprocess.PIPE, encoding="utf-8", errors="strict", env=env
    )
    return p.stdout


def real_dir(path):
    """Reject symlink/reparse ancestors before resolving any destination."""
    path = Path(os.path.abspath(path))
    for component in (*reversed(path.parents), path):
        st = component.lstat()
        if not stat.S_ISDIR(st.st_mode) or getattr(st, "st_file_attributes", 0) & 0x400:
            raise ValueError(f"not a real directory: {component}")
    return path


def existing(path):
    try:
        return path.lstat()
    except FileNotFoundError:
        return None


def publish(files, destination, replace=False, protected=()):
    """Preflight all paths, copy to same-volume staging, then commit with rollback.

    files: (relative path, staged source). Never touch unrelated files. Preserve
    recovery backups if rollback itself fails. No concurrent-writer guarantee.
    """
    destination = real_dir(destination)
    files = list(files)
    protected = {Path(p).resolve() for p in protected}
    targets = set()
    needed = set()
    directory_entries = {}
    for rel, src in files:
        if rel.is_absolute() or not rel.parts or ".." in rel.parts:
            raise ValueError(f"unsafe publication path: {rel}")
        target = destination / rel
        key = str(target).casefold()
        if key in targets:
            raise ValueError(f"duplicate output: {target}")
        targets.add(key)
        for parent in reversed(rel.parents):
            directory = destination / parent
            st = existing(directory)
            if st is not None:
                real_dir(directory)
            else:
                needed.add(directory)
        st = existing(target)
        if st is not None:
            if not stat.S_ISREG(st.st_mode) or getattr(st, "st_file_attributes", 0) & 0x400:
                raise ValueError(f"not a regular output file: {target}")
            if not replace:
                raise FileExistsError(f"output exists: {target}; use --replace")
        if target.resolve() in protected:
            raise ValueError(f"would overwrite protected input: {target}")
        # Do not silently introduce differently cased aliases on Linux.
        for component in [target, *[destination / p for p in rel.parents if p != Path(".")]]:
            if component.parent.is_dir():
                if component.parent not in directory_entries:
                    index = {}
                    for sibling in component.parent.iterdir():
                        index.setdefault(sibling.name.casefold(), []).append(sibling)
                    directory_entries[component.parent] = index
                for sibling in directory_entries[component.parent].get(component.name.casefold(), []):
                    if sibling.name != component.name:
                        if not (
                            os.name == "nt" and component.exists() and os.path.samefile(component, sibling)
                        ):
                            raise ValueError(f"case-folded output collision: {component} vs {sibling}")
    if any(str(d).casefold() in targets for d in needed):
        raise ValueError("file/directory output collision")
    work = Path(tempfile.mkdtemp(prefix=".sevenbsa-publish-", dir=destination))
    created = []
    committed = []
    keep = False
    try:
        for i, (_, src) in enumerate(files):
            shutil.copyfile(src, work / f"new-{i}")
        for d in sorted(needed, key=lambda x: (len(x.parts), str(x))):
            d.mkdir()
            created.append(d)
        for i, (rel, _) in enumerate(files):
            target = destination / rel
            backup = work / f"old-{i}"
            if existing(target) is not None:
                if not replace:
                    raise FileExistsError(target)
                os.replace(target, backup)
            committed.append((target, backup))
            os.replace(work / f"new-{i}", target)
    except BaseException:
        try:
            for target, backup in reversed(committed):
                target.unlink(missing_ok=True)
                if backup.exists():
                    os.replace(backup, target)
            for d in reversed(created):
                d.rmdir()
        except BaseException as e:
            keep = True
            raise RuntimeError(f"publication rollback failed; recover backups from {work}") from e
        raise
    finally:
        if not keep:
            shutil.rmtree(work)


def split_sources(value):
    parts = value.split("+")
    if any(not p for p in parts):
        raise ValueError("empty source in plus-separated list")
    return parts


def options(args, pack=False):
    p = argparse.ArgumentParser(add_help=False, allow_abbrev=False)
    p.add_argument("--bin-dir", type=Path, default=Path(__file__).resolve().parent)
    p.add_argument("--threads", type=lambda s: s if s == "auto" else bounded_int(1, 64)(s))
    p.add_argument("--memory-mib", type=bounded_int(1, 16384), default=512)
    p.add_argument("--process-limit-mib", type=bounded_int(1, 16384))
    p.add_argument("--encoding", choices=("ascii", "cp1252", "cp1250", "utf8"), default="ascii")
    p.add_argument("--source-encoding", choices=("ascii", "cp1252", "cp1250", "utf8"))
    p.add_argument("--replace", action="store_true")
    p.add_argument("--mt", choices=("yes", "no"), default="yes")
    if pack:
        p.add_argument("--game", choices=PROFILES, required=True)
        p.add_argument("--codec", choices=("store", "default", "zlib", "lz4", "lz4f"), default="store")
        p.add_argument("--force-compression", action="store_true")
        p.add_argument("--share", choices=("yes", "no"), default="yes")
        p.add_argument("--zlib-backend", choices=("libdeflate", "zlib"), default="libdeflate")
        p.add_argument(
            "--libdeflate-level",
            type=lambda s: (
                s
                if s in ("auto", "content", "best", "segmented", "segmented-linked")
                else bounded_int(1, 12)(s)
            ),
            default=12,
        )
        p.add_argument("--libdeflate-max-mib", type=bounded_int(1, 256), default=None)
        p.add_argument("--lz4-level", type=lambda s: s if s == "auto" else bounded_int(1, 12)(s), default=12)
        group = p.add_mutually_exclusive_group()
        group.add_argument("--split-gib", type=bounded_int(0, 16384))
        group.add_argument("--split-bytes", type=bounded_int(0, MAX_U64))
        p.add_argument("--af", type=bounded_int(0, 0xFFFFFFFF))
        p.add_argument("--ff", type=bounded_int(0, 0xFFFFFFFF))
        p.add_argument("--mask", action="append", default=[])
        p.add_argument("--source", action="append", default=[])
        p.add_argument("--file-root", type=Path)
    else:
        p.add_argument("--list", action="store_true")
        p.add_argument("--dump", action="store_true")
    mapped = []
    for x in args:
        key, sep, value = x.partition(":")
        key = key.lower()
        if key in ("-mt", "-share", "-split", "-f", "-af", "-ff", "-z"):
            if key == "-z" and not sep:
                mapped += ["--codec", "default"]
                continue
            if not sep or not value:
                raise ValueError(f"missing option value: {x}")
            if key in ("-af", "-ff"):
                # BSArch hexadecimal flag syntax, with or without 0x.
                value = str(int(value, 16))
            if key in ("-mt", "-share", "-z"):
                value = value.lower()
            mapped += [
                {
                    "-mt": "--mt",
                    "-share": "--share",
                    "-split": "--split-gib",
                    "-f": "--mask",
                    "-af": "--af",
                    "-ff": "--ff",
                    "-z": "--codec",
                }[key],
                value,
            ]
        elif key.startswith("-") and key[1:] in PROFILES:
            mapped += ["--game", key[1:]]
        elif key in ("-list", "-dump"):
            mapped.append("-" + key)
        else:
            mapped.append(x)
    a = p.parse_args(mapped)
    if a.threads is None or a.threads == "auto":
        a.threads = 1 if a.mt == "no" else effective_cpu_count()
    a.bin_dir = a.bin_dir.resolve()
    return a


def executable(a, name):
    return a.bin_dir / (name + (".exe" if os.name == "nt" else ""))


def main(argv=None):
    args = list(sys.argv[1:] if argv is None else argv)
    if not args or args[0] in ("-h", "--help", "help"):
        print(__doc__)
        return
    command = args.pop(0)
    if command.lower() == "pack":
        if len(args) < 2:
            raise ValueError("pack needs sources and archive")
        primary = args.pop(0)
        sources = [] if primary == "-" else split_sources(primary)
        archive = Path(args.pop(0)).absolute()
        a = options(args, True)
        sources += a.source
        if not sources:
            raise ValueError("no sources")
        parent = real_dir(archive.parent)
        if existing(archive) and not a.replace:
            raise FileExistsError(f"output exists: {archive}; use --replace")
        with tempfile.TemporaryDirectory(prefix="sevenbsa-cli-") as tmp:
            out = Path(tmp) / "result"
            cmd = [
                sys.executable,
                Path(__file__).with_name("archive_manage.py"),
                "--bin-dir",
                a.bin_dir,
                "--profile",
                a.game,
                "--codec",
                a.codec,
                "--share",
                a.share,
                "--threads",
                a.threads,
                "--memory-mib",
                a.memory_mib,
                "--encoding",
                a.encoding,
                "--zlib-backend",
                a.zlib_backend,
                "--libdeflate-level",
                a.libdeflate_level,
                "--lz4-level",
                a.lz4_level,
                "--output",
                out,
                "--name",
                archive.name,
                "--mask-scope",
                "basename",
                "--exclude-source-file",
                archive,
            ]
            for key in (
                "libdeflate_max_mib",
                "source_encoding",
                "split_gib",
                "split_bytes",
                "af",
                "ff",
                "file_root",
                "process_limit_mib",
            ):
                val = getattr(a, key)
                if val is not None:
                    cmd += ["--" + key.replace("_", "-"), val]
            if a.force_compression:
                cmd += ["--force-compression"]
            for mask in a.mask:
                cmd += ["--include", mask]
            run([*cmd, "--", *sources])
            manifest = json.loads((out / "manifest.json").read_text(encoding="utf-8"))
            publish(
                [(Path(row["file"]), out / row["file"]) for row in manifest["archives"]], parent, a.replace
            )
            print(json.dumps(manifest["archives"], indent=2))
    elif command.lower() in ("unpack", "test"):
        if not args:
            raise ValueError("missing archive")
        archive = Path(args.pop(0)).absolute()
        dest = None
        if command.lower() == "unpack":
            dest = Path(args.pop(0)) if args and not args[0].startswith("-") else archive.parent
        a = options(args)
        if a.list or a.dump:
            raise ValueError("list/dump requires an archive as first argument")
        extract = executable(a, "sevenbsa_extract")
        native_env = (
            None
            if a.process_limit_mib is None
            else dict(os.environ, SEVENBSA_PROCESS_LIMIT_MIB=str(a.process_limit_mib))
        )
        common = [a.threads, a.memory_mib, a.source_encoding or a.encoding]
        if dest is None:
            print(run([extract, "test", archive, *common], env=native_env), end="")
            return
        dest = Path(os.path.abspath(dest))
        if existing(dest) is None:
            real_dir(dest.parent)
            print(run([extract, "extract", archive, dest, *common], env=native_env), end="")
            return
        dest = real_dir(dest)
        with tempfile.TemporaryDirectory(prefix="sevenbsa-cli-") as tmp:
            stage = Path(tmp) / "decoded"
            result = run([extract, "extract", archive, stage, *common], env=native_env)
            publish(
                [(p.relative_to(stage), p) for p in sorted(stage.rglob("*")) if p.is_file()],
                dest,
                a.replace,
                [archive],
            )
            print(result, end="")
    else:
        a = options(args)
        archive = Path(command).absolute()
        extract = executable(a, "sevenbsa_extract")
        native_env = (
            None
            if a.process_limit_mib is None
            else dict(os.environ, SEVENBSA_PROCESS_LIMIT_MIB=str(a.process_limit_mib))
        )
        meta = json.loads(run([extract, "dump" if a.dump else "info", archive], env=native_env))
        for field in ("archive_flags", "file_flags"):
            if field in meta:
                meta[field + "_hex"] = f"0x{meta[field]:X}"
        print(json.dumps(meta, ensure_ascii=True, separators=(",", ":")))
        if a.list:
            print(
                run(
                    [extract, "list", archive, a.threads, a.memory_mib, a.source_encoding or a.encoding],
                    env=native_env,
                ),
                end="",
            )


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as e:
        print(f"error: {e}", file=sys.stderr)
        sys.exit(1)
