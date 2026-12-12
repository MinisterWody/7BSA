// Add to Archive levels 1-9 (PackOptions::level) for every archive type: every level must store the same
// files as level 5 (BSArch's own archive), compressed exactly where BSArch compresses them and unpacking
// to exactly the same bytes; levels 6-9 (and 2-4 for zlib) must give an archive no bigger than the level
// below, and 6-9 no bigger than level 5. The result must not depend on the thread count or on direct writing.

#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "bsarch_dds.hpp"
#include "bsarch_pack.hpp"
#include "bsarch_stored.hpp"

#include <cstring>
#include <iostream>
#include <map>
#include <random>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sevenbsa;
namespace ba = sevenbsa::bsarch;
using Bytes = std::vector<std::uint8_t>;

namespace {

int failures = 0;
void check(bool ok, const std::string& what) {
    std::cout << (ok ? "ok   " : "FAIL ") << what << "\n";
    if (!ok) ++failures;
}

struct SeqOut final : SequentialWriter {
    Bytes data;
    void write(const void* src, std::size_t n) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        data.insert(data.end(), p, p + n);
    }
};
struct SeekOut final : ba::SeekableWriter {
    Bytes data;
    std::size_t pos = 0;
    void write(const void* src, std::size_t n) override {
        if (pos + n > data.size()) data.resize(pos + n);
        std::memcpy(data.data() + pos, src, n);
        pos += n;
    }
    void seek(std::uint64_t p) override { pos = std::size_t(p); }
};
struct MemReader final : RandomAccessReader {
    const Bytes& b;
    explicit MemReader(const Bytes& bytes) : b(bytes) {}
    std::optional<std::uint64_t> size() const override { return b.size(); }
    void read_at(std::uint64_t off, void* dst, std::size_t n) override {
        if (off > b.size() || n > b.size() - off) throw std::runtime_error("read outside");
        std::memcpy(dst, b.data() + off, n);
    }
};

// Text-like data: words from a small vocabulary, so that encoders differ in how they parse it.
Bytes text(std::size_t n, std::uint32_t seed) {
    static const char* words[] = {"meshes", "textures", "armor", "plate", "_d.dds", "nif", "Fallout",
                                  "\r\n",   "0.000",    "1.0",   " ",     "=",      "[",   "]"};
    std::mt19937 rng(seed);
    Bytes b;
    while (b.size() < n) {
        const char* w = words[rng() % (sizeof(words) / sizeof(words[0]))];
        b.insert(b.end(), w, w + std::strlen(w));
    }
    b.resize(n);
    return b;
}
Bytes noise(std::size_t n, std::uint32_t seed, int repeat) {
    std::mt19937 rng(seed);
    Bytes b(n);
    for (auto& x : b) x = std::uint8_t(rng());
    for (std::size_t i = std::size_t(repeat); repeat && i < n; ++i)
        if (rng() % 4) b[i] = b[i - std::size_t(repeat)];
    return b;
}
// Floats with smooth structure, like mesh vertex streams.
Bytes floats(std::size_t n, std::uint32_t seed) {
    std::mt19937 rng(seed);
    Bytes b(n);
    float x = 0;
    for (std::size_t i = 0; i + 4 <= n; i += 4) {
        x += float(int(rng() % 200) - 100) / 10000.0f;
        std::memcpy(b.data() + i, &x, 4);
    }
    return b;
}
Bytes texture(std::uint32_t dxgi, std::uint32_t w, std::uint32_t h, std::uint32_t mips, std::uint32_t seed) {
    Bytes t(bsarch_dds::kMaxHeaderSize);
    bsarch_dds::set_up_header(t.data(), dxgi, w, h, mips, false, false, 0);
    t.resize(bsarch_dds::header_size(t.data()));
    std::int64_t size = 0;
    for (std::uint32_t m = 0; m < mips; ++m) size += bsarch_dds::mip_size(w, h, dxgi, int(m));
    const auto body = noise(std::size_t(size), seed, 64);
    t.insert(t.end(), body.begin(), body.end());
    return t;
}

