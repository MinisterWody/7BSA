// The BSArch packer's two output paths (spool, direct writing) and its copy path (PackSource::stored):
// every combination must give the same archive, and stored data that is damaged or not laid out
// as BSArch lays it out must be replaced by the file's own data, never kept.

#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "bsarch_dds.hpp"
#include "bsarch_pack.hpp"
#include "bsarch_stored.hpp"

#include <cstring>
#include <functional>
#include <iostream>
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
struct VecWriter final : SequentialWriter {
    Bytes& v;
    explicit VecWriter(Bytes& out) : v(out) {}
    void write(const void* src, std::size_t n) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        v.insert(v.end(), p, p + n);
    }
};

Bytes noise(std::size_t n, std::uint32_t seed, int repeat) {
    std::mt19937 rng(seed);
    Bytes b(n);
    for (auto& x : b) x = std::uint8_t(rng());
    for (std::size_t i = std::size_t(repeat); repeat && i < n; ++i) b[i] = b[i - std::size_t(repeat)];
    return b;
}

Bytes texture(std::uint32_t dxgi, std::uint32_t w, std::uint32_t h, std::uint32_t mips, std::uint32_t seed) {
    Bytes t(bsarch_dds::kMaxHeaderSize);
    bsarch_dds::set_up_header(t.data(), dxgi, w, h, mips, false, false, 0);
    t.resize(bsarch_dds::header_size(t.data()));
    std::int64_t size = 0;
    for (std::uint32_t m = 0; m < mips; ++m) size += bsarch_dds::mip_size(w, h, dxgi, int(m));
    const auto body = noise(std::size_t(size), seed, 97);
    t.insert(t.end(), body.begin(), body.end());
    return t;
}

struct Case {
    std::string label;
    ba::ArchiveType type;
    std::vector<std::pair<std::string, Bytes>> files; // in input order
};

ba::PackOptions options(ba::ArchiveType type, std::size_t threads, bool direct) {
    ba::PackOptions o;
    o.type = type;
    o.compress = true;
    o.threads = threads;
    o.direct_write = direct;
    o.spool_memory = 1u << 16; // small: exercise the spool's temporary file too
    return o;
}

Bytes pack_files(const Case& c, bool direct, std::size_t threads,
                 const std::function<bool(std::size_t, ba::StoredData&)>& stored, ba::PackResult* result) {
    std::vector<ba::PackSource> sources;
    for (std::size_t i = 0; i < c.files.size(); ++i) {
        ba::PackSource s;
        s.name = c.files[i].first;
        s.size = c.files[i].second.size();
        s.load = [&c, i] { return c.files[i].second; };
        if (stored) s.stored = [&stored, i](ba::StoredData& d) { return stored(i, d); };
        sources.push_back(std::move(s));
    }
    const auto o = options(c.type, threads, direct);
    if (direct) {
        SeekOut out;
        auto r = ba::pack(sources, out, o);
        if (result) *result = r;
        return out.data;
    }
    SeqOut out;
    auto r = ba::pack(sources, out, o);
    if (result) *result = r;
    return out.data;
}

