#include "ba2_core.hpp"

#include <algorithm>
#include <array>
#include <cassert>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

using namespace sevenbsa;
namespace fs = std::filesystem;

namespace {

void put_u16(std::uint8_t* p, std::uint16_t v) {
    p[0] = v;
    p[1] = v >> 8;
}
void put_u32(std::uint8_t* p, std::uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = v >> (8 * i);
}
void put_u64(std::uint8_t* p, std::uint64_t v) {
    for (int i = 0; i < 8; i++) p[i] = v >> (8 * i);
}

class FdReader final : public RandomAccessReader {
public:
    explicit FdReader(const fs::path& path) {
        f_ = std::fopen(path.c_str(), "rb");
        if (!f_) throw std::runtime_error("fopen failed");
        struct stat st {};
        if (::fstat(fileno(f_), &st) != 0) throw std::runtime_error("fstat failed");
        size_ = static_cast<std::uint64_t>(st.st_size);
    }
    ~FdReader() override {
        if (f_) std::fclose(f_);
    }
    std::optional<std::uint64_t> size() const override { return size_; }
    void read_at(std::uint64_t offset, void* dst, std::size_t bytes) override {
        auto* p = static_cast<std::uint8_t*>(dst);
        std::size_t done = 0;
        while (done < bytes) {
            const auto n = ::pread(fileno(f_), p + done, bytes - done, static_cast<off_t>(offset + done));
            if (n < 0) throw std::runtime_error("pread failed");
            if (n == 0) throw std::runtime_error("unexpected EOF");
            done += static_cast<std::size_t>(n);
        }
    }

private:
    FILE* f_{};
    std::uint64_t size_{};
};

class FileWriter final : public SequentialWriter {
public:
    explicit FileWriter(const fs::path& path) {
        f_ = std::fopen(path.c_str(), "wb");
        if (!f_) throw std::runtime_error("fopen writer failed");
    }
    ~FileWriter() override {
        if (f_) std::fclose(f_);
    }
    void write(const void* src, std::size_t bytes) override {
        if (bytes && std::fwrite(src, 1, bytes, f_) != bytes) throw std::runtime_error("fwrite failed");
    }

private:
    FILE* f_{};
};

class VectorWriter final : public SequentialWriter {
public:
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        data.insert(data.end(), p, p + bytes);
    }
    std::vector<std::uint8_t> data;
};

class BytesReader final : public SequentialReader {
public:
    explicit BytesReader(std::vector<std::uint8_t> data) : data_(std::move(data)) {}
    std::size_t read(void* dst, std::size_t cap) override {
        const std::size_t n = std::min(cap, data_.size() - pos_);
        if (n) std::memcpy(dst, data_.data() + pos_, n);
        pos_ += n;
        return n;
    }

private:
    std::vector<std::uint8_t> data_;
    std::size_t pos_ = 0;
};

class VectorRandomReader final : public RandomAccessReader {
public:
    explicit VectorRandomReader(const std::vector<std::uint8_t>& data) : data_(data) {}
    std::optional<std::uint64_t> size() const override { return data_.size(); }
    void read_at(std::uint64_t offset, void* dst, std::size_t bytes) override {
        if (offset > data_.size() || bytes > data_.size() - static_cast<std::size_t>(offset))
            throw std::runtime_error("vector read out of range");
        if (bytes) std::memcpy(dst, data_.data() + static_cast<std::size_t>(offset), bytes);
    }

private:
    const std::vector<std::uint8_t>& data_;
};

class HashWriter final : public SequentialWriter {
public:
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        for (std::size_t i = 0; i < bytes; i++) {
            h ^= p[i];
            h *= 1099511628211ull;
        }
        count += bytes;
    }
    std::uint64_t h = 1469598103934665603ull;
    std::uint64_t count = 0;
};

