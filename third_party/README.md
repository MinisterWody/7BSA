# Vendored third-party code

| Directory | Upstream | License | Used for |
|---|---|---|---|
| `zlib-1.3.1/` | https://github.com/madler/zlib/releases/tag/v1.3.1 | zlib (`LICENSE`) | everything (unmodified) |
| `upstream/libdeflate-1.24/` | https://github.com/ebiggers/libdeflate/releases/tag/v1.24 | MIT (`COPYING`) | BSArch packer, every compression level (unmodified) |
| `upstream/lz4-1.10.0/` | https://github.com/lz4/lz4/releases/tag/v1.10.0 | BSD-2-Clause (`lib/LICENSE`) | BSArch packer, every compression level (unmodified) |
| `libdeflate-1.23/` | https://github.com/ebiggers/libdeflate/releases/tag/v1.23 | MIT (`COPYING`) | 7BSA's own compressor, for the tuning options (patched) |
| `lz4-1.10.0/` | https://github.com/lz4/lz4/releases/tag/v1.10.0 | BSD-2-Clause for `lib/` (`lib/LICENSE`) | 7BSA's own compressor, for the tuning options, and reading (patched) |

The directories hold the upstream release files. CMake compiles the sources directly; upstream build files are not used.

`zlib-1.3.1/` and everything in `upstream/` are unmodified: they are the library versions BSArch v1.1 links (Delphi's zlib 1.3.1, libdeflate 1.24, LZ4 1.10.0), so 7BSA's default output is produced by exactly the same code. CMake compiles the `upstream/` copies with `upstream/bsarch_prefix.h` force-included, which gives all their symbols a `bsarch_` prefix so they can be linked next to the patched copies. The source files themselves are untouched.

`libdeflate-1.23/` and `lz4-1.10.0/` carry the changes below; `patches/` holds the exact diffs against the release tarballs. They are used only by 7BSA's own compressor (the tuning options in Parameters) and by reading.

## libdeflate (`patches/libdeflate-1.23.patch`)

These are encoder extensions used by `src/ba2_core.cpp`. The default libdeflate behavior and output are unchanged unless the core calls them:

- `sevenbsa_libdeflate_set_near_optimal_level`: switch the near-optimal levels (10–12) on an existing compressor.
- `sevenbsa_libdeflate_begin_trace`, `_trace_equivalent` and `_end_trace`: record the match search once, then replay it for other near-optimal levels when it provably cannot differ ("best of levels" without searching three times).
- `sevenbsa_libdeflate_fragment` and `_fragment_linked`: emit bounded, non-final DEFLATE fragments, optionally seeded with the previous 32 KiB, so very large members can be compressed in segments.
- `sevenbsa_libdeflate_reference_parser`: turn the local optimizations off, for differential testing.
- An AVX2 version of the minimum-cost path search. It is selected at run time on CPUs that support AVX2.

## LZ4 (`patches/lz4-1.10.0.patch`)

- `LZ4_count`: compares 16 bytes at a time with SSE2 on x86-64. Output is identical, and SSE2 is baseline on x86-64. Define `B7_DISABLE_LZ4_MATCH_SIMD` to turn it off.
