#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <random>
#include <stdexcept>
#include <type_traits>
#include <vector>
using namespace sevenbsa;
using Bytes = std::vector<std::uint8_t>;
namespace fs = std::filesystem;
constexpr std::uint64_t output_cap = 1u << 20;
constexpr std::size_t trials = 5000;
void require(bool ok, const char* why) {
    if (!ok) throw std::logic_error(why);
}
struct Reader : RandomAccessReader {
    Bytes b;
    std::optional<std::uint64_t> size() const override { return b.size(); }
    void read_at(std::uint64_t offset, void* dest, std::size_t n) override {
        if (offset > b.size() || n > b.size() - offset) throw std::runtime_error("read outside mutation");
        if (n) std::memcpy(dest, b.data() + offset, n);
    }
};
struct Sink : SequentialWriter {
    std::uint64_t n = 0, limit;
    explicit Sink(std::uint64_t cap) : limit(cap) {}
    void write(const void*, std::size_t count) override {
        require(n <= limit && count <= limit - n, "decoder wrote beyond declared size");
        n += count;
    }
};
struct Counts {
    std::size_t open_ok = 0, open_bad = 0, decode_ok = 0, decode_bad = 0, skipped = 0;
};
template <class Archive> void exercise(Reader& reader, Counts& counts) {
    try {
        auto a = Archive::open(reader);
        ++counts.open_ok;
        for (std::size_t i = 0; i < a.entries().size(); ++i) {
            const auto& e = a.entries()[i];
            std::uint64_t n;
            if constexpr (std::is_same_v<Archive, Ba2Dx10Archive>)
                n = e.reconstructed_size();
            else
                n = e.unpacked_size;
            // Fuzzing must not allocate multi-GiB outputs from mutated size words.
            if (n > output_cap) {
                ++counts.skipped;
                continue;
            }
            Sink sink(n);
            std::uint64_t last = 0;
            try {
                a.extract(reader, i, sink, 257, [&](std::uint64_t progress) {
                    require(progress >= last && progress <= n, "nonmonotonic or oversized progress");
                    last = progress;
                });
                require(sink.n == n, "successful extraction length differs from record");
                ++counts.decode_ok;
            } catch (const std::runtime_error&) {
                ++counts.decode_bad;
            }
        }
    } catch (const std::runtime_error&) {
        ++counts.open_bad;
    }
}
void mutate(Bytes& b, std::mt19937_64& rng) {
    for (unsigned ops = 1 + rng() % 6; ops-- && !b.empty();) {
        const auto p = std::size_t(rng() % b.size());
        switch (rng() % 7) {
        case 0:
            b[p] ^= std::uint8_t(1u << (rng() % 8));
            break;
        case 1:
            b[p] = std::uint8_t(rng());
            break;
        case 2:
            b.resize(rng() % b.size());
            break;
        case 3:
            b.insert(b.begin() + p, std::uint8_t(rng()));
            break;
        case 4:
            std::fill_n(b.begin() + p, std::min<std::size_t>(1 + rng() % 16, b.size() - p),
                        std::uint8_t(rng()));
            break;
        case 5:
            b.erase(b.begin() + p);
            break;
        case 6: {
            auto q = std::size_t(rng() % b.size());
            std::swap(b[p], b[q]);
            break;
        }
        }
    }
}
int main(int argc, char** argv) {
    try {
        require(argc == 2, "usage: metadata_fuzz SEED_DIR");
        std::vector<fs::path> paths;
        for (const auto& entry : fs::directory_iterator(argv[1]))
            if (entry.path().extension() == ".ba2" || entry.path().extension() == ".bsa")
                paths.push_back(entry.path());
        std::sort(paths.begin(), paths.end());
        require(paths.size() == 13, "expected 13 deterministic seeds");
        std::mt19937_64 rng(0xB37E5DA14ULL);
        Counts total;
        for (const auto& path : paths) {
            std::ifstream f(path, std::ios::binary);
            Bytes seed((std::istreambuf_iterator<char>(f)), {});
            require(seed.size() >= 24, "missing seed");
            const bool legacy = path.extension() == ".bsa",
                       texture = !legacy && std::memcmp(seed.data() + 8, "DX10", 4) == 0;
            auto dispatch = [&](Reader& r, Counts& c) {
                if (legacy)
                    exercise<BsaArchive>(r, c);
                else if (texture)
                    exercise<Ba2Dx10Archive>(r, c);
                else
                    exercise<Ba2GnrlArchive>(r, c);
            };
            Reader reader;
            reader.b = seed;
            Counts base;
            dispatch(reader, base);
            require(base.open_ok == 1 && base.open_bad == 0 && base.decode_ok > 0 && base.decode_bad == 0 &&
                        base.skipped == 0,
                    "invalid seed");
            Counts counts;
            for (std::size_t it = 0; it < trials; ++it) {
                reader.b = seed;
                mutate(reader.b, rng);
                dispatch(reader, counts);
            }
            require(counts.open_ok + counts.open_bad == trials, "mutation accounting mismatch");
            total.open_ok += counts.open_ok;
            total.open_bad += counts.open_bad;
            total.decode_ok += counts.decode_ok;
            total.decode_bad += counts.decode_bad;
            total.skipped += counts.skipped;
            std::cout << path.filename().string() << " mutations=" << trials << " open_ok=" << counts.open_ok
                      << " open_rejected=" << counts.open_bad << " decoded=" << counts.decode_ok
                      << " decode_rejected=" << counts.decode_bad << " decode_budget_skips=" << counts.skipped
                      << '\n';
        }
        std::cout << "PASS mutations=" << trials * paths.size() << " open_ok=" << total.open_ok
                  << " open_rejected=" << total.open_bad << " decoded=" << total.decode_ok
                  << " decode_rejected=" << total.decode_bad << " decode_budget_skips=" << total.skipped
                  << '\n';
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << '\n';
        return 1;
    }
}