class PatternReader final : public SequentialReader {
public:
    PatternReader(std::uint64_t size, std::uint32_t seed) : remaining_(size), pos_(0), seed_(seed) {}
    std::size_t read(void* dst, std::size_t cap) override {
        const std::size_t n = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, cap));
        auto* p = static_cast<std::uint8_t*>(dst);
        // Highly compressible but not all-zero: deterministic 4 KiB motif.
        for (std::size_t i = 0; i < n; i++) p[i] = static_cast<std::uint8_t>(((pos_ + i) & 0xFFFu) ^ seed_);
        remaining_ -= n;
        pos_ += n;
        return n;
    }

private:
    std::uint64_t remaining_, pos_;
    std::uint32_t seed_;
};

std::uint64_t expected_pattern_hash(std::uint64_t size, std::uint32_t seed) {
    std::uint64_t h = 1469598103934665603ull;
    for (std::uint64_t i = 0; i < size; i++) {
        const auto b = static_cast<std::uint8_t>((i & 0xFFFu) ^ seed);
        h ^= b;
        h *= 1099511628211ull;
    }
    return h;
}

long peak_rss_kib() {
    struct rusage ru {};
    if (getrusage(RUSAGE_SELF, &ru) != 0) return -1;
    return ru.ru_maxrss;
}

void pwrite_all(int fd, std::uint64_t off, const void* src, std::size_t len) {
    const auto* p = static_cast<const std::uint8_t*>(src);
    std::size_t done = 0;
    while (done < len) {
        const auto n = ::pwrite(fd, p + done, len - done, static_cast<off_t>(off + done));
        if (n <= 0) throw std::runtime_error("pwrite failed");
        done += n;
    }
}

void test_sparse_random_access(const fs::path& dir) {
    const auto path = dir / "sparse_8g.ba2";
    FILE* f = std::fopen(path.c_str(), "w+b");
    if (!f) throw std::runtime_error("create sparse failed");
    const int fd = fileno(f);
    const std::uint64_t payload_off = (8ull << 30) + 12345;
    const std::string payload = "RANDOM-ACCESS-ABOVE-4G-WORKS";
    const std::uint64_t names_off = payload_off + payload.size();
    const std::string name = "meshes/test/high_offset.bin";
    const std::uint64_t final_size = names_off + 2 + name.size();
    if (::ftruncate(fd, static_cast<off_t>(final_size)) != 0) throw std::runtime_error("ftruncate failed");

    std::array<std::uint8_t, 24> h{};
    std::memcpy(h.data(), "BTDX", 4);
    put_u32(h.data() + 4, 1);
    std::memcpy(h.data() + 8, "GNRL", 4);
    put_u32(h.data() + 12, 1);
    put_u64(h.data() + 16, names_off);
    pwrite_all(fd, 0, h.data(), h.size());
    std::array<std::uint8_t, 36> r{};
    put_u32(r.data(), fo4_bscrc32("high_offset"));
    std::memcpy(r.data() + 4, "bin", 3);
    put_u32(r.data() + 8, fo4_bscrc32("meshes\\test"));
    r[12] = 0;
    r[13] = 1;
    put_u16(r.data() + 14, 16);
    put_u64(r.data() + 16, payload_off);
    put_u32(r.data() + 24, 0);
    put_u32(r.data() + 28, payload.size());
    put_u32(r.data() + 32, 0xBAADF00D);
    pwrite_all(fd, 24, r.data(), r.size());
    pwrite_all(fd, payload_off, payload.data(), payload.size());
    std::array<std::uint8_t, 2> nl{};
    put_u16(nl.data(), name.size());
    pwrite_all(fd, names_off, nl.data(), 2);
    pwrite_all(fd, names_off + 2, name.data(), name.size());
    std::fflush(f);
    std::fclose(f);

    struct stat st {};
    if (::stat(path.c_str(), &st) != 0) throw std::runtime_error("stat failed");
    FdReader reader(path);
    auto arc = Ba2GnrlArchive::open(reader);
    assert(arc.entries().size() == 1);
    assert(arc.entries()[0].offset == payload_off);
    VectorWriter out;
    arc.extract(reader, 0, out);
    assert(std::string(out.data.begin(), out.data.end()) == payload);
    std::cout << "[PASS] sparse random access: apparent=" << static_cast<unsigned long long>(st.st_size)
              << " bytes, allocated~=" << static_cast<unsigned long long>(st.st_blocks) * 512ull
              << " bytes, member offset=" << payload_off << "\n";
}

