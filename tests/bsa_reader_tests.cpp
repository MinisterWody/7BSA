#include "bsa_core.hpp"

#include <algorithm>
#ifdef NDEBUG
#undef NDEBUG // Keep the assertions active in Release test builds.
#endif
#include <cassert>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sevenbsa;

namespace {

class VectorRandomReader final : public RandomAccessReader {
public:
    explicit VectorRandomReader(std::vector<std::uint8_t> data) : data_(std::move(data)) {}
    std::optional<std::uint64_t> size() const override { return data_.size(); }
    void read_at(std::uint64_t offset, void* dst, std::size_t bytes) override {
        if (offset > data_.size() || bytes > data_.size() - static_cast<std::size_t>(offset))
            throw std::runtime_error("test reader out of range");
        if (bytes) std::memcpy(dst, data_.data() + offset, bytes);
    }
    std::vector<std::uint8_t>& bytes() { return data_; }

private:
    std::vector<std::uint8_t> data_;
};

class VectorWriter final : public SequentialWriter {
public:
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        data.insert(data.end(), p, p + bytes);
    }
    std::vector<std::uint8_t> data;
};

std::vector<std::uint8_t> load(const std::string& name) {
    const std::string path = std::string(SEVENBSA_SOURCE_DIR) + "/tests/fixtures/bsa/" + name;
    std::ifstream f(path, std::ios::binary);
    if (!f) throw std::runtime_error("cannot open fixture: " + path);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

std::vector<std::uint8_t> alpha_nif() {
    const std::string prefix = "Gamebryo File Format, Version 20.2.0.7\n";
    std::vector<std::uint8_t> out(prefix.begin(), prefix.end());
    for (int rep = 0; rep < 4; ++rep)
        for (int i = 0; i < 64; ++i) out.push_back(static_cast<std::uint8_t>(i));
    return out;
}
std::vector<std::uint8_t> repeat_txt() {
    const std::string unit = "Bethesda7z-BSA-repeat-";
    std::vector<std::uint8_t> out;
    out.reserve(unit.size() * 4096 + 3);
    for (int i = 0; i < 4096; ++i) out.insert(out.end(), unit.begin(), unit.end());
    out.insert(out.end(), {'E', 'N', 'D'});
    return out;
}
std::vector<std::uint8_t> raw_wav() {
    std::vector<std::uint8_t> out = {'R', 'I', 'F', 'F', 0x00, 0x10, 0x00, 0x00,
                                     'W', 'A', 'V', 'E', 'f',  'm',  't',  ' '};
    for (int i = 0; i < 4096; ++i) out.push_back(static_cast<std::uint8_t>((i * 13 + 7) & 0xFF));
    return out;
}
std::vector<std::uint8_t> large_dds() {
    std::vector<std::uint8_t> out = {'D', 'D', 'S', ' '};
    for (int rep = 0; rep < 900; ++rep)
        for (int i = 0; i < 251; ++i) out.push_back(static_cast<std::uint8_t>(i));
    return out;
}
std::vector<std::uint8_t> linked_bin() {
    std::vector<std::uint8_t> out(190000);
    for (std::size_t i = 0; i < out.size(); ++i)
        out[i] = static_cast<std::uint8_t>((i * 17 + (i / 97) * 3) & 0xFF);
    return out;
}

const BsaEntry& find_entry(const BsaArchive& a, const std::string& path, std::size_t* index = nullptr) {
    for (std::size_t i = 0; i < a.entries().size(); ++i) {
        if (a.entries()[i].path == path) {
            if (index) *index = i;
            return a.entries()[i];
        }
    }
    throw std::runtime_error("missing entry: " + path);
}

void expect_extract(BsaArchive& a, VectorRandomReader& r, const std::string& path,
                    const std::vector<std::uint8_t>& expected) {
    std::size_t index = 0;
    (void)find_entry(a, path, &index);
    VectorWriter w;
    std::uint64_t last_progress = 0;
    a.extract(r, index, w, 257, [&](std::uint64_t n) {
        assert(n >= last_progress);
        last_progress = n;
    });
    assert(w.data == expected);
    assert(last_progress == expected.size());
}

void test_v103() {
    VectorRandomReader r(load("synthetic_v103_mixed.bsa"));
    auto a = BsaArchive::open(r);
    assert(a.version() == 103);
    assert(a.entries().size() == 3 && a.folder_count() == 2);
    assert((a.archive_flags() & 0x100u) != 0); // v103 meaning is not embedded names.
    assert(!a.embeds_file_names());
    assert(!a.compressed_by_default());
    assert(!find_entry(a, "meshes\\alpha.nif").compressed);
    assert(find_entry(a, "meshes\\alpha.nif").unpacked_size == alpha_nif().size());
    assert(find_entry(a, "misc\\repeat.txt").compressed);
    assert(find_entry(a, "misc\\repeat.txt").unpacked_size == repeat_txt().size());
    expect_extract(a, r, "meshes\\alpha.nif", alpha_nif());
    expect_extract(a, r, "misc\\repeat.txt", repeat_txt());
    expect_extract(a, r, "misc\\empty.dat", {});
    std::cout << "[PASS] BSA v103: names, raw/zlib toggle, v103 0x100 non-embed semantics\n";
}

void test_v104() {
    VectorRandomReader r(load("synthetic_v104_embed_mixed.bsa"));
    auto a = BsaArchive::open(r);
    assert(a.version() == 104);
    assert(a.entries().size() == 3 && a.folder_count() == 3);
    assert(a.embeds_file_names() && a.compressed_by_default());
    assert(find_entry(a, "meshes\\alpha.nif").compressed);
    assert(find_entry(a, "meshes\\alpha.nif").unpacked_size == alpha_nif().size());
    assert(!find_entry(a, "sound\\raw.wav").compressed);
    assert(find_entry(a, "sound\\raw.wav").unpacked_size == raw_wav().size());
    expect_extract(a, r, "meshes\\alpha.nif", alpha_nif());
    expect_extract(a, r, "sound\\raw.wav", raw_wav());
    expect_extract(a, r, "misc\\empty.dat", {});
    std::cout << "[PASS] BSA v104: embedded names, zlib default, per-file raw override\n";
}

void test_v105() {
    VectorRandomReader r(load("synthetic_v105_lz4_mixed.bsa"));
    auto a = BsaArchive::open(r);
    assert(a.version() == 105);
    assert(a.entries().size() == 3 && a.folder_count() == 3);
    assert(a.embeds_file_names() && a.compressed_by_default());
    assert(find_entry(a, "textures\\large.dds").unpacked_size == large_dds().size());
    assert(find_entry(a, "scripts\\linked.bin").unpacked_size == linked_bin().size());
    assert(find_entry(a, "sound\\raw.wav").unpacked_size == raw_wav().size());
    expect_extract(a, r, "textures\\large.dds", large_dds());
    expect_extract(a, r, "scripts\\linked.bin", linked_bin());
    expect_extract(a, r, "sound\\raw.wav", raw_wav());
    std::cout << "[PASS] BSA v105: 24-byte folders, LZ4 independent/linked blocks, checksummed frames, raw "
                 "override\n";
}

void test_bsarch_corpus() {
    const std::string prefix = "step2-tools\\evidence\\bsarch-generated\\source\\";
    const std::vector<std::string> paths = {
        "meshes/nested/alpha.nif", "meshes/nested/beta.nif",     "textures/tiny.dds", "sound/test.wav",
        "misc/empty.txt",          "misc/longextension.strings", "scripts/multi.bin", "root.dat"};
    for (const auto& profile :
         std::vector<std::pair<std::string, unsigned>>{{"tes4", 103}, {"fo3", 104}, {"sse", 105}}) {
        for (const auto& mode : {"raw", "compressed", "relative"}) {
            const bool relative = std::string(mode) == "relative";
            const std::string fixture = profile.first + "-" + mode + ".bsa";
            VectorRandomReader r(load("bsarch/" + fixture));
            auto a = BsaArchive::open(r);
            assert(a.version() == profile.second);
            assert(a.entries().size() == (relative ? 7u : 8u));
            for (auto path : paths) {
                if (relative && path == "root.dat") continue;
                const auto expected = load("bsarch/source/" + path);
                std::replace(path.begin(), path.end(), '/', '\\');
                const auto archived = (relative ? std::string{} : prefix) + path;
                assert(find_entry(a, archived).unpacked_size == expected.size());
                expect_extract(a, r, archived, expected);
            }
            // BSArch shares the two identical mesh payloads in every case.
            const auto base = relative ? std::string{} : prefix;
            assert(find_entry(a, base + "meshes\\nested\\alpha.nif").offset ==
                   find_entry(a, base + "meshes\\nested\\beta.nif").offset);
            std::cout << "[PASS] BSArch fixture " << fixture << "\n";
        }
    }
}

void test_bsarchpro_corpus() {
    for (unsigned v : {103u, 104u, 105u}) {
        VectorRandomReader r(load("bsarchpro/pro" + std::to_string(v) + ".bsa"));
        auto a = BsaArchive::open(r);
        assert(a.version() == v && a.entries().size() == 3);
        if (v == 103) {
            expect_extract(a, r, "meshes\\alpha.nif", alpha_nif());
            expect_extract(a, r, "misc\\empty.dat", {});
            expect_extract(a, r, "misc\\repeat.txt", repeat_txt());
        } else if (v == 104) {
            expect_extract(a, r, "meshes\\alpha.nif", alpha_nif());
            expect_extract(a, r, "misc\\empty.dat", {});
            expect_extract(a, r, "sound\\raw.wav", raw_wav());
        } else {
            expect_extract(a, r, "scripts\\linked.bin", linked_bin());
            expect_extract(a, r, "sound\\raw.wav", raw_wav());
            expect_extract(a, r, "textures\\large.dds", large_dds());
        }
        std::cout << "[PASS] BSArchPro repack v" << v << "\n";
    }
}

void expect_open_reject(std::vector<std::uint8_t> b) {
    bool rejected = false;
    try {
        VectorRandomReader r(std::move(b));
        (void)BsaArchive::open(r);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);
}

void test_malformed_open() {
    auto b = load("synthetic_v104_embed_mixed.bsa");
    b[0] = 'X';
    expect_open_reject(b);
    b = load("synthetic_v104_embed_mixed.bsa");
    b[4] = 106;
    b[5] = b[6] = b[7] = 0;
    expect_open_reject(b);
    b = load("synthetic_v104_embed_mixed.bsa");
    // No declared file-name table, despite existing members.
    b[12] = static_cast<std::uint8_t>(b[12] & ~0x02u);
    b[28] = b[29] = b[30] = b[31] = 0;
    expect_open_reject(b);
    b = load("synthetic_v104_embed_mixed.bsa");
    // Corrupt first folder record's biased offset.
    b[48] ^= 0x01;
    expect_open_reject(b);
    b = load("synthetic_v104_embed_mixed.bsa");
    // Header file count mismatch.
    b[20] ^= 0x01;
    expect_open_reject(b);
    std::cout << "[PASS] BSA malformed-open rejection: magic/version/name flags/offset/count\n";
}

void test_malformed_extract() {
    {
        auto b = load("synthetic_v104_embed_mixed.bsa");
        VectorRandomReader r(std::move(b));
        auto a = BsaArchive::open(r);
        std::size_t idx = 0;
        const auto& e = find_entry(a, "meshes\\alpha.nif", &idx);
        // Damage a byte in the zlib stream, after embed prefix + u32 size.
        const std::uint8_t prefix_len = r.bytes()[e.offset];
        const std::size_t zoff = e.offset + 1u + prefix_len + 4u;
        r.bytes()[zoff + 3] ^= 0x80;
        VectorWriter w;
        bool rejected = false;
        try {
            a.extract(r, idx, w, 128);
        } catch (const std::exception&) {
            rejected = true;
        }
        assert(rejected);
    }
    {
        auto b = load("synthetic_v104_embed_mixed.bsa");
        VectorRandomReader r(std::move(b));
        auto a = BsaArchive::open(r);
        std::size_t idx = 0;
        const auto& e = find_entry(a, "meshes\\alpha.nif", &idx);
        const std::uint8_t prefix_len = r.bytes()[e.offset];
        const std::size_t usize_off = e.offset + 1u + prefix_len;
        r.bytes()[usize_off] ^= 0x01; // archive changed after directory open
        VectorWriter w;
        bool rejected = false;
        try {
            a.extract(r, idx, w, 128);
        } catch (const std::exception&) {
            rejected = true;
        }
        assert(rejected);
    }
    {
        auto b = load("synthetic_v105_lz4_mixed.bsa");
        VectorRandomReader r(std::move(b));
        auto a = BsaArchive::open(r);
        std::size_t idx = 0;
        const auto& e = find_entry(a, "scripts\\linked.bin", &idx);
        const std::uint8_t prefix_len = r.bytes()[e.offset];
        const std::size_t magic = e.offset + 1u + prefix_len + 4u;
        r.bytes()[magic] ^= 0x01;
        VectorWriter w;
        bool rejected = false;
        try {
            a.extract(r, idx, w, 128);
        } catch (const std::exception&) {
            rejected = true;
        }
        assert(rejected);
    }
    std::cout << "[PASS] BSA malformed-extract rejection: corrupt zlib and LZ4 frame\n";
}

} // namespace

int main() {
    test_v103();
    test_v104();
    test_v105();
    test_bsarch_corpus();
    test_bsarchpro_corpus();
    test_malformed_open();
    test_malformed_extract();
    std::cout << "All BSA reader synthetic tests passed.\n";
    return 0;
}
