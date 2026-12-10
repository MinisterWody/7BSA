#include <libdeflate.h>
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <random>
#include <stdexcept>
#include <vector>
extern "C" int sevenbsa_libdeflate_set_near_optimal_level(libdeflate_compressor*, int);
extern "C" int sevenbsa_libdeflate_begin_trace(libdeflate_compressor*, const void*, size_t, void*, size_t);
extern "C" unsigned sevenbsa_libdeflate_end_trace(libdeflate_compressor*);
extern "C" int sevenbsa_libdeflate_trace_equivalent(const libdeflate_compressor*);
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
static size_t alloc_bytes = 0;
static void* counted_malloc(size_t n) {
    alloc_bytes += n;
    return std::malloc(n);
}
int main() {
    try {
        libdeflate_options options{};
        options.sizeof_options = sizeof(options);
        options.malloc_func = counted_malloc;
        options.free_func = std::free;
        {
            C c(libdeflate_alloc_compressor_ex(12, &options), libdeflate_free_compressor);
            check(bool(c), "counted alloc");
        }
        check(alloc_bytes + 8u * 1024u * 1024u < 64u * 1024u * 1024u, "trace exceeds codec reservation");
        std::cout << "near-optimal context allocation: " << alloc_bytes
                  << " bytes; trace maximum: 8388608 bytes\n";

        std::mt19937 rng(250987);
        size_t comparisons = 0, replayed = 0, accepted = 0, rejected = 0, equivalent = 0;
        std::array<std::array<int, 3>, 6> orders{
            {{10, 11, 12}, {10, 12, 11}, {11, 10, 12}, {11, 12, 10}, {12, 10, 11}, {12, 11, 10}}};
        for (size_t n : {1024u, 8191u, 8192u, 32767u, 32768u, 65537u, 131071u, 262144u, 307251u, 1048576u})
            for (int shape = 0; shape < 6; ++shape) {
                Buf data(n);
                for (auto& x : data) x = rng();
                if (shape == 1)
                    for (size_t i = 48; i + 12 < n - 8; i += 48)
                        std::copy_n(data.begin() + i - 24, 12, data.begin() + i);
                if (shape == 2)
                    for (size_t i = 4096; i < n; i++) data[i] = data[i - 4096];
                if (shape == 3)
                    for (size_t i = 0; i < n; ++i) data[i] = i % 251;
                if (shape == 4)
                    for (size_t i = 0; i < n; ++i)
                        if (i % 2048 < 1024) data[i] = 0;
                if (shape == 5)
                    for (size_t i = 48; i + 8 < n - 8; i += 32)
                        std::copy_n(data.begin() + i - 16, 8, data.begin() + i);
                std::array<Buf, 3> expected;
                for (int l = 10; l <= 12; l++) {
                    auto c = alloc(l);
                    sevenbsa_libdeflate_reference_parser(c.get(), 1);
                    auto& b = expected[l - 10];
                    b.resize(libdeflate_zlib_compress_bound(c.get(), n));
                    size_t x = libdeflate_zlib_compress(c.get(), data.data(), n, b.data(), b.size());
                    check(x > 0, "reference failed");
                    b.resize(x);
                }
                for (auto order : orders) {
                    auto c = alloc(order[0]);
                    Buf ws(8 * n), out(libdeflate_zlib_compress_bound(c.get(), n));
                    check(sevenbsa_libdeflate_begin_trace(c.get(), data.data(), n, ws.data(), ws.size()),
                          "begin");
                    for (int l : order) {
                        check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), l), "reconfigure");
                        auto& ref = expected[l - 10];
                        size_t x = libdeflate_zlib_compress(c.get(), data.data(), n, out.data(), out.size());
                        check(x == ref.size() && std::equal(ref.begin(), ref.end(), out.begin()),
                              "trace exact mismatch");
                        ++comparisons;
                        x = libdeflate_zlib_compress(c.get(), data.data(), n, out.data(), ref.size() - 1);
                        check(!x, "bounded output accepted");
                        ++comparisons;
                    }
                    if (sevenbsa_libdeflate_trace_equivalent(c.get())) {
                        check(expected[0] == expected[1] && expected[1] == expected[2],
                              "all-literal equivalence false");
                        ++equivalent;
                    }
                    auto hits = sevenbsa_libdeflate_end_trace(c.get());
                    replayed += hits;
                    if (hits)
                        accepted++;
                    else
                        rejected++;
                    // Long matches can now be certified. Exact bytes above remain the gate.
                    // Workspace overflow must fall back, and a mismatched input pointer must invalidate a
                    // trace.
                    check(sevenbsa_libdeflate_begin_trace(c.get(), data.data(), n, ws.data(), 2),
                          "small workspace begin");
                    for (int l : order) {
                        check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), l), "reset level");
                        auto& ref = expected[l - 10];
                        auto x = libdeflate_zlib_compress(c.get(), data.data(), n, out.data(), out.size());
                        check(x == ref.size() && std::equal(ref.begin(), ref.end(), out.begin()),
                              "overflow fallback mismatch");
                        ++comparisons;
                    }
                    check(!sevenbsa_libdeflate_end_trace(c.get()), "workspace overflow replayed");
                    // A different input pointer is never allowed to reuse a trace.
                    auto other = data;
                    other[0] ^= 0xff;
                    auto reference = alloc(order[0]);
                    Buf refout(out.size());
                    check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), order[0]), "reset");
                    check(sevenbsa_libdeflate_begin_trace(c.get(), data.data(), n, ws.data(), ws.size()),
                          "begin mismatched input case");
                    libdeflate_zlib_compress(c.get(), data.data(), n, out.data(), out.size());
                    auto x = libdeflate_zlib_compress(reference.get(), other.data(), n, refout.data(),
                                                      refout.size());
                    auto y = libdeflate_zlib_compress(c.get(), other.data(), n, out.data(), out.size());
                    check(x && x == y && std::equal(refout.begin(), refout.begin() + x, out.begin()),
                          "mismatched input reused trace");
                    check(!sevenbsa_libdeflate_end_trace(c.get()), "mismatched input replayed");
                    ++comparisons;
                    // Real archive storage fallback may use a bounded first candidate. A
                    // complete proof is reusable even if final output could not fit; an
                    // incomplete proof must be discarded.
                    check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), order[0]),
                          "reset bounded first");
                    check(sevenbsa_libdeflate_begin_trace(c.get(), data.data(), n, ws.data(), ws.size()),
                          "begin bounded first");
                    check(!libdeflate_zlib_compress(c.get(), data.data(), n, out.data(),
                                                    expected[order[0] - 10].size() - 1),
                          "bounded first accepted");
                    for (int l : order) {
                        check(sevenbsa_libdeflate_set_near_optimal_level(c.get(), l),
                              "bounded first reconfigure");
                        auto& ref = expected[l - 10];
                        auto z = libdeflate_zlib_compress(c.get(), data.data(), n, out.data(), out.size());
                        check(z == ref.size() && std::equal(ref.begin(), ref.end(), out.begin()),
                              "bounded first replay mismatch");
                        ++comparisons;
                    }
                    sevenbsa_libdeflate_end_trace(c.get());
                }
            }
        check(accepted && rejected && equivalent, "all proof paths must be exercised");
        std::cout << "PASS " << comparisons << " exact comparisons; " << accepted << " certified scopes, "
                  << rejected << " fallback scopes, " << replayed << " replay calls, " << equivalent
                  << " all-literal equivalence proofs\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