void test_bounded_writer(const fs::path& dir) {
    const auto path = dir / "bounded_writer.ba2";
    constexpr std::size_t kEntries = 64;
    constexpr std::uint64_t kEach = 8ull << 20; // 8 MiB each = 512 MiB logical input.
    std::vector<InputEntry> inputs;
    inputs.reserve(kEntries);
    for (std::size_t i = 0; i < kEntries; i++) {
        InputEntry e;
        e.path = "meshes/probe/file_" + std::to_string(i) + ".bin";
        e.declared_size = kEach;
        const auto seed = static_cast<std::uint32_t>(i);
        e.open = [seed, size = kEach]() -> std::unique_ptr<SequentialReader> {
            return std::make_unique<PatternReader>(size, seed);
        };
        inputs.push_back(std::move(e));
    }
    const long before = peak_rss_kib();
    GnrlWriteStats stats;
    {
        FileWriter out(path);
        GnrlWriteOptions opt;
        opt.compress = true;
        opt.zlib_level = 1;
        opt.io_buffer_size = 1u << 20;
        stats = Ba2GnrlWriter::write(inputs, out, opt);
    }
    const long after = peak_rss_kib();
    assert(stats.logical_input_bytes == kEntries * kEach);
    FdReader reader(path);
    auto arc = Ba2GnrlArchive::open(reader);
    assert(arc.entries().size() == kEntries);
    for (const std::size_t idx : {std::size_t(0), kEntries / 2, kEntries - 1}) {
        HashWriter hw;
        arc.extract(reader, idx, hw);
        assert(hw.count == kEach);
        assert(hw.h == expected_pattern_hash(kEach, static_cast<std::uint32_t>(idx)));
    }
    const auto file_size = fs::file_size(path);
    std::cout << "[PASS] bounded sequential writer: logical=" << stats.logical_input_bytes
              << " bytes, spool=" << stats.spooled_bytes << " bytes, archive=" << file_size
              << " bytes, peakRSS(before/after)=" << before << "/" << after << " KiB\n";
    // This is intentionally generous; the point is to reject archive-sized RAM use.
    if (!std::getenv("SEVENBSA_SKIP_RSS_ASSERT") && after > 128 * 1024)
        throw std::runtime_error("peak RSS exceeded 128 MiB bounded-memory target");
}

