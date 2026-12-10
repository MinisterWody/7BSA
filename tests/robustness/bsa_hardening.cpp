#include "bsa_core.hpp"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <random>
#include <stdexcept>
#include <vector>
using namespace sevenbsa;
using Bytes = std::vector<std::uint8_t>;
void require(bool ok, const char* msg) {
    if (!ok) throw std::logic_error(msg);
}
struct Reader : RandomAccessReader {
    Bytes b;
    explicit Reader(Bytes data) : b(std::move(data)) {}
    std::optional<std::uint64_t> size() const override { return b.size(); }
    void read_at(std::uint64_t o, void* d, std::size_t n) override {
        if (o > b.size() || n > b.size() - o) throw std::runtime_error("read out of bounds");
        if (n) std::memcpy(d, b.data() + o, n);
    }
};
struct Sink : SequentialWriter {
    std::uint64_t n = 0, limit;
    bool pattern;
    explicit Sink(std::uint64_t cap, bool pat = false) : limit(cap), pattern(pat) {}
    void write(const void* ptr, std::size_t count) override {
        require(count <= limit - n, "decoder wrote beyond declared output");
        if (pattern) {
            const auto* p = static_cast<const std::uint8_t*>(ptr);
            for (std::size_t i = 0; i < count; ++i)
                require(p[i] == "0123456789ABCDEF"[(n + i) % 16], "large member data mismatch");
        }
        n += count;
    }
};
struct Collect : SequentialWriter {
    Bytes b;
    void write(const void* p, std::size_t n) override {
        auto* s = static_cast<const std::uint8_t*>(p);
        if (n) b.insert(b.end(), s, s + n);
    }
};
Bytes load(const std::string& p) {
    std::ifstream f(std::string(SEVENBSA_SOURCE_DIR) + "/tests/fixtures/bsa/" + p, std::ios::binary);
    if (!f) throw std::runtime_error("fixture missing: " + p);
    return {std::istreambuf_iterator<char>(f), {}};
}
std::uint32_t u32(const Bytes& b, std::size_t o) {
    return std::uint32_t(b.at(o)) | (std::uint32_t(b.at(o + 1)) << 8) | (std::uint32_t(b.at(o + 2)) << 16) |
           (std::uint32_t(b.at(o + 3)) << 24);
}
void put32(Bytes& b, std::size_t o, std::uint32_t v) {
    for (int i = 0; i < 4; i++) b.at(o + i) = std::uint8_t(v >> (i * 8));
}
void expect_reject(Bytes b) {
    Reader r(std::move(b));
    try {
        (void)BsaArchive::open(r);
    } catch (const std::runtime_error&) {
        return;
    }
    throw std::logic_error("malformed archive accepted");
}
void checksum_test() {
    const auto b = load("synthetic_v105_lz4_mixed.bsa");
    Reader r(b);
    auto a = BsaArchive::open(r);
    for (std::size_t i = 0; i < a.entries().size(); i++) {
        const auto& e = a.entries()[i];
        if (!e.compressed) continue;
        const auto start = e.offset + 1u + b[e.offset] + 4u;
        const auto hc = start + 6 + ((b[start + 4] & 8) ? 8 : 0);
        require((b[start + 4] & 0x14) == 0x14, "missing checksum flags");
        const auto block = hc + 1;
        const auto len = u32(b, block) & 0x7fffffffu;
        for (auto p : {std::size_t(hc), std::size_t(block + 4 + len),
                       std::size_t(e.offset + e.stored_size - 1), std::size_t(block + 4)}) {
            r.b = b;
            r.b[p] ^= 1;
            Sink w(e.unpacked_size);
            bool reject = false;
            try {
                a.extract(r, i, w, 257);
            } catch (const std::runtime_error&) {
                reject = true;
            }
            require(reject, "checksum corruption accepted");
        }
    }
    std::cout << "PASS header/block/content/data corruption (8 targeted mutations)\n";
}
void structural() {
    for (int v : {103, 104, 105}) {
        Reader r(load("step3/root" + std::to_string(v) + ".bsa"));
        auto a = BsaArchive::open(r);
        require(a.entries().size() == 1 && a.entries()[0].path == "root.dat", "root path mismatch");
        Collect w;
        a.extract(r, 0, w);
        require(std::string(w.b.begin(), w.b.end()) == "root bytes", "root bytes mismatch");
    }
    Reader r(load("step3/fuzz104.bsa"));
    auto a = BsaArchive::open(r);
    require(a.entries().size() == 2, "extended header failed");
    // First folder record and file record have a known independent synthetic layout.
    const auto ftable = u32(r.b, 8);
    const auto rec = ftable + 16 + 1 + r.b.at(ftable + 16);
    auto b = r.b;
    put32(b, rec + 12, 1);
    expect_reject(b); // payload in metadata
    b = r.b;
    put32(b, 20, 10000000);
    put32(b, ftable + 8, 10000000);
    expect_reject(b);
    b = r.b;
    put32(b, 12, u32(b, 12) & ~2u);
    put32(b, 28, 0);
    expect_reject(b);
    b = r.b;
    put32(b, rec + 8, u32(b, rec + 8) | 0x80000000u);
    Reader high(std::move(b));
    auto ah = BsaArchive::open(high);
    require(ah.entries()[0].unknown_size_flag, "unknown flag lost");
    Collect w;
    ah.extract(high, 0, w);
    require(w.b.size() == 391, "unknown flag incorrectly changed payload");
    for (std::size_t i = 0; i < a.entries().size(); ++i) {
        const auto& e = a.entries()[i];
        if (!e.compressed) continue;
        const auto usize = e.offset + 1 + r.b[e.offset];
        put32(r.b, usize, 2);
        auto shorta = BsaArchive::open(r);
        Sink sink(2);
        bool rejected = false;
        try {
            shorta.extract(r, i, sink, 4096);
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        require(rejected && sink.n == 0, "zlib overshoot not rejected before write");
    }
    std::cout << "PASS root path (3 versions), padded header, metadata overlap/count, hash-only rejection, "
                 "high bit retention, zlib output guard\n";
}
void matrix() {
    Reader r(load("step3/lz4_matrix.bsa"));
    auto a = BsaArchive::open(r);
    require(a.entries().size() == 32, "matrix count");
    for (std::size_t i = 0; i < a.entries().size(); ++i) {
        Sink w(a.entries()[i].unpacked_size);
        a.extract(r, i, w);
        require(w.n == a.entries()[i].unpacked_size, "matrix size");
    }
    std::cout << "PASS 32 LZ4 frame variants\n";
}
void fuzz() {
    std::mt19937_64 rng(0xB5A2026);
    std::size_t accept = 0, reject = 0, extracted = 0, extract_reject = 0;
    for (int v : {103, 104, 105}) {
        const auto seed = load("step3/fuzz" + std::to_string(v) + ".bsa");
        for (int it = 0; it < 20000; ++it) {
            auto b = seed;
            unsigned ops = 1 + rng() % 5;
            while (ops-- && !b.empty()) {
                const auto pos = std::size_t(rng() % b.size());
                switch (rng() % 6) {
                case 0:
                    b[pos] ^= std::uint8_t(1u << (rng() % 8));
                    break;
                case 1:
                    b[pos] = std::uint8_t(rng());
                    break;
                case 2:
                    b.resize(rng() % b.size());
                    break;
                case 3:
                    b.insert(b.begin() + pos, std::uint8_t(rng()));
                    break;
                case 4:
                    std::fill_n(b.begin() + pos, std::min<std::size_t>(1 + rng() % 12, b.size() - pos),
                                std::uint8_t(rng()));
                    break;
                case 5:
                    b.erase(b.begin() + pos);
                    break;
                }
            }
            Reader r(std::move(b));
            try {
                auto a = BsaArchive::open(r);
                ++accept;
                for (std::size_t i = 0; i < a.entries().size(); ++i) {
                    Sink w(a.entries()[i].unpacked_size);
                    try {
                        a.extract(r, i, w, 257);
                        require(w.n == a.entries()[i].unpacked_size, "successful extraction size mismatch");
                        ++extracted;
                    } catch (const std::runtime_error&) {
                        ++extract_reject;
                    }
                }
            } catch (const std::runtime_error&) {
                ++reject;
            }
        }
    }
    require(accept + reject == 60000, "mutation accounting");
    std::cout << "mutations=60000 open_accepted=" << accept << " open_rejected=" << reject
              << " extract_success=" << extracted << " extract_rejected=" << extract_reject << "\n";
}
void stress() {
    for (int v : {104, 105}) {
        Reader r(load("step3/large" + std::to_string(v) + ".bsa"));
        auto a = BsaArchive::open(r);
        constexpr std::uint64_t size = 128ull << 20;
        require(a.entries()[0].unpacked_size == size, "large declared size");
        Sink w(size, true);
        std::uint64_t last = 0;
        std::size_t calls = 0;
        a.extract(r, 0, w, 64 * 1024, [&](std::uint64_t n) {
            require(n >= last && n <= size, "bad progress");
            last = n;
            ++calls;
        });
        require(w.n == size && last == size && calls > 1, "large extraction/progress");
        struct Cancel {};
        Sink c(size);
        bool aborted = false;
        try {
            a.extract(r, 0, c, 64 * 1024, [&](std::uint64_t n) {
                if (n >= 1) throw Cancel{};
            });
        } catch (const Cancel&) {
            aborted = true;
        }
        require(aborted && c.n < size, "cancel ignored");
        std::cout << "PASS v" << v << " 128 MiB exact output, progress calls=" << calls << ", cancelled at "
                  << c.n << " bytes\n";
    }
    Reader r(load("step3/many105.bsa"));
    auto a = BsaArchive::open(r);
    require(a.entries().size() == 100000, "100k count");
    for (std::size_t i = 0; i < a.entries().size(); ++i) {
        Collect w;
        a.extract(r, i, w, 16);
        require(w.b.size() == 4 && u32(w.b, 0) == i, "100k payload mismatch");
        const auto num = std::to_string(i);
        require(a.entries()[i].path == "misc\\f" + std::string(6 - num.size(), '0') + num + ".dat",
                "100k path mismatch");
    }
    std::cout << "PASS 100000 entries, exact paths and payloads\n";
}
int main(int argc, char** argv) {
    try {
        if (argc > 1 && std::string(argv[1]) == "--stress")
            stress();
        else if (argc > 1 && std::string(argv[1]) == "--fuzz")
            fuzz();
        else {
            checksum_test();
            structural();
            matrix();
        }
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
