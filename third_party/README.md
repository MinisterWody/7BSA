# Vendored third-party code

| Directory | Upstream | License |
|---|---|---|
| `libdeflate-1.23/` | https://github.com/ebiggers/libdeflate/releases/tag/v1.23 | MIT (`COPYING`) |
| `lz4-1.10.0/` | https://github.com/lz4/lz4/releases/tag/v1.10.0 | BSD-2-Clause for `lib/` (`lib/LICENSE`) |

Both trees match the upstream release tarballs, apart from the changes below. `patches/` holds the exact diffs against the tarballs. CMake compiles the sources directly; the upstream build files are kept unmodified but are not used.

## libdeflate (`patches/libdeflate-1.23.patch`)

These are encoder extensions used by `src/ba2_core.cpp`. The default libdeflate behavior and output are unchanged unless the core calls them:

- `sevenbsa_libdeflate_set_near_optimal_level`: switch the near-optimal levels (10–12) on an existing compressor.
- `sevenbsa_libdeflate_begin_trace`, `_trace_equivalent` and `_end_trace`: record the match search once, then replay it for other near-optimal levels when it provably cannot differ ("best of levels" without searching three times).
- `sevenbsa_libdeflate_fragment` and `_fragment_linked`: emit bounded, non-final DEFLATE fragments, optionally seeded with the previous 32 KiB, so very large members can be compressed in segments.
- `sevenbsa_libdeflate_reference_parser`: turn the local optimizations off, for differential testing.
- An AVX2 version of the minimum-cost path search. It is selected at run time on CPUs that support AVX2.

## LZ4 (`patches/lz4-1.10.0.patch`)

- `LZ4_count`: compares 16 bytes at a time with SSE2 on x86-64. Output is identical, and SSE2 is baseline on x86-64. Define `B7_DISABLE_LZ4_MATCH_SIMD` to turn it off.
