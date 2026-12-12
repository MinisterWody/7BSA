# Third-party notices

7BSA.dll statically links the following components.

## zlib 1.3.1

- Source: https://github.com/madler/zlib, vendored unmodified in `third_party/zlib-1.3.1`.
- License: zlib license. See `third_party/zlib-1.3.1/LICENSE`.
- Copyright (C) 1995-2024 Jean-loup Gailly and Mark Adler.

## libdeflate 1.24 and libdeflate 1.23 (modified)

- Source: https://github.com/ebiggers/libdeflate. Version 1.24 is vendored unmodified in `third_party/upstream/libdeflate-1.24`; version 1.23 with local changes in `third_party/libdeflate-1.23`.
- License: MIT. See `third_party/upstream/libdeflate-1.24/COPYING` and `third_party/libdeflate-1.23/COPYING`.
- Copyright 2016 Eric Biggers and 2024 Google LLC.
- Local changes to 1.23 are listed in `third_party/README.md` and recorded in `third_party/patches/libdeflate-1.23.patch`.

## LZ4 1.10.0 library (one unmodified and one modified copy)

- Source: https://github.com/lz4/lz4. Vendored unmodified in `third_party/upstream/lz4-1.10.0` and with local changes in `third_party/lz4-1.10.0`. Only `lib/` is compiled.
- License: BSD 2-Clause. See `third_party/upstream/lz4-1.10.0/lib/LICENSE`.
- Copyright (c) 2011-2020, Yann Collet.
- Local changes are listed in `third_party/README.md` and recorded in `third_party/patches/lz4-1.10.0.patch`.

## 7-Zip interfaces

`plugin/sevenzip_abi.hpp` declares the 7-Zip external format interfaces (interface IDs, method order, property IDs). It was written for 7BSA from the public 7-Zip 26.06 headers (`IDecl.h`, `IStream.h`, `IProgress.h`, `PropID.h`, `Archive/IArchive.h`). 7-Zip is Copyright (C) Igor Pavlov and is licensed under the GNU LGPL. No 7-Zip binaries are distributed with 7BSA.