void test_parity_regressions() {
    const std::vector<std::uint8_t> duplicate(64 * 1024, 0x5A);
    const std::vector<std::uint8_t> strings_payload{'S', 'T', 'R', 'I', 'N', 'G', 'S', '-', 'R', 'A', 'W'};

    auto make_entry = [](std::string path, std::vector<std::uint8_t> payload, bool compress) {
        InputEntry e;
        e.path = std::move(path);
        e.declared_size = payload.size();
        e.compress = compress;
        e.open = [payload = std::move(payload)]() -> std::unique_ptr<SequentialReader> {
            return std::make_unique<BytesReader>(payload);
        };
        return e;
    };

    std::vector<InputEntry> inputs;
    inputs.push_back(make_entry("duplicate/a.dat", duplicate, true));
    inputs.push_back(make_entry("duplicate/b.dat", duplicate, true));
    inputs.push_back(make_entry("strings/test.strings", strings_payload, false));

    VectorWriter output;
    GnrlWriteOptions options;
    options.compress = true;
    options.zlib_level = 6;
    Ba2GnrlWriter::write(inputs, output, options);

    VectorRandomReader reader(output.data);
    const auto arc = Ba2GnrlArchive::open(reader);
    assert(arc.entries().size() == 3);

    const auto& a = arc.entries()[0];
    const auto& b = arc.entries()[1];
    const auto& strings = arc.entries()[2];

    // Mature FO4 tools share byte-identical payloads rather than storing them twice.
    assert(a.offset == b.offset);
    assert(a.packed_size != 0 && b.packed_size != 0);

    // GNRL has only a 4-byte extension token. Long filename suffixes remain complete
    // in the name table while the record token is truncated ("strings" -> "stri").
    assert(strings.path == "strings\\test.strings");
    assert(strings.extension == "stri");

    // Per-entry compatibility policy can force raw storage even when archive-wide
    // compression is enabled.
    assert(strings.packed_size == 0);
    assert(strings.unpacked_size == strings_payload.size());

    VectorWriter extracted;
    arc.extract(reader, 2, extracted);
    assert(extracted.data == strings_payload);

    // v7/v8 share the tested GNRL record layout. Keep a native regression for both
    // in addition to the external Archive2/CAO interoperability corpus.
    for (const std::uint32_t version : {7u, 8u}) {
        VectorWriter versioned;
        options.version = version;
        Ba2GnrlWriter::write(inputs, versioned, options);
        VectorRandomReader versioned_reader(versioned.data);
        const auto versioned_arc = Ba2GnrlArchive::open(versioned_reader);
        assert(versioned_arc.version() == version);
        assert(versioned_arc.entries().size() == 3);
        assert(versioned_arc.entries()[0].offset == versioned_arc.entries()[1].offset);
        assert(versioned_arc.entries()[2].extension == "stri");
        VectorWriter versioned_extract;
        versioned_arc.extract(versioned_reader, 2, versioned_extract);
        assert(versioned_extract.data == strings_payload);
    }

    std::cout << "[PASS] parity regressions: v1/v7/v8 GNRL, long extensions, per-entry raw storage, shared "
                 "duplicate payloads\n";
}

