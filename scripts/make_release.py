"""Builds the release zip: Formats/7BSA.dll, Formats/7BSA.ini and Formats/LICENSE.txt.

usage: python scripts/make_release.py BUILT_7BSA_DLL OUT_ZIP

LICENSE.txt holds 7BSA's license (LGPL 2.1) and the licenses of everything 7BSA.dll links.
"""

import sys
import zipfile
from pathlib import Path

SRC = Path(__file__).resolve().parents[1]
RULE = "=" * 78


def section(title, text):
    return f"{RULE}\n{title}\n{RULE}\n\n{text.strip()}\n\n"


def license_text():
    tp = SRC / "third_party"
    parts = [
        "7BSA - Bethesda BSA/BA2 format plugin for 7-Zip\n"
        "Copyright (C) 2026 7BSA contributors\n\n"
        "7BSA is free software; you can redistribute it and/or modify it under the\n"
        "terms of the GNU Lesser General Public License as published by the Free\n"
        "Software Foundation; either version 2.1 of the License, or (at your option)\n"
        "any later version. The full license text is at the end of this file.\n\n"
        "Source code: see the 7BSA repository on GitHub.\n\n"
        "7BSA.dll includes the third-party components below, under their own licenses.\n\n",
        section(
            "LZ4 Library 1.10.0 (one unmodified copy and one modified copy) - https://github.com/lz4/lz4",
            (tp / "upstream/lz4-1.10.0/lib/LICENSE").read_text(),
        ),
        section(
            "libdeflate 1.24 (unmodified) and 1.23 (modified) - https://github.com/ebiggers/libdeflate",
            (tp / "upstream/libdeflate-1.24/COPYING").read_text(),
        ),
        section("zlib 1.3.1 (unmodified) - https://zlib.net", (tp / "zlib-1.3.1/LICENSE").read_text()),
        section(
            "GNU Lesser General Public License, version 2.1 (applies to 7BSA)", (SRC / "LICENSE").read_text()
        ),
    ]
    return "".join(parts)


def crlf(text):
    return text.replace("\r\n", "\n").replace("\n", "\r\n").encode("utf-8")


def main():
    dll, out = Path(sys.argv[1]), Path(sys.argv[2])
    out.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED, compresslevel=9) as z:
        z.write(dll, "Formats/7BSA.dll")
        z.writestr("Formats/7BSA.ini", crlf((SRC / "plugin/7BSA.ini").read_text()))
        z.writestr("Formats/LICENSE.txt", crlf(license_text()))
    print(out)


if __name__ == "__main__":
    main()
