#include <lz4.h>
#include <lz4hc.h>
#include "scratch_buffer.hpp"
#include <algorithm>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>
using Buf = std::vector<char>;
static void check(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}
int main() {
    try {
        std::mt19937 rng(270123);
        size_t calls = 0, failures = 0, successes = 0;
        for (int n : {0,   1,   11,  12,   13,   14,   15,    19,    23,    24,     255,    256,
                      269, 270, 271, 4095, 4096, 4097, 65535, 65536, 65537, 262147, 1048576})
            for (int shape = 0; shape < 8; ++shape) {
                Buf raw(std::max(1, n));
                for (auto& x : raw) x = char(rng());
                if (shape == 1) std::fill(raw.begin(), raw.end(), char(0));
                if (shape >= 2 && shape <= 5) {
                    int k = shape == 2 ? 7 : shape == 3 ? 255 : shape == 4 ? 4093 : 65521;
                    for (int i = k; i < n; ++i) raw[i] = raw[i - k];
                }
                if (shape == 6)
                    for (int i = 29; i + 15 < n; i += 29)
                        std::copy_n(raw.begin() + i - 17, 15, raw.begin() + i);
                if (shape == 7) std::fill(raw.begin() + n / 2, raw.end(), char(0));
                int bound = LZ4_compressBound(n);
                Buf ref(bound), first(bound);
                for (int level : {9, 12}) {
                    int z = LZ4_compress_HC(raw.data(), ref.data(), n, bound, level);
                    check(z > 0, "reference encode");
                    int first_n = LZ4_compress_HC(raw.data(), first.data(), n, bound, 9);
                    check(first_n > 0, "first encode");
                    for (int cap : {std::max(0, z - 1), z, z + 1, std::max(0, first_n - 1),
                                    std::max(0, std::min(first_n, n) - 1)}) {
                        if (!cap) continue;
                        Buf out(cap);
                        int got = LZ4_compress_HC(raw.data(), out.data(), n, cap, level);
                        ++calls;
                        if (cap < z) {
                            check(got == 0, "unexpected shorter bounded result");
                            ++failures;
                        } else {
                            check(got == z && std::equal(ref.begin(), ref.begin() + z, out.begin()),
                                  "bounded candidate changed or falsely rejected");
                            ++successes;
                        }
                    }
                }
            }
        for (size_t n : {size_t(0), size_t(15), size_t((1u << 20) - 1), size_t(1u << 20),
                         size_t((1u << 20) + 1), size_t(16u << 20)}) {
            sevenbsa::detail::ScratchBuffer<unsigned char> a(n), b(7);
            if (n) {
                a.data()[0] = 19;
                a.data()[n - 1] = 37;
            }
            b = std::move(a);
            check(a.size() == 0 && b.size() == n, "scratch move size");
            if (n) check(b.data()[n - 1] == 37, "scratch move tail");
            auto c = std::move(b);
            check(b.size() == 0 && c.size() == n, "scratch move construction");
        }
        check(successes && failures, "missing bounded cases");
        std::cout << "PASS " << calls << " bounded LZ4 calls (" << successes << " successful, " << failures
                  << " correctly rejected) and scratch move tests\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
