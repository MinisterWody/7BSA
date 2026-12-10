#include <libdeflate.h>
#include <algorithm>
#include <iostream>
#include <random>
#include <memory>
#include <stdexcept>
#include <vector>
extern "C" int sevenbsa_libdeflate_set_near_optimal_level(libdeflate_compressor*, int);
using Compressor = std::unique_ptr<libdeflate_compressor, decltype(&libdeflate_free_compressor)>;
Compressor alloc(int level) {
    Compressor c(libdeflate_alloc_compressor(level), libdeflate_free_compressor);
    if (!c) throw std::runtime_error("alloc");
    return c;
}
void check(bool b, const char* s) {
    if (!b) throw std::runtime_error(s);
}
int main() {
    try {
        auto reuse = alloc(12);
        auto other = alloc(9);
        if (!sevenbsa_libdeflate_set_near_optimal_level(reuse.get(), 10)) {
            std::cout << "SKIP near-optimal parser unavailable\n";
            return 0;
        }
        check(!sevenbsa_libdeflate_set_near_optimal_level(other.get(), 12),
              "accepted incompatible allocation");
        check(!sevenbsa_libdeflate_set_near_optimal_level(reuse.get(), 9), "accepted incompatible level");
        check(!sevenbsa_libdeflate_set_near_optimal_level(nullptr, 11), "accepted null");
        std::mt19937 gen(23193);
        unsigned total = 0;
        for (auto size : {0u, 1u, 7u, 8u, 10u, 11u, 12u, 13u, 15u, 16u, 31u, 64u, 257u, 4096u, 8192u, 65535u,
                          65536u, 262144u, 524288u}) {
            for (int mode = 0; mode < 5; mode++) {
                std::vector<unsigned char> data(std::max(size, 1u));
                for (unsigned i = 0; i < size; i++)
                    data[i] = mode == 0   ? 0
                              : mode == 1 ? i % 17
                              : mode == 2 ? gen()
                              : mode == 3 ? (i < 1023 ? gen() : data[i - 1023])
                                          : (i % 71 < 40 ? gen() : 0);
                for (int level : {12, 10, 11, 10, 12, 11}) {
                    auto fresh = alloc(level);
                    check(sevenbsa_libdeflate_set_near_optimal_level(reuse.get(), level), "switch failed");
                    const auto bound = libdeflate_zlib_compress_bound(fresh.get(), size);
                    std::vector<unsigned char> a(bound), b(bound);
                    auto n = libdeflate_zlib_compress(fresh.get(), data.data(), size, a.data(), bound);
                    auto m = libdeflate_zlib_compress(reuse.get(), data.data(), size, b.data(), bound);
                    check(n && n == m && std::equal(a.begin(), a.begin() + n, b.begin()),
                          "fresh/reused output mismatch");
                    auto short_cap = n - 1;
                    auto nf = libdeflate_zlib_compress(fresh.get(), data.data(), size, a.data(), short_cap);
                    auto nr = libdeflate_zlib_compress(reuse.get(), data.data(), size, b.data(), short_cap);
                    check(nf == nr && std::equal(a.begin(), a.begin() + nf, b.begin()),
                          "overflow behavior mismatch");
                    total += 2;
                }
            }
        }
        std::cout << "PASS " << total
                  << " fresh versus reconfigured compression calls, including bounded-output failures and "
                     "level transitions\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