// The stored data of each input file in `archive` (looked up by name).
std::function<bool(std::size_t, ba::StoredData&)> stored_from(const Case& c, const Bytes& archive) {
    auto reader = std::make_shared<MemReader>(archive);
    std::function<bool(std::size_t, ba::StoredData&)> fn;
    auto index_of = [&c](const std::vector<std::string>& names) {
        std::vector<std::size_t> map(c.files.size(), std::size_t(-1));
        for (std::size_t i = 0; i < c.files.size(); ++i) {
            std::string n = c.files[i].first;
            for (auto& ch : n)
                if (ch == '\\') ch = '/';
            for (std::size_t k = 0; k < names.size(); ++k) {
                std::string m = names[k];
                for (auto& ch : m)
                    if (ch == '\\') ch = '/';
                auto lower = [](std::string s) {
                    for (auto& ch : s)
                        if (ch >= 'A' && ch <= 'Z') ch = char(ch - 'A' + 'a');
                    return s;
                };
                if (lower(m) == lower(n)) map[i] = k;
            }
        }
        return map;
    };
    if (c.type == ba::ArchiveType::FO4 || c.type == ba::ArchiveType::SF) {
        auto a = std::make_shared<Ba2GnrlArchive>(Ba2GnrlArchive::open(*reader));
        std::vector<std::string> names;
        for (const auto& e : a->entries()) names.push_back(e.path);
        auto map = index_of(names);
        fn = [a, reader, map](std::size_t i, ba::StoredData& d) {
            return ba::stored_data(*a, *reader, map[i], d);
        };
    } else if (c.type == ba::ArchiveType::FO4DDS || c.type == ba::ArchiveType::SFDDS) {
        auto a = std::make_shared<Ba2Dx10Archive>(Ba2Dx10Archive::open(*reader));
        std::vector<std::string> names;
        for (const auto& e : a->entries()) names.push_back(e.path);
        auto map = index_of(names);
        fn = [a, reader, map](std::size_t i, ba::StoredData& d) {
            return ba::stored_data(*a, *reader, map[i], d);
        };
    } else {
        auto a = std::make_shared<BsaArchive>(BsaArchive::open(*reader));
        std::vector<std::string> names;
        for (const auto& e : a->entries()) names.push_back(e.path);
        auto map = index_of(names);
        fn = [a, reader, map](std::size_t i, ba::StoredData& d) {
            return ba::stored_data(*a, *reader, map[i], d);
        };
    }
    return fn;
}

void run(const Case& c) {
    for (const std::size_t threads : {std::size_t(1), std::size_t(4)}) {
        const std::string t = " (" + std::to_string(threads) + " thread" + (threads > 1 ? "s)" : ")");
        ba::PackResult r{};
        const Bytes spooled = pack_files(c, false, threads, {}, &r);
        const Bytes direct = pack_files(c, true, threads, {}, &r);
        check(spooled == direct, c.label + ": direct writing = spool" + t);
        const auto stored = stored_from(c, spooled);
        const std::size_t n = c.files.size();

        Bytes got = pack_files(c, true, threads, stored, &r);
        check(got == spooled && r.copied_files == n, c.label + ": all stored data kept, same archive" + t);
        got = pack_files(c, false, threads, stored, &r);
        check(got == spooled && r.copied_files == n,
              c.label + ": all stored data kept through the spool" + t);

        // Each kind of unusable stored data for file 0 (a compressed one): the file is packed from its
        // own data instead, and the archive stays the same.
        struct Bad {
            const char* what;
            std::function<void(ba::StoredData&)> spoil;
            bool returns = true;
        };
        const std::vector<Bad> bad = {
            {"damaged block",
             [](ba::StoredData& d) { d.blocks.back().bytes[d.blocks.back().bytes.size() / 2] ^= 0x5A; }},
            {"truncated block", [](ba::StoredData& d) { d.blocks.back().bytes.pop_back(); }},
            {"trailing bytes", [](ba::StoredData& d) { d.blocks.back().bytes.push_back(0); }},
            {"wrong size",
             [](ba::StoredData& d) {
                 d.blocks.back().usize += 1;
                 d.size += 1;
             }},
            {"other codec",
             [](ba::StoredData& d) {
                 d.codec = d.codec == ba::Codec::Zlib ? ba::Codec::LZ4 : ba::Codec::Zlib;
             }},
            {"stored where BSArch compresses",
             [&c](ba::StoredData& d) {
                 auto& b = d.blocks.back();
                 b.compressed = false;
                 b.bytes.assign(c.files[0].second.end() - std::ptrdiff_t(b.usize), c.files[0].second.end());
             }},
            {"other chunks", [](ba::StoredData& d) { d.blocks.back().end_mip += 1; }},
            {"not offered", [](ba::StoredData&) {}, false},
        };
        for (const auto& b : bad) {
            // LZ4 blocks and frames carry no checksum: a changed literal still decodes to the full size.
            // (Unpacking and compressing again would carry such damage along just the same.)
            if (std::string(b.what) == "damaged block" &&
                (c.type == ba::ArchiveType::SFDDS || c.type == ba::ArchiveType::SSE))
                continue;
            if (std::string(b.what) == "other chunks" && c.type != ba::ArchiveType::FO4DDS &&
                c.type != ba::ArchiveType::SFDDS)
                continue;
            if (std::string(b.what) == "stored where BSArch compresses" &&
                (c.type == ba::ArchiveType::FO4DDS || c.type == ba::ArchiveType::SFDDS))
                continue;
            auto spoiled = [&](std::size_t i, ba::StoredData& d) {
                if (!stored(i, d)) return false;
                if (i == 0) {
                    b.spoil(d);
                    return b.returns;
                }
                return true;
            };
            for (const bool dw : {true, false}) {
                got = pack_files(c, dw, threads, spoiled, &r);
                check(got == spooled && r.copied_files == n - 1,
                      c.label + ": " + b.what + " is not kept" + (dw ? "" : " (spool)") + t);
            }
        }
        auto throwing = [&](std::size_t i, ba::StoredData& d) -> bool {
            if (i == 1) throw std::runtime_error("read error");
            return stored(i, d);
        };
        got = pack_files(c, true, threads, throwing, &r);
        check(got == spooled && r.copied_files == n - 1,
              c.label + ": a read error falls back to the file" + t);
    }
}

} // namespace

