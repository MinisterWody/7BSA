# Third-party notices

7BSA.dll statically links the following components.

## libdeflate 1.23 (modified)

- Source: https://github.com/ebiggers/libdeflate, vendored in `third_party/libdeflate-1.23`
- License: MIT. See `third_party/libdeflate-1.23/COPYING`.
- Copyright 2016 Eric Biggers and 2024 Google LLC.
- Local changes are listed in `third_party/README.md` and recorded in `third_party/patches/libdeflate-1.23.patch`.

## LZ4 1.10.0 library (modified)

- Source: https://github.com/lz4/lz4, vendored in `third_party/lz4-1.10.0`. Only `lib/` is compiled.
- License: BSD 2-Clause. See `third_party/lz4-1.10.0/lib/LICENSE`.
- Copyright (c) 2011-2020, Yann Collet.
- Local changes are listed in `third_party/README.md` and recorded in `third_party/patches/lz4-1.10.0.patch`.

## zlib

- Source: https://zlib.net. It is linked from the build system's zlib; release builds use zlib 1.3.1.
- License: zlib license.
- Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler.

## 7-Zip interfaces

`plugin/sevenzip_abi.hpp` declares the 7-Zip external format interfaces (interface IDs, method order, property IDs). It was written for 7BSA from the public 7-Zip 26.06 headers (`IDecl.h`, `IStream.h`, `IProgress.h`, `PropID.h`, `Archive/IArchive.h`). 7-Zip is Copyright (C) Igor Pavlov and is licensed under the GNU LGPL. No 7-Zip binaries are distributed with 7BSA.
