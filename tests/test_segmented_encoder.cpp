#include <libdeflate.h>
#include <zlib.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>
extern "C" void sevenbsa_libdeflate_reference_parser(libdeflate_compressor*, int);
extern "C" size_t sevenbsa_libdeflate_fragment(libdeflate_compressor*, const void*, size_t, void*, size_t,
                                               int);
using Buf = std::vector<unsigned char>;
using C = std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>;
static void check(bool b, const char* why) {
    if (!b) throw std::runtime_error(why);
}
static C alloc(int level) {
    C c(libdeflate_alloc_compressor(level), libdeflate_free_compressor);
    check(bool(c), "allocation");
    return c;
}
static Buf generate(size_t n, int mode, std::mt19937& rng) {
    Buf b(n);
    for (size_t i = 0; i < n; ++i) {
        switch (mode) {
        case 0:
            b[i] = rng();
            break;
        case 1:
            b[i] = 0;
            break;
        case 2:
            b[i] = i % 251;
            break;
        case 3:
            b[i] = i < 32749 ? rng() : b[i - 32749];
            break;
        case 4:
            b[i] = (i % 127 < 80) ? rng() : 0;
            break;
        case 5:
            b[i] = (i % 32768 < 24576) ? rng() : (i < 1023 ? rng() : b[i - 1023]);
            break;
        case 6:
            b[i] = (i % 103 < 40 || i < 67) ? rng() : b[i - 67];
            break;
        default:
            b[i] = (i / 4096) % 2 ? rng() : i % 29;
            break;
        }
    }
    return b;
}
int main() {
    try {
        std::mt19937 rng(249137);
        unsigned comparisons = 0, fragments = 0;
        for (int level : {10, 11, 12}) {
            auto fast = alloc(level), ref = alloc(level);
            sevenbsa_libdeflate_reference_parser(ref.get(), 1);
            for (size_t n : {0u,     1u,     7u,     15u,     16u,     31u,     255u,   999u,
                             1000u,  1001u,  4095u,  8192u,   9999u,   10000u,  10001u, 32767u,
                             32768u, 65535u, 65536u, 299999u, 300000u, 305001u, 740123u}) {
                for (int mode = 0; mode < 8; mode++) {
                    auto b = generate(n, mode, rng);
                    auto bound = libdeflate_zlib_compress_bound(ref.get(), n);
                    Buf a(bound), d(bound);
                    auto x = libdeflate_zlib_compress(ref.get(), b.data(), n, a.data(), bound);
                    auto y = libdeflate_zlib_compress(fast.get(), b.data(), n, d.data(), bound);
                    if (!x || x != y || !std::equal(a.begin(), a.begin() + x, d.begin())) {
                        std::cerr << "level " << level << " size " << n << " mode " << mode << " sizes " << x
                                  << " " << y << '\n';
                        throw std::runtime_error("optimized/reference byte mismatch");
                    }
                    ++comparisons;
                    auto cap = x - 1;
                    auto q = libdeflate_zlib_compress(ref.get(), b.data(), n, a.data(), cap);
                    auto r = libdeflate_zlib_compress(fast.get(), b.data(), n, d.data(), cap);
                    check(q == r && std::equal(a.begin(), a.begin() + q, d.begin()),
                          "bounded output differs");
                    ++comparisons;
                }
            }
        }
        // Verify a complete, single zlib stream with both independent decoders.
        for (int level : {0, 1, 6, 9, 10, 11, 12}) {
            auto c = alloc(level);
            auto d = std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>(
                libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
            check(bool(d), "decompressor allocation");
            for (int mode = 0; mode < 8; mode++) {
                Buf raw, stream{0x78, 0xda};
                uint32_t adler = 1;
                const size_t sizes[] = {0, 1, 7, 65535, 65536, 300000, 12345, 0};
                for (size_t i = 0; i < std::size(sizes); ++i) {
                    auto n = sizes[i];
                    auto b = generate(n, mode, rng);
                    raw.insert(raw.end(), b.begin(), b.end());
                    if (!b.empty()) adler = libdeflate_adler32(adler, b.data(), b.size());
                    const auto cap = libdeflate_deflate_compress_bound(c.get(), n) + 6;
                    Buf out(cap);
                    auto x = sevenbsa_libdeflate_fragment(c.get(), b.data(), n, out.data(), out.size(),
                                                          i + 1 == std::size(sizes));
                    check(x && x <= cap, "fragment failed");
                    stream.insert(stream.end(), out.begin(), out.begin() + x);
                    check(sevenbsa_libdeflate_fragment(c.get(), b.data(), n, out.data(), 0, 0) == 0,
                          "fragment accepted zero capacity");
                    ++fragments;
                }
                for (int shift : {24, 16, 8, 0}) stream.push_back(adler >> shift);
                Buf out(raw.size());
                uLongf len = out.size();
                auto rc = uncompress(out.data(), &len, stream.data(), stream.size());
                if (rc != Z_OK || len != raw.size() || out != raw) {
                    std::cerr << "fragment level " << level << " mode " << mode << " rc " << rc << " len "
                              << len << " expected " << raw.size() << "\n";
                    throw std::runtime_error("zlib fragment round trip failed");
                }
                size_t used = 0, actual = 0;
                check(libdeflate_zlib_decompress_ex(d.get(), stream.data(), stream.size(), out.data(),
                                                    out.size(), &used, &actual) == LIBDEFLATE_SUCCESS &&
                          used == stream.size() && actual == raw.size() && out == raw,
                      "libdeflate fragment round trip failed");
                stream.back() ^= 1;
                check(uncompress(out.data(), &len, stream.data(), stream.size()) != Z_OK,
                      "bad checksum accepted");
            }
        }
        std::cout << "PASS " << comparisons << " exact parser comparisons, " << fragments
                  << " fragment encodings, 56 dual-decoder streams and checksum failures\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