struct Case {
    std::string label;
    ba::ArchiveType type;
    ba::Codec codec = ba::Codec::Default;
    std::vector<std::pair<std::string, Bytes>> files;
};

Bytes pack(const Case& c, int level, std::size_t threads, bool direct) {
    std::vector<ba::PackSource> sources;
    for (std::size_t i = 0; i < c.files.size(); ++i) {
        ba::PackSource s;
        s.name = c.files[i].first;
        s.size = c.files[i].second.size();
        s.load = [&c, i] { return c.files[i].second; };
        sources.push_back(std::move(s));
    }
    ba::PackOptions o;
    o.type = c.type;
    o.codec = c.codec;
    o.compress = true;
    o.level = level;
    o.threads = threads;
    o.direct_write = direct;
    if (direct) {
        SeekOut out;
        ba::pack(sources, out, o);
        return out.data;
    }
    SeqOut out;
    ba::pack(sources, out, o);
    return out.data;
}

struct Unpacked {
    std::map<std::string, Bytes> files;      // lower-cased name -> unpacked bytes
    std::map<std::string, std::string> kind; // per stored block: "c" compressed / "r" raw
};

std::string lower(std::string s) {
    for (auto& ch : s)
        if (ch >= 'A' && ch <= 'Z')
            ch = char(ch - 'A' + 'a');
        else if (ch == '\\')
            ch = '/';
    return s;
}

template <class A> void read_all(const A& a, MemReader& r, Unpacked& u) {
    for (std::size_t i = 0; i < a.entries().size(); ++i) {
        SeqOut out;
        a.extract(r, i, out);
        u.files[lower(a.entries()[i].path)] = std::move(out.data);
        ba::StoredData d;
        std::string k;
        if (ba::stored_data(a, r, i, d))
            for (const auto& b : d.blocks) k += b.compressed ? 'c' : 'r';
        u.kind[lower(a.entries()[i].path)] = k;
    }
}

Unpacked unpack(const Case& c, const Bytes& archive) {
    MemReader r(archive);
    Unpacked u;
    switch (c.type) {
    case ba::ArchiveType::FO4:
    case ba::ArchiveType::SF:
        read_all(Ba2GnrlArchive::open(r), r, u);
        break;
    case ba::ArchiveType::FO4DDS:
    case ba::ArchiveType::SFDDS:
        read_all(Ba2Dx10Archive::open(r), r, u);
        break;
    case ba::ArchiveType::TES3: {
        auto a = Tes3Archive::open(r);
        for (std::size_t i = 0; i < a.entries().size(); ++i) {
            SeqOut out;
            a.extract(r, i, out);
            u.files[lower(a.entries()[i].path)] = std::move(out.data);
        }
        break;
    }
    default:
        read_all(BsaArchive::open(r), r, u);
        break;
    }
    return u;
}

void run(const Case& c) {
    const Bytes level5 = pack(c, 5, 4, true);
    const auto base = unpack(c, level5);
    check(base.files.size() == c.files.size(), c.label + ": level 5 holds every file");
    std::size_t previous = 0;
    for (int level = 1; level <= 9; ++level) {
        if (level == 5) {
            previous = level5.size();
            continue;
        }
        const std::string l = c.label + " level " + std::to_string(level);
        const Bytes a = pack(c, level, 4, true);
        const auto u = unpack(c, a);
        check(u.files == base.files, l + ": unpacks to the same files");
        check(u.kind == base.kind, l + ": compressed exactly where BSArch compresses");
        check(pack(c, level, 1, false) == a, l + ": same bytes on 1 thread through the spool");
        // Levels 2-4 keep the lower levels' blocks only for zlib (LZ4: one encoder per level).
        const bool lz4 = c.type == ba::ArchiveType::SSE || c.codec == ba::Codec::LZ4 ||
                         (c.type == ba::ArchiveType::SFDDS && c.codec != ba::Codec::Zlib);
        if (level > 1 && level != 6 && (level > 5 || !lz4))
            check(a.size() <= previous, l + ": no bigger than the level below (" + std::to_string(a.size()) +
                                            " vs " + std::to_string(previous) + ")");
        if (level > 5)
            check(a.size() <= level5.size(), l + ": no bigger than level 5 (" + std::to_string(a.size()) +
                                                 " vs " + std::to_string(level5.size()) + ")");
        previous = a.size();
    }
}

} // namespace

