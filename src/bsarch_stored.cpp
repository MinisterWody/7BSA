#include "bsarch_stored.hpp"

#include <array>
#include <cstdint>

namespace sevenbsa::bsarch {
namespace {

std::vector<std::uint8_t> read_bytes(RandomAccessReader& reader, std::uint64_t offset, std::uint64_t size) {
    const auto total = reader.size();
    if (total && (offset > *total || size > *total - offset))
        throw std::runtime_error("stored data outside archive");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(size));
    if (size) reader.read_at(offset, bytes.data(), bytes.size());
    return bytes;
}

// The BA2 reader decodes compressed data of version 3 archives as LZ4 blocks, all others as zlib.
Codec ba2_codec(std::uint32_t version) {
    return version == 3 ? Codec::LZ4 : Codec::Zlib;
}

} // namespace

bool stored_data(const Ba2GnrlArchive& archive, RandomAccessReader& reader, std::size_t index,
                 StoredData& out) {
    if (index >= archive.entries().size()) return false;
    const auto& e = archive.entries()[index];
    StoredData::Block b;
    b.compressed = e.compressed();
    b.usize = e.unpacked_size;
    b.bytes = read_bytes(reader, e.offset, e.stored_size());
    out = StoredData{};
    out.codec = ba2_codec(archive.version());
    out.size = e.unpacked_size;
    out.blocks.push_back(std::move(b));
    return true;
}

bool stored_data(const Ba2Dx10Archive& archive, RandomAccessReader& reader, std::size_t index,
                 StoredData& out) {
    if (index >= archive.entries().size()) return false;
    const auto& e = archive.entries()[index];
    if (e.chunks.empty()) return false;
    out = StoredData{};
    out.codec = ba2_codec(archive.version());
    out.head = dx10_unpack_header(e);
    out.size = e.reconstructed_size();
    for (const auto& c : e.chunks) {
        StoredData::Block b;
        b.compressed = c.compressed();
        b.usize = c.unpacked_size;
        b.start_mip = c.start_mip;
        b.end_mip = c.end_mip;
        b.bytes = read_bytes(reader, c.offset, c.stored_size());
        out.blocks.push_back(std::move(b));
    }
    return true;
}

bool stored_data(const BsaArchive& archive, RandomAccessReader& reader, std::size_t index, StoredData& out) {
    // The layout BsaArchive::extract reads: [embedded name][original size][stream] or [embedded name][data].
    if (index >= archive.entries().size()) return false;
    const auto& e = archive.entries()[index];
    std::uint64_t pos = e.offset, body = e.stored_size;
    if (archive.embeds_file_names()) {
        if (body < 1) return false;
        std::uint8_t len = 0;
        reader.read_at(pos, &len, 1);
        if (1u + len > body) return false;
        pos += 1u + len;
        body -= 1u + len;
    }
    StoredData::Block b;
    b.usize = e.unpacked_size;
    if (e.compressed) {
        if (body < 5) return false; // original size and a non-empty stream
        std::array<std::uint8_t, 4> size{};
        reader.read_at(pos, size.data(), size.size());
        const std::uint32_t original = std::uint32_t(size[0]) | (std::uint32_t(size[1]) << 8) |
                                       (std::uint32_t(size[2]) << 16) | (std::uint32_t(size[3]) << 24);
        if (original != e.unpacked_size) return false;
        pos += 4;
        body -= 4;
        b.compressed = true;
    } else if (body != e.unpacked_size) {
        return false;
    }
    b.bytes = read_bytes(reader, pos, body);
    out = StoredData{};
    out.codec = archive.version() >= 105 ? Codec::LZ4F : Codec::Zlib;
    out.size = e.unpacked_size;
    out.blocks.push_back(std::move(b));
    return true;
}

} // namespace sevenbsa::bsarch