int main() {
    try {
        Case gnrl{"FO4 Main", ba::ArchiveType::FO4, {}};
        gnrl.files = {
            {"meshes\\a.nif", noise(70000, 1, 300)},
            {"meshes\\b.nif", noise(70000, 1, 300)}, // same as a.nif: shared
            {"meshes\\c.nif", noise(0, 2, 0)},
            {"scripts\\d.pex", noise(150000, 3, 7)},
            {"sound\\fx\\e.wav", noise(5000, 4, 11)},       // BSArch stores sound uncompressed
            {"textures\\f.bin", noise(9u << 20, 5, 4093)}}; // over 8 MiB: zlib instead of libdeflate
        run(gnrl);
        Case sf = gnrl;
        sf.label = "Starfield Main";
        sf.type = ba::ArchiveType::SF;
        run(sf);

        Case dx10{"FO4 Textures", ba::ArchiveType::FO4DDS, {}};
        dx10.files = {{"textures\\a_d.dds", texture(71, 1024, 1024, 11, 10)}, // BC1, 4 chunks
                      {"textures\\b_n.dds", texture(98, 512, 256, 10, 11)},   // BC7
                      {"textures\\c_d.dds", texture(71, 1024, 1024, 11, 10)}, // same as a_d: shared
                      {"textures\\d_s.dds", texture(87, 64, 64, 7, 12)}};     // B8G8R8A8, one chunk
        run(dx10);
        Case sfdds = dx10;
        sfdds.label = "Starfield Textures (LZ4)";
        sfdds.type = ba::ArchiveType::SFDDS;
        run(sfdds);

        Case bsa{"Skyrim LE BSA", ba::ArchiveType::FO3, gnrl.files};
        bsa.files.pop_back();
        run(bsa);
        Case sse = bsa;
        sse.label = "Skyrim SE BSA (LZ4 frames)";
        sse.type = ba::ArchiveType::SSE;
        run(sse);
        Case tes4 = bsa;
        tes4.label = "Oblivion BSA";
        tes4.type = ba::ArchiveType::TES4;
        run(tes4);
        Case sse_tex{"Skyrim SE texture BSA (embedded names)", ba::ArchiveType::SSE, dx10.files};
        run(sse_tex);
    } catch (const std::exception& e) {
        std::cout << "FAIL exception: " << e.what() << "\n";
        return 1;
    }
    std::cout << (failures ? "FAILED: " : "passed, ") << failures << " failures\n";
    return failures ? 1 : 0;
}
