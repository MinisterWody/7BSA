#include <libdeflate.h>
#include <zlib.h>
#include <algorithm>
#include <cstdint>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>
extern "C" size_t sevenbsa_libdeflate_fragment(libdeflate_compressor*, const void*, size_t, void*, size_t,
                                               int);
extern "C" size_t sevenbsa_libdeflate_fragment_linked(libdeflate_compressor*, const void*, size_t, size_t,
                                                      void*, size_t, int);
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
        std::mt19937 rng(251725);
        size_t streams = 0, fragments = 0;
        uint64_t saved = 0;
        auto d = std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>(
            libdeflate_alloc_decompressor(), libdeflate_free_decompressor);
        check(bool(d), "decompressor allocation");
        for (int l = 10; l <= 12; l++)
            for (size_t seg : {1u, 7u, 16u, 511u, 8191u, 16381u, 32767u, 32768u, 32769u, 65537u, 300001u})
                for (int shape = 0; shape < 4; ++shape) {
                    auto c = alloc(l);
                    Buf raw(3 * seg + 13);
                    for (auto& x : raw) x = rng();
                    if (shape == 1) {
                        for (size_t i = seg; i < raw.size(); i++) raw[i] = raw[i - seg];
                    }
                    if (shape == 2) {
                        for (size_t i = 0; i < raw.size(); i++)
                            if (i % 91 < 56) raw[i] = 0;
                    }
                    if (shape == 3) {
                        for (size_t i = 0; i < raw.size(); i++) raw[i] = i % 251;
                    }
                    Buf linked{0x78, 0xda}, independent{0x78, 0xda};
                    for (size_t off = 0; off < raw.size();) {
                        size_t n = std::min(seg, raw.size() - off), hist = std::min<size_t>(32768, off);
                        auto final = off + n == raw.size();
                        size_t cap = libdeflate_deflate_compress_bound(c.get(), n) + 6;
                        Buf out(cap), plain(cap);
                        auto m = sevenbsa_libdeflate_fragment_linked(c.get(), raw.data() + off - hist, hist,
                                                                     n, out.data(), out.size(), final);
                        check(m && m <= cap, "linked fragment failed");
                        linked.insert(linked.end(), out.begin(), out.begin() + m);
                        check(!sevenbsa_libdeflate_fragment_linked(c.get(), raw.data() + off - hist, hist, n,
                                                                   out.data(), 0, final),
                              "zero capacity accepted");
                        // The ordinary encoder must not inherit the linked dictionary after either success or
                        // failure.
                        auto a = sevenbsa_libdeflate_fragment(c.get(), raw.data() + off, n, plain.data(),
                                                              plain.size(), final);
                        auto fresh = alloc(l);
                        auto b = sevenbsa_libdeflate_fragment(fresh.get(), raw.data() + off, n, out.data(),
                                                              out.size(), final);
                        check(a && a == b && std::equal(plain.begin(), plain.begin() + a, out.begin()),
                              "dictionary leaked into next call");
                        independent.insert(independent.end(), plain.begin(), plain.begin() + a);
                        off += n;
                        ++fragments;
                    }
                    auto adler = libdeflate_adler32(1, raw.data(), raw.size());
                    for (int shift : {24, 16, 8, 0}) {
                        linked.push_back(adler >> shift);
                        independent.push_back(adler >> shift);
                    }
                    Buf out(raw.size());
                    uLongf len = out.size();
                    check(uncompress(out.data(), &len, linked.data(), linked.size()) == Z_OK &&
                              len == raw.size() && out == raw,
                          "zlib linked decode mismatch");
                    size_t used = 0, actual = 0;
                    check(libdeflate_zlib_decompress_ex(d.get(), linked.data(), linked.size(), out.data(),
                                                        out.size(), &used, &actual) == LIBDEFLATE_SUCCESS &&
                              used == linked.size() && actual == raw.size() && out == raw,
                          "libdeflate linked decode mismatch");
                    if (shape == 1 && seg == 16381) {
                        check(linked.size() < independent.size() / 2,
                              "cross-fragment matches failed to reduce size");
                        saved += independent.size() - linked.size();
                    }
                    linked.back() ^= 1;
                    len = out.size();
                    check(uncompress(out.data(), &len, linked.data(), linked.size()) != Z_OK,
                          "bad checksum accepted");
                    ++streams;
                }
        auto c = alloc(10);
        Buf dummy(32769);
        check(!sevenbsa_libdeflate_fragment_linked(c.get(), dummy.data(), 32769, 0, dummy.data(),
                                                   dummy.size(), 1),
              "oversized dictionary accepted");
        std::cout << "PASS " << streams << " dual-decoder streams, " << fragments
                  << " linked fragments with ordinary-context isolation; " << saved
                  << " bytes saved across 3 boundary-specific cases\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
