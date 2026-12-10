#include "lz4_ratio.hpp"
#include <lz4.h>
#include <lz4hc.h>
#include <libdeflate.h>
#include <array>
#include <algorithm>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>
extern "C" int sevenbsa_libdeflate_set_near_optimal_level(libdeflate_compressor*, int);
extern "C" int sevenbsa_libdeflate_begin_trace(libdeflate_compressor*, const void*, size_t, void*, size_t);
extern "C" unsigned sevenbsa_libdeflate_end_trace(libdeflate_compressor*);
extern "C" void sevenbsa_libdeflate_reference_parser(libdeflate_compressor*, int);
using Buf = std::vector<uint8_t>;
using C = std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>;
static void check(bool b, const char* s) {
    if (!b) throw std::runtime_error(s);
}
static C alloc(int level) {
    C c(libdeflate_alloc_compressor(level), libdeflate_free_compressor);
    check(bool(c), "allocation");
    return c;
}
int main() {
    try {
        std::mt19937 rng(260453);
        size_t lz4_calls = 0, proven = 0, unproven = 0, trace_calls = 0, trace_hits = 0, trace_misses = 0,
               large_hits = 0;
        for (size_t n : {0u,   1u,   11u,  12u,  13u,   18u,   19u,   23u,   24u,    25u,    254u,   255u,
                         256u, 279u, 280u, 281u, 4095u, 4096u, 4107u, 4108u, 65535u, 65536u, 262145u})
            for (unsigned shape = 0; shape < 7; ++shape) {
                Buf b(n);
                for (auto& x : b) x = rng();
                if (shape == 1)
                    std::fill(b.begin(), b.end(), 0);
                else if (shape == 2)
                    for (size_t i = 16; i < n; ++i) b[i] = b[i - 16];
                else if (shape == 3)
                    for (size_t i = 255; i < n; ++i) b[i] = b[i - 255];
                else if (shape == 4)
                    for (size_t i = 4093; i < n; ++i) b[i] = b[i - 4093];
                else if (shape == 5)
                    for (size_t i = 32; i + 12 < n; i += 32)
                        std::copy_n(b.begin() + i - 16, 12, b.begin() + i);
                else if (shape == 6)
                    for (size_t i = n / 2; i < n; ++i) b[i] = 0;
                const char dummy = 0;
                const char* raw = n ? reinterpret_cast<const char*>(b.data()) : &dummy;
                const auto bound = LZ4_compressBound(int(n));
                std::vector<char> packed(bound), decode(std::max<size_t>(n, 1));
                std::array<int, 13> lengths{};
                for (int l = 1; l <= 12; ++l) {
                    const auto z = LZ4_compress_HC(raw, packed.data(), int(n), bound, l);
                    check(z > 0, "HC encode failed");
                    lengths[l] = z;
                    ++lz4_calls;
                    check(LZ4_decompress_safe(packed.data(), decode.data(), z, int(n)) == int(n),
                          "HC decode failed");
                    check(n == 0 || std::memcmp(raw, decode.data(), n) == 0, "HC payload mismatch");
                }
                for (bool store : {false, true}) {
                    auto x = [&](size_t k) { return store ? std::min(n, k) : k; };
                    if (sevenbsa::detail::lz4_proves_minimal(raw, n, lengths[9], store)) {
                        ++proven;
                        for (int l = 1; l <= 12; ++l)
                            check(x(lengths[9]) <= x(lengths[l]), "false LZ4 minimality proof");
                    } else
                        ++unproven;
                }
            }
        // Tail lengths, nice-match thresholds, window rebases, and bounded trace
        // replay on inputs well beyond the previous one-MiB eligibility limit.
        for (size_t n : {32765u, 32768u, 32771u, 65539u, 262147u, 3145739u, 8388621u, 16777216u})
            for (unsigned shape = 0; shape < (n > 1048576 ? 2u : 5u); ++shape) {
                Buf b(n);
                for (auto& x : b) x = rng();
                if (shape == 0)
                    std::fill(b.begin(), b.end(), 0x41);
                else if (shape == 1)
                    for (size_t i = 4093; i < n; ++i) b[i] = b[i - 4093];
                else {
                    size_t width = shape == 2 ? 74 : shape == 3 ? 149 : 257;
                    for (size_t i = 512; i + width < n; i += 512)
                        std::copy_n(b.begin() + i - 300, width, b.begin() + i);
                }
                std::array<Buf, 3> reference;
                for (int l = 10; l <= 12; ++l) {
                    auto c = alloc(l);
                    sevenbsa_libdeflate_reference_parser(c.get(), 1);
                    auto& o = reference[l - 10];
                    o.resize(libdeflate_zlib_compress_bound(c.get(), n));
                    auto z = libdeflate_zlib_compress(c.get(), b.data(), n, o.data(), o.size());
                    check(z > 0, "reference failed");
                    o.resize(z);
                }
                for (int first : {10, 11, 12}) {
                    auto c = alloc(first);
                    Buf ws(std::min<size_t>(8 * n, 8u << 20)),
                        out(libdeflate_zlib_compress_bound(c.get(), n));
                    check(sevenbsa_libdeflate_begin_trace(c.get(), b.data(), n, ws.data(), ws.size()),
                          "begin failed");
                    for (int i = 0; i < 3; ++i) {
                        int level = 10 + (first - 10 + i) % 3;
                        check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), level),
                              "reconfigure failed");
                        auto& ref = reference[level - 10];
                        auto z = libdeflate_zlib_compress(c.get(), b.data(), n, out.data(), out.size());
                        check(z == ref.size() && std::equal(ref.begin(), ref.end(), out.begin()),
                              "long trace mismatch");
                        ++trace_calls;
                    }
                    auto hits = sevenbsa_libdeflate_end_trace(c.get());
                    if (hits) {
                        trace_hits += hits;
                        if (n > 1048576) large_hits += hits;
                    } else
                        ++trace_misses;
                }
            }
        check(proven && unproven && trace_hits && trace_misses && large_hits,
              "missing proof or fallback coverage");
        std::cout << "PASS " << lz4_calls << " independent LZ4 encodes; " << proven << " minimality proofs, "
                  << unproven << " fallbacks; " << trace_calls << " exact long-trace calls, " << trace_hits
                  << " replays (" << large_hits << " above 1 MiB), " << trace_misses
                  << " uncertified scopes\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
