#include "lz4_stream_extract.hpp"
#include <lz4.h>
#include <lz4hc.h>
#include <iostream>
#include <random>
#include <vector>
#include <string>
using namespace sevenbsa;
using Bytes = std::vector<std::uint8_t>;
struct Reader : RandomAccessReader {
    const Bytes& b;
    std::size_t largest = 0;
    explicit Reader(const Bytes& p) : b(p) {}
    std::optional<std::uint64_t> size() const override { return b.size(); }
    void read_at(std::uint64_t off, void* dst, std::size_t n) override {
        if (off > b.size() || n > b.size() - off) throw std::runtime_error("read out of range");
        largest = std::max(largest, n);
        std::memcpy(dst, b.data() + off, n);
    }
};
struct Writer : SequentialWriter {
    Bytes b;
    std::size_t largest = 0;
    void write(const void* src, std::size_t n) override {
        largest = std::max(largest, n);
        auto p = static_cast<const std::uint8_t*>(src);
        b.insert(b.end(), p, p + n);
    }
};
void check(bool b, const char* s) {
    if (!b) throw std::runtime_error(s);
}
Bytes encode(const Bytes& raw, bool hc) {
    Bytes packed(LZ4_compressBound(static_cast<int>(raw.size())));
    auto src = raw.empty() ? "" : reinterpret_cast<const char*>(raw.data());
    auto dst = reinterpret_cast<char*>(packed.data());
    const int n = hc ? LZ4_compress_HC(src, dst, raw.size(), packed.size(), 9)
                     : LZ4_compress_default(src, dst, raw.size(), packed.size());
    check(n > 0, "encoder failed");
    packed.resize(n);
    return packed;
}
bool decode(const Bytes& p, std::size_t n, Writer& w) {
    Reader r(p);
    std::uint64_t prev = 0;
    try {
        detail::extract_raw_lz4_stream(
            r, 0, p.size(), n, w,
            [&](std::uint64_t pos) {
                check(pos >= prev && pos <= n, "bad progress");
                prev = pos;
            },
            0);
    } catch (const std::runtime_error&) {
        return false;
    }
    check(prev == n && r.largest <= 256u * 1024 && w.largest <= 320u * 1024 && w.b.size() == n,
          "stream bound/size mismatch");
    return true;
}
int main() {
    try {
        std::mt19937 rng(232023);
        std::size_t valid = 0, mutations = 0, strict = 0;
        std::vector<std::size_t> sizes = {
            0,   1,     4,     5,     12,    13,     15,     16,     254,    255,    256,    269,    270,
            271, 65534, 65535, 65536, 65537, 262143, 262144, 262145, 327679, 327680, 327681, 1048576};
        for (auto n : sizes)
            for (int mode = 0; mode < 5; mode++) {
                Bytes raw(n);
                for (std::size_t i = 0; i < n; ++i)
                    raw[i] = mode == 0   ? 0
                             : mode == 1 ? i % 17
                             : mode == 2 ? std::uint8_t(rng())
                             : mode == 3 ? (i < 65535 ? std::uint8_t(rng()) : raw[i - 65535])
                                         : (i % 71 < 40 ? std::uint8_t(rng()) : 0);
                for (bool hc : {false, true}) {
                    auto p = encode(raw, hc);
                    Writer w;
                    check(decode(p, n, w) && w.b == raw, "valid block mismatch");
                    ++valid;
                    if (n <= 1048576 && n > 0)
                        for (int k = 0; k < 8; ++k) {
                            auto q = p;
                            switch (k % 4) {
                            case 0:
                                q[rng() % q.size()] ^= std::uint8_t(1u << (rng() % 8));
                                break;
                            case 1:
                                q.resize(rng() % q.size());
                                break;
                            case 2:
                                q.push_back(std::uint8_t(rng()));
                                break;
                            case 3:
                                q[rng() % q.size()] = 0;
                                break;
                            }
                            Bytes ref(n);
                            const int m =
                                q.empty()
                                    ? -1
                                    : LZ4_decompress_safe(reinterpret_cast<const char*>(q.data()),
                                                          reinterpret_cast<char*>(ref.data()), q.size(), n);
                            Writer v;
                            bool ok = decode(q, n, v);
                            if (ok)
                                check(m == int(n) && v.b == ref,
                                      "stream accepted or decoded differently from reference");
                            else if (m == int(n))
                                ++strict;
                            ++mutations;
                        }
                }
            }
        // Large input/long literal and match runs crossing every window boundary.
        for (auto n : {(16u << 20) - 1, 16u << 20, (16u << 20) + 1, 64u << 20, 128u << 20}) {
            Bytes raw(n);
            for (std::size_t i = 0; i < n; ++i)
                raw[i] = i % 1048576 < 131072 ? std::uint8_t(rng()) : std::uint8_t(i % 31);
            auto p = encode(raw, false);
            Writer w;
            check(decode(p, n, w) && w.b == raw, "large decode mismatch");
            ++valid;
            if (n == 16u << 20) {
                Reader r(p);
                Writer w2;
                bool cancelled = false;
                try {
                    detail::extract_raw_lz4_stream(
                        r, 0, p.size(), n, w2, [&](std::uint64_t) { throw std::runtime_error("cancel"); }, 0);
                } catch (const std::runtime_error&) {
                    cancelled = true;
                }
                check(cancelled && w2.b.size() < n, "cancellation not bounded");
            }
        }
        std::cout << "PASS " << valid << " valid blocks, " << mutations << " differential mutations, "
                  << strict << " additional strict rejections, cancellation\n";
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
