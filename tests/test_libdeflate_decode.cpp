#include "ba2_core.hpp"
#include "zlib_extract.hpp"
#include <zlib.h>
#include <cstring>
#include <iostream>
#include <random>
#include <stdexcept>

using namespace sevenbsa;
using Bytes = std::vector<std::uint8_t>;
using U64 = std::uint64_t;
static void check(bool b, const char* message) {
    if (!b) throw std::runtime_error(message);
}
struct Reader : RandomAccessReader {
    Bytes data;
    std::size_t reads = 0, max_read = 0;
    explicit Reader(Bytes b) : data(std::move(b)) {}
    std::optional<U64> size() const override { return data.size(); }
    void read_at(U64 pos, void* dst, std::size_t n) override {
        check(pos <= data.size() && n <= data.size() - pos, "out of bounds read");
        ++reads;
        max_read = std::max(max_read, n);
        std::memcpy(dst, data.data() + pos, n);
    }
};
struct Writer : SequentialWriter {
    Bytes data;
    std::size_t max_write = 0;
    void write(const void* src, std::size_t n) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        data.insert(data.end(), p, p + n);
        max_write = std::max(max_write, n);
    }
};
static Bytes compress_zlib(const Bytes& data, int level) {
    uLongf n = compressBound(data.size());
    Bytes out(n);
    std::uint8_t zero = 0;
    check(compress2(out.data(), &n, data.empty() ? &zero : data.data(), data.size(), level) == Z_OK,
          "compress2 failed");
    out.resize(n);
    return out;
}
static void put(Bytes& b, std::size_t offset, U64 value, unsigned n = 4) {
    for (unsigned i = 0; i < n; ++i) b.at(offset + i) = std::uint8_t(value >> (8 * i));
}
// Independently construct a minimal named Fallout 4 GNRL archive.
static Reader archive(const Bytes& packed, std::uint32_t raw_size) {
    Bytes b(60, 0);
    std::memcpy(b.data(), "BTDX", 4);
    put(b, 4, 1);
    std::memcpy(b.data() + 8, "GNRL", 4);
    put(b, 12, 1);
    put(b, 16, 60 + packed.size(), 8);
    std::memcpy(b.data() + 28, "bin", 3);
    b[37] = 1;
    put(b, 38, 16, 2);
    put(b, 40, 60, 8);
    put(b, 48, packed.size());
    put(b, 52, raw_size);
    put(b, 56, 0xBAADF00D);
    b.insert(b.end(), packed.begin(), packed.end());
    b.push_back(5);
    b.push_back(0);
    for (char c : std::string("a.bin")) b.push_back(c);
    return Reader(std::move(b));
}
static bool decode(const Bytes& packed, std::uint32_t raw_size, std::size_t buffer, Bytes& result) {
    auto r = archive(packed, raw_size);
    auto a = Ba2GnrlArchive::open(r);
    Writer w;
    U64 previous = 0;
    bool called = false;
    try {
        a.extract(r, 0, w, buffer, [&](U64 n) {
            check(n >= previous && n <= raw_size, "invalid progress");
            previous = n;
            called = true;
        });
    } catch (const std::runtime_error&) {
        result = std::move(w.data);
        return false;
    }
    check(called && previous == raw_size && w.max_write <= buffer, "missing progress or oversized write");
    result = std::move(w.data);
    return true;
}
int main() {
    try {
        constexpr std::size_t buf = 256u << 10;
        std::mt19937 rng(12026);
        std::size_t valid = 0, invalid = 0, mutations = 0, fast = 0, fallback = 0;
        for (auto size : {0u, 1u, 31u, 4096u, 262143u, 262144u, 400000u, 524288u, 2097152u}) {
            for (int kind = 0; kind < 2; ++kind) {
                Bytes raw(size);
                for (auto& c : raw) c = kind ? std::uint8_t(rng()) : std::uint8_t(&c - raw.data()) % 13;
                for (int level : {0, 1, 6, 9}) {
                    auto packed = compress_zlib(raw, level);
                    Reader r(packed);
                    Writer w;
                    U64 last = 77;
                    bool used = detail::try_extract_libdeflate(
                        r, 0, packed.size(), raw.size(), w, buf,
                        [&](U64 n) {
                            check(n >= last, "progress regression");
                            last = n;
                        },
                        77, "test");
                    const bool eligible = packed.size() + std::max<std::size_t>(raw.size(), 1) <= 2 * buf;
                    check(used == eligible, "wrong fast path selection");
                    if (used) {
                        ++fast;
                        check(w.data == raw && last == 77 + size && r.max_read <= buf && w.max_write <= buf,
                              "fast output mismatch");
                    } else {
                        ++fallback;
                        check(r.reads == 0 && w.data.empty() && last == 77, "fallback side effects");
                    }
                    Bytes got;
                    check(decode(packed, size, buf, got) && got == raw, "archive decode mismatch");
                    ++valid;
                    if (used) {
                        std::vector<std::pair<Bytes, std::uint32_t>> bad;
                        auto b = packed;
                        b.back() ^= 1;
                        bad.emplace_back(b, size);
                        b = packed;
                        b.pop_back();
                        bad.emplace_back(b, size);
                        b = packed;
                        b.push_back(0);
                        bad.emplace_back(b, size);
                        b = packed;
                        b.insert(b.end(), packed.begin(), packed.end());
                        bad.emplace_back(b, size);
                        b = packed;
                        b[0] ^= 1;
                        bad.emplace_back(b, size);
                        bad.emplace_back(packed, size + 1);
                        if (size) bad.emplace_back(packed, size - 1);
                        for (auto& [payload, n] : bad) {
                            Bytes a, z;
                            check(!decode(payload, n, buf, a), "fast accepted malformed stream");
                            if (payload.size() + std::max<std::size_t>(n, 1) <= 2 * buf)
                                check(a.empty(), "fast emitted unverified bytes");
                            check(!decode(payload, n, 1, z), "streaming accepted malformed stream");
                            ++invalid;
                        }
                    }
                }
            }
        }
        // Differential mutations of valid streams, comparing fast decode with
        // the original streaming path, forced by a tiny caller buffer.
        for (int level : {0, 1, 6, 9}) {
            Bytes raw(2048);
            for (std::size_t i = 0; i < raw.size(); ++i) raw[i] = std::uint8_t((i % 31) ^ (i / 256));
            auto packed = compress_zlib(raw, level);
            for (unsigned i = 0; i < 500; ++i) {
                auto bad = packed;
                bad[rng() % bad.size()] ^= std::uint8_t(1u << (rng() % 8));
                Bytes a, z;
                bool x = decode(bad, raw.size(), buf, a), y = decode(bad, raw.size(), 7, z);
                check(x == y && (!x || a == z), "decoder differential mutation mismatch");
                ++mutations;
            }
        }
        // Cancellation must propagate without retrying the stream.
        auto packed = compress_zlib(Bytes(400000, 42), 6);
        Reader r(packed);
        Writer w;
        bool cancelled = false;
        try {
            detail::try_extract_libdeflate(
                r, 0, packed.size(), 400000, w, buf, [](U64) { throw std::runtime_error("cancelled"); }, 0,
                "cancel");
        } catch (const std::runtime_error& e) {
            cancelled = std::string(e.what()) == "cancelled";
        }
        check(cancelled && w.data.size() == buf, "cancellation not propagated at bounded write");
        std::cout << "PASS " << valid << " valid archives, " << fast << " fast selections, " << fallback
                  << " fallbacks, " << invalid << " invalid cases, " << mutations
                  << " differential mutations and cancellation\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