int main() {
    try {
        std::vector<std::pair<std::string, Bytes>> general = {
            {"meshes\\armor\\plate.nif", floats(300000, 1)},
            {"meshes\\Armor\\Plate2.nif", floats(120000, 2)},
            {"materials\\armor\\plate.bgsm", text(9000, 3)},
            {"interface\\menu.swf", noise(150000, 4, 0)},
            {"scripts\\quest.pex", text(70000, 5)},
            {"meshes\\copy.nif", floats(300000, 1)}, // shared with plate.nif
            {"meshes\\empty.nif", {}},
            {"meshes\\tiny.nif", text(3, 6)},
            {"sound\\fx\\door.wav", noise(40000, 7, 9)}, // never compressed (BSArch's DoNotCompress)
            {"strings\\mod_english.strings", text(20000, 8)},
            {"misc\\repeat.bin", noise(200000, 9, 300)},
        };
        auto with_big = general;
        with_big.push_back({"meshes\\terrain\\big.btr", noise((9u << 20) + 123, 10, 700)}); // > 8 MiB: zlib 9
        std::vector<std::pair<std::string, Bytes>> textures = {
            {"textures\\armor\\plate_d.dds", texture(71, 256, 256, 9, 11)},  // BC1
            {"textures\\armor\\plate_n.dds", texture(98, 512, 256, 10, 12)}, // BC7
            {"textures\\sky\\sky_e.dds", texture(87, 64, 64, 7, 13)},        // B8G8R8A8
            {"textures\\copy_d.dds", texture(71, 256, 256, 9, 11)},
            {"textures\\tiny.dds", texture(71, 4, 4, 1, 14)},
        };
        std::vector<std::pair<std::string, Bytes>> mixed = general;
        mixed.insert(mixed.end(), textures.begin(), textures.end());

        run({"FO4 Main", ba::ArchiveType::FO4, ba::Codec::Default, with_big});
        run({"FO4 Textures", ba::ArchiveType::FO4DDS, ba::Codec::Default, textures});
        run({"Starfield Main (zlib)", ba::ArchiveType::SF, ba::Codec::Default, general});
        run({"Starfield Main (LZ4)", ba::ArchiveType::SF, ba::Codec::LZ4, general});
        run({"Starfield Textures (LZ4)", ba::ArchiveType::SFDDS, ba::Codec::Default, textures});
        run({"Starfield Textures (zlib)", ba::ArchiveType::SFDDS, ba::Codec::Zlib, textures});
        run({"Skyrim SE BSA (LZ4 frames)", ba::ArchiveType::SSE, ba::Codec::Default, mixed});
        run({"FO3/NV/Skyrim LE BSA", ba::ArchiveType::FO3, ba::Codec::Default, mixed});
        run({"Oblivion BSA", ba::ArchiveType::TES4, ba::Codec::Default, mixed});
        run({"Skyrim SE texture BSA", ba::ArchiveType::SSE, ba::Codec::Default, textures});
        run({"Morrowind BSA", ba::ArchiveType::TES3, ba::Codec::Default, general});
    } catch (const std::exception& e) {
        check(false, std::string("exception: ") + e.what());
    }
    std::cout << (failures ? "FAILED: " : "all passed, failures: ") << failures << "\n";
    return failures ? 1 : 0;
}