void test_malformed_name_rejection() {
    // Build a minimal valid archive, then replace the name table with a path that
    // contains an embedded NUL. Such a name cannot represent a Windows/Bethesda
    // filesystem path and must not reach the 7-Zip host as a truncated BSTR.
    std::vector<std::uint8_t> payload{'A', 'B', 'C'};
    InputEntry input;
    input.path = "meshes/test.txt";
    input.declared_size = payload.size();
    input.compress = false;
    input.open = [payload]() -> std::unique_ptr<SequentialReader> {
        return std::make_unique<BytesReader>(payload);
    };
    VectorWriter output;
    GnrlWriteOptions options;
    options.compress = false;
    Ba2GnrlWriter::write({input}, output, options);

    const std::uint64_t names =
        std::uint64_t(output.data[16]) | (std::uint64_t(output.data[17]) << 8) |
        (std::uint64_t(output.data[18]) << 16) | (std::uint64_t(output.data[19]) << 24) |
        (std::uint64_t(output.data[20]) << 32) | (std::uint64_t(output.data[21]) << 40) |
        (std::uint64_t(output.data[22]) << 48) | (std::uint64_t(output.data[23]) << 56);
    const std::string bad("meshes/abc\0evil.txt", 19);
    output.data.resize(static_cast<std::size_t>(names));
    output.data.push_back(static_cast<std::uint8_t>(bad.size()));
    output.data.push_back(0);
    output.data.insert(output.data.end(), bad.begin(), bad.end());

    bool rejected = false;
    try {
        VectorRandomReader reader(output.data);
        (void)Ba2GnrlArchive::open(reader);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    InputEntry bad_input;
    bad_input.path = bad;
    bad_input.declared_size = payload.size();
    bad_input.compress = false;
    bad_input.open = [payload]() -> std::unique_ptr<SequentialReader> {
        return std::make_unique<BytesReader>(payload);
    };
    VectorWriter sink;
    rejected = false;
    try {
        Ba2GnrlWriter::write({bad_input}, sink, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);
    std::cout << "[PASS] malformed-name rejection: embedded NUL blocked on read and write\n";
}

class ThrowingReader final : public SequentialReader {
public:
    std::size_t read(void*, std::size_t) override { throw std::runtime_error("injected input failure"); }
};

class FailingWriter final : public SequentialWriter {
public:
    explicit FailingWriter(std::size_t limit) : limit_(limit) {}
    void write(const void*, std::size_t bytes) override {
        if (written_ + bytes > limit_) throw std::runtime_error("injected output failure");
        written_ += bytes;
    }
    std::size_t written() const noexcept { return written_; }

private:
    std::size_t limit_ = 0;
    std::size_t written_ = 0;
};

void test_writer_failure_paths() {
    const std::vector<std::uint8_t> payload(4096, 0xA5);
    auto normal = [&]() {
        InputEntry e;
        e.path = "meshes/failure.bin";
        e.declared_size = payload.size();
        e.open = [payload]() -> std::unique_ptr<SequentialReader> {
            return std::make_unique<BytesReader>(payload);
        };
        return e;
    };

    GnrlWriteOptions options;
    options.io_buffer_size = 512;

    // Impossible GNRL sizes must be rejected before the stream factory is touched.
    bool factory_called = false;
    InputEntry huge;
    huge.path = "meshes/too_big.bin";
    huge.declared_size = std::uint64_t(std::numeric_limits<std::uint32_t>::max()) + 1;
    huge.open = [&factory_called]() -> std::unique_ptr<SequentialReader> {
        factory_called = true;
        return std::make_unique<ThrowingReader>();
    };
    VectorWriter sink;
    bool rejected = false;
    try {
        Ba2GnrlWriter::write({huge}, sink, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected && !factory_called);

    // A source read error must propagate cleanly.
    InputEntry bad_source;
    bad_source.path = "meshes/source_error.bin";
    bad_source.declared_size = 1;
    bad_source.open = []() -> std::unique_ptr<SequentialReader> {
        return std::make_unique<ThrowingReader>();
    };
    rejected = false;
    try {
        Ba2GnrlWriter::write({bad_source}, sink, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    // Declared-size mismatch must be detected after streaming.
    auto mismatch = normal();
    mismatch.declared_size = payload.size() + 1;
    rejected = false;
    try {
        Ba2GnrlWriter::write({mismatch}, sink, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    // Destination failures must propagate instead of being swallowed.
    FailingWriter fail_out(32);
    rejected = false;
    try {
        Ba2GnrlWriter::write({normal()}, fail_out, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    // Name-table length is a real uint16 limit.
    auto long_name = normal();
    long_name.path = std::string(65536, 'a') + ".bin";
    rejected = false;
    try {
        Ba2GnrlWriter::write({long_name}, sink, options);
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    std::cout
        << "[PASS] writer failure paths: >4GiB precheck, input/output errors, size mismatch, name limit\n";
}

std::vector<std::uint8_t> make_test_bc1_dds(std::uint32_t width, std::uint32_t height, std::uint32_t mips,
                                            bool cubemap = false) {
    constexpr std::uint32_t DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PIXELFORMAT = 0x1000,
                            DDSD_MIPMAPCOUNT = 0x20000, DDSD_LINEARSIZE = 0x80000;
    constexpr std::uint32_t DDPF_FOURCC = 0x4;
    constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8, DDSCAPS_TEXTURE = 0x1000, DDSCAPS_MIPMAP = 0x400000;
    constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x200, DDSCAPS2_ALLFACES = 0xFC00;
    auto mip_size = [](std::uint32_t w, std::uint32_t h) {
        return std::uint64_t((w + 3) / 4) * ((h + 3) / 4) * 8;
    };
    std::vector<std::uint8_t> d(128, 0);
    std::memcpy(d.data(), "DDS ", 4);
    put_u32(d.data() + 4, 124);
    put_u32(d.data() + 8,
            DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT | DDSD_LINEARSIZE);
    put_u32(d.data() + 12, height);
    put_u32(d.data() + 16, width);
    put_u32(d.data() + 20, static_cast<std::uint32_t>(mip_size(width, height)));
    put_u32(d.data() + 28, mips);
    put_u32(d.data() + 76, 32);
    put_u32(d.data() + 80, DDPF_FOURCC);
    put_u32(d.data() + 84, 0x31545844u); // DXT1
    put_u32(d.data() + 108, DDSCAPS_TEXTURE | (mips > 1 ? DDSCAPS_COMPLEX | DDSCAPS_MIPMAP : 0));
    if (cubemap) put_u32(d.data() + 112, DDSCAPS2_CUBEMAP | DDSCAPS2_ALLFACES);
    const unsigned faces = cubemap ? 6 : 1;
    for (unsigned face = 0; face < faces; ++face) {
        std::uint32_t w = width, h = height;
        for (std::uint32_t mip = 0; mip < mips; ++mip) {
            const auto n = static_cast<std::size_t>(mip_size(w, h));
            const auto base = d.size();
            d.resize(base + n);
            for (std::size_t i = 0; i < n; ++i)
                d[base + i] = static_cast<std::uint8_t>((face * 31u + mip * 17u + i) & 0xFFu);
            w = std::max<std::uint32_t>(1, w / 2);
            h = std::max<std::uint32_t>(1, h / 2);
        }
    }
    return d;
}

void test_dx10_roundtrip() {
    const auto large = make_test_bc1_dds(1024, 1024, 11, false);
    const auto cube = make_test_bc1_dds(64, 64, 7, true);
    auto mk = [](std::string path, std::vector<std::uint8_t> bytes) {
        InputEntry e;
        e.path = std::move(path);
        e.declared_size = bytes.size();
        e.compress = true;
        e.open = [bytes = std::move(bytes)]() -> std::unique_ptr<SequentialReader> {
            return std::make_unique<BytesReader>(bytes);
        };
        return e;
    };
    std::vector<InputEntry> inputs;
    inputs.push_back(mk("textures/large_bc1.dds", large));
    inputs.push_back(mk("textures/cube_bc1.dds", cube));
    VectorWriter archive_bytes;
    Dx10WriteOptions opts;
    opts.version = 8;
    opts.compress = true;
    opts.zlib_level = 6;
    const auto stats = Ba2Dx10Writer::write(inputs, archive_bytes, opts);
    assert(stats.entry_count == 2);
    assert(stats.logical_input_bytes == large.size() + cube.size());

    VectorRandomReader rr(archive_bytes.data);
    const auto arc = Ba2Dx10Archive::open(rr);
    assert(arc.version() == 8 && arc.entries().size() == 2);
    assert(arc.entries()[0].chunk_count == 3); // 1024, 512, then remaining mips.
    assert(arc.entries()[0].chunks[0].start_mip == 0 && arc.entries()[0].chunks[0].end_mip == 0);
    assert(arc.entries()[0].chunks[1].start_mip == 1 && arc.entries()[0].chunks[1].end_mip == 1);
    assert(arc.entries()[0].chunks[2].start_mip == 2 && arc.entries()[0].chunks[2].end_mip == 10);
    assert(arc.entries()[1].cubemap() && arc.entries()[1].chunk_count == 1);

    for (std::size_t i = 0; i < 2; ++i) {
        VectorWriter decoded;
        arc.extract(rr, i, decoded);
        const auto& original = i == 0 ? large : cube;
        const std::size_t original_header = 128;
        assert(decoded.data.size() == 148 + (original.size() - original_header));
        assert(std::equal(original.begin() + original_header, original.end(), decoded.data.begin() + 148));
        assert(std::memcmp(decoded.data.data(), "DDS ", 4) == 0);
    }
    // v1/v7 use the same validated DX10 record layout; keep native coverage for
    // both alongside the v8 Archive2-parity case.
    for (const std::uint32_t version : {1u, 7u}) {
        VectorWriter vb;
        opts.version = version;
        Ba2Dx10Writer::write(inputs, vb, opts);
        VectorRandomReader vr(vb.data);
        const auto va = Ba2Dx10Archive::open(vr);
        assert(va.version() == version && va.entries().size() == 2);
        assert(va.entries()[0].chunk_count == 3 && va.entries()[1].chunk_count == 1);
    }
    std::cout << "[PASS] DX10 native roundtrip: v1/v7/v8, Archive2 chunk policy, canonical DDS "
                 "reconstruction, cubemap\n";
}

void test_dx10_writer_rejections() {
    const auto valid = make_test_bc1_dds(64, 64, 7, false);
    auto expect_reject = [](std::vector<std::uint8_t> bytes, std::uint64_t declared = 0,
                            Dx10WriteOptions opts = {}) {
        InputEntry e;
        e.path = "textures/bad.dds";
        e.declared_size = declared ? declared : bytes.size();
        e.compress = true;
        e.open = [bytes = std::move(bytes)]() -> std::unique_ptr<SequentialReader> {
            return std::make_unique<BytesReader>(bytes);
        };
        VectorWriter out;
        bool rejected = false;
        try {
            Ba2Dx10Writer::write({e}, out, opts);
        } catch (const std::exception&) {
            rejected = true;
        }
        assert(rejected);
    };

    auto bad_magic = valid;
    std::memcpy(bad_magic.data(), "BAD!", 4);
    expect_reject(std::move(bad_magic));
    auto bad_fmt = valid;
    put_u32(bad_fmt.data() + 84, 0);
    expect_reject(std::move(bad_fmt));
    auto too_wide = valid;
    put_u32(too_wide.data() + 16, 70000);
    expect_reject(std::move(too_wide));
    auto short_data = valid;
    short_data.resize(128 + 8);
    expect_reject(std::move(short_data));

    // Convert the valid legacy header to a DX10 header that declares a texture array.
    auto array_tex = valid;
    array_tex.resize(valid.size() + 20);
    std::move_backward(array_tex.begin() + 128, array_tex.begin() + valid.size(), array_tex.end());
    put_u32(array_tex.data() + 84, 0x30315844u); // DX10
    put_u32(array_tex.data() + 128, 71);
    put_u32(array_tex.data() + 132, 3);
    put_u32(array_tex.data() + 136, 0);
    put_u32(array_tex.data() + 140, 2);
    put_u32(array_tex.data() + 144, 0);
    expect_reject(std::move(array_tex));

    Dx10WriteOptions bad_chunks;
    bad_chunks.max_chunk_count = 5;
    expect_reject(valid, valid.size(), bad_chunks);
    Dx10WriteOptions bad_threshold;
    bad_threshold.single_mip_chunk_x = 0;
    expect_reject(valid, valid.size(), bad_threshold);

    auto mismatch = valid;
    InputEntry e;
    e.path = "textures/mismatch.dds";
    e.declared_size = mismatch.size() - 1;
    e.compress = true;
    e.open = [mismatch]() -> std::unique_ptr<SequentialReader> {
        return std::make_unique<BytesReader>(mismatch);
    };
    VectorWriter sink;
    bool rejected = false;
    try {
        Ba2Dx10Writer::write({e}, sink, {});
    } catch (const std::exception&) {
        rejected = true;
    }
    assert(rejected);

    std::cout << "[PASS] DX10 writer rejection paths: malformed header/format, dimensions, arrays, short "
                 "data, limits, size mismatch\\n";
}

void test_hash_normalization() {
    assert(fo4_bscrc32("Meshes/Test") == fo4_bscrc32("meshes\\test"));
    std::cout << "[PASS] FO4 BSCRC32 slash/case normalization\n";
}

} // namespace

int main() {
    try {
        const fs::path dir = fs::temp_directory_path() / "sevenbsa-m0";
        fs::create_directories(dir);
        test_hash_normalization();
        test_dx10_roundtrip();
        test_dx10_writer_rejections();
        test_malformed_name_rejection();
        test_writer_failure_paths();
        test_parity_regressions();
        test_sparse_random_access(dir);
        test_bounded_writer(dir);
        std::cout << "ALL CORE TESTS PASSED\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << "\n";
        return 1;
    }
}
