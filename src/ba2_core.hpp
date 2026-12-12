#pragma once

#include "bsarch_dds.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace sevenbsa {

class RandomAccessReader {
public:
    virtual ~RandomAccessReader() = default;
    virtual std::optional<std::uint64_t> size() const = 0;
    virtual void read_at(std::uint64_t offset, void* dst, std::size_t bytes) = 0;
};

class SequentialReader {
public:
    virtual ~SequentialReader() = default;
    // Returns 0 at EOF.
    virtual std::size_t read(void* dst, std::size_t capacity) = 0;
};

class SequentialWriter {
public:
    virtual ~SequentialWriter() = default;
    virtual void write(const void* src, std::size_t bytes) = 0;
};

struct GnrlEntry {
    std::string path;
    std::uint32_t name_hash = 0;
    std::uint32_t dir_hash = 0;
    std::string extension;
    std::uint64_t offset = 0;
    std::uint32_t packed_size = 0; // 0 means stored/uncompressed.
    std::uint32_t unpacked_size = 0;
    std::uint8_t mod_index = 0;
    std::uint8_t chunk_count = 1;
    std::uint16_t chunk_header_size = 16;
    std::uint32_t tail = 0xBAADF00D;

    bool compressed() const noexcept { return packed_size != 0; }
    std::uint64_t stored_size() const noexcept { return compressed() ? packed_size : unpacked_size; }
};

class Ba2GnrlArchive {
public:
    static Ba2GnrlArchive open(RandomAccessReader& reader);

    std::uint32_t version() const noexcept { return version_; }
    std::uint64_t name_table_offset() const noexcept { return name_table_offset_; }
    const std::vector<GnrlEntry>& entries() const noexcept { return entries_; }

    // Fully validates/decompresses one member while streaming it to out.
    // A null/discard writer can be used for 7z "test" mode.
    void extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                 std::size_t buffer_size = 1u << 20,
                 const std::function<void(std::uint64_t)>& progress = {}) const;

private:
    std::uint32_t version_ = 0;
    std::uint64_t name_table_offset_ = 0;
    std::vector<GnrlEntry> entries_;
};

struct Dx10Chunk {
    std::uint64_t offset = 0;
    std::uint32_t packed_size = 0; // 0 means stored/uncompressed.
    std::uint32_t unpacked_size = 0;
    std::uint16_t start_mip = 0;
    std::uint16_t end_mip = 0;
    std::uint32_t tail = 0xBAADF00D;

    bool compressed() const noexcept { return packed_size != 0; }
    std::uint64_t stored_size() const noexcept { return compressed() ? packed_size : unpacked_size; }
};

struct Dx10Entry {
    std::string path;
    std::uint32_t name_hash = 0;
    std::uint32_t dir_hash = 0;
    std::string extension;
    std::uint8_t mod_index = 0;
    std::uint8_t chunk_count = 0;
    std::uint16_t chunk_header_size = 24;
    std::uint16_t height = 0;
    std::uint16_t width = 0;
    std::uint8_t num_mips = 0;
    std::uint8_t dxgi_format = 0;
    std::uint8_t flags = 0;
    std::uint8_t tile_mode = 0;
    bool xbox = false; // BSArch treats textures in archives named "*_xbox.*" as Xbox textures
    std::vector<Dx10Chunk> chunks;

    bool cubemap() const noexcept { return (flags & 0x01u) != 0; }
    // Bethesda BA2 stores image data without a DDS header. Extraction writes the header BSArch
    // writes: 128 bytes for the formats a legacy DDS header can describe, else 148 bytes with the
    // DX10 extension (see bsarch_dds.hpp).
    std::uint64_t header_size() const noexcept { return bsarch_dds::unpack_header_size(dxgi_format, xbox); }
    std::uint64_t reconstructed_size() const noexcept {
        std::uint64_t n = header_size();
        for (const auto& c : chunks) n += c.unpacked_size;
        return n;
    }
    std::uint64_t stored_size() const noexcept {
        std::uint64_t n = 0;
        for (const auto& c : chunks) n += c.stored_size();
        return n;
    }
    bool any_compressed() const noexcept {
        for (const auto& c : chunks)
            if (c.compressed()) return true;
        return false;
    }
};

// The DDS header unpacking writes in front of a DX10 texture (BSArch's TwbDDS.SetUpHeader).
std::vector<std::uint8_t> dx10_unpack_header(const Dx10Entry& e);

class Ba2Dx10Archive {
public:
    static Ba2Dx10Archive open(RandomAccessReader& reader);

    std::uint32_t version() const noexcept { return version_; }
    std::uint64_t name_table_offset() const noexcept { return name_table_offset_; }
    const std::vector<Dx10Entry>& entries() const noexcept { return entries_; }
    // BSArch unpacks the textures of an archive whose file name contains "_xbox." with an Xbox
    // DDS header (TwbBSFileEntry.IsXbox); the caller knows the file name.
    void set_xbox(bool xbox) noexcept {
        for (auto& e : entries_) e.xbox = xbox;
    }

    // Reconstructs a valid DDS stream without transcoding the texture payload.
    void extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                 std::size_t buffer_size = 1u << 20,
                 const std::function<void(std::uint64_t)>& progress = {}) const;

private:
    std::uint32_t version_ = 0;
    std::uint64_t name_table_offset_ = 0;
    std::vector<Dx10Entry> entries_;
};

struct InputEntry {
    std::string path;
    std::uint64_t declared_size = 0;
    // Per-entry compression policy. The writer also honors GnrlWriteOptions::compress.
    bool compress = true;
    // The factory is called once. It must return a fresh stream positioned at 0.
    std::function<std::unique_ptr<SequentialReader>()> open;
};

// DDS preflight uses the same parser and mip-size rules as the DX10 writer.
struct DdsInfo {
    std::uint32_t width, height, mips, dxgi, header_size;
    bool cubemap;
};
DdsInfo inspect_dds(SequentialReader& reader, std::uint64_t declared_size, const std::string& path);

struct Dx10WriteOptions {
    std::uint32_t version = 8; // FO4 v1/v7/v8 or Starfield v2/v3.
    bool compress = true;      // Texture chunks use zlib when enabled.
    int zlib_level = 6;
    bool share = true;                 // Reuse byte-identical complete payloads.
    bool store_if_larger = true;       // Store expanding payloads instead (streaming may use temporary disk).
    bool use_libdeflate = false;       // Explicit opt-in; requires compiled backend.
    int lz4_level = 12;                // 0 = ratio-safe auto (9/12); fixed 1..12.
    int libdeflate_level = 12;         // 1..12 (independent of zlib_level).
    bool libdeflate_adaptive = false;  // Opt-in deterministic size-based policy.
    bool libdeflate_segmented = false; // Opt-in bounded independent DEFLATE fragments for oversized members.
    bool libdeflate_linked = false;    // Seed each fragment with the previous 32 KiB of stream history.
    bool libdeflate_best = false;      // Try levels 10, 11, 12; keep shortest buffered stream.
    bool libdeflate_content = false;   // Opt-in high-entropy probe; requires adaptive mode.
    std::size_t libdeflate_max_input_bytes = 32u << 20;
    bool allow_streaming_fallback = false; // Explicit opt-in for oversized/unknown-size inputs.
    std::size_t io_buffer_size = 1u << 20;
    std::uint8_t max_chunk_count = 4; // BGS engine hard limit.
    std::uint16_t single_mip_chunk_x = 512;
    std::uint16_t single_mip_chunk_y = 512;
    // Requested parallel member preparation; 1 preserves the streaming serial path.
    // The budget bounds the conservative estimate of concurrent codec scratch,
    // not total process RSS (metadata, allocator overhead and OS cache are separate).
    // Set only for independent thread-safe input factories (native loose files).
    bool worker_input_safe = false;
    std::size_t threads = 1;
    std::uint64_t worker_memory_budget = 512ull << 20;
    // Called on the caller thread after an input stream is released. In parallel
    // mode this reports successful staging, not completion of compression.
    std::function<void(std::size_t)> input_consumed;
    std::function<void(std::uint64_t)> progress;
    std::function<void(std::size_t)> entry_complete;
};

struct Dx10WriteStats {
    std::uint64_t logical_input_bytes = 0;
    std::uint64_t spooled_bytes = 0;
    std::uint64_t archive_bytes = 0;
    std::size_t entry_count = 0;
    // Largest scheduled batch; workers may finish before others start.
    std::size_t max_parallel_workers = 0;
    std::uint64_t peak_worker_reservation = 0;
};

class Ba2Dx10Writer {
public:
    // Accepts standard DDS streams and writes a PC DX10 texture BA2. Pixel data
    // is never transcoded; only DDS metadata is converted into BA2 records and
    // mip payloads are chunked/compressed.
    static Dx10WriteStats write(const std::vector<InputEntry>& entries, SequentialWriter& output,
                                const Dx10WriteOptions& options = {});
};

struct GnrlWriteOptions {
    std::uint32_t version = 1; // FO4 v1/v7/v8 or Starfield v2/v3.
    bool compress = true;
    int zlib_level = 6;
    bool share = true;                 // Reuse byte-identical complete payloads.
    bool store_if_larger = true;       // Store expanding payloads instead (streaming may use temporary disk).
    bool use_libdeflate = false;       // Explicit opt-in; requires compiled backend.
    int lz4_level = 12;                // 0 = ratio-safe auto (9/12); fixed 1..12.
    int libdeflate_level = 12;         // 1..12 (independent of zlib_level).
    bool libdeflate_adaptive = false;  // Opt-in deterministic size-based policy.
    bool libdeflate_segmented = false; // Opt-in bounded independent DEFLATE fragments for oversized members.
    bool libdeflate_linked = false;    // Seed each fragment with the previous 32 KiB of stream history.
    bool libdeflate_best = false;      // Try levels 10, 11, 12; keep shortest buffered stream.
    bool libdeflate_content = false;   // Opt-in high-entropy probe; requires adaptive mode.
    std::size_t libdeflate_max_input_bytes = 32u << 20;
    bool allow_streaming_fallback = false; // Explicit opt-in for oversized/unknown-size inputs.
    std::size_t io_buffer_size = 1u << 20;
    // Optional cumulative logical-input progress callback. Throwing aborts the write.
    // Requested parallel member preparation; 1 preserves the streaming serial path.
    // The budget bounds the conservative estimate of concurrent codec scratch,
    // not total process RSS (metadata, allocator overhead and OS cache are separate).
    // Set only for independent thread-safe input factories (native loose files).
    bool worker_input_safe = false;
    std::size_t threads = 1;
    std::uint64_t worker_memory_budget = 512ull << 20;
    // Called on the caller thread after an input stream is released. In parallel
    // mode this reports successful staging, not completion of compression.
    std::function<void(std::size_t)> input_consumed;
    std::function<void(std::uint64_t)> progress;
    // Called after one input entry has been fully consumed/prepared. Throwing aborts.
    std::function<void(std::size_t)> entry_complete;
};

struct GnrlWriteStats {
    std::uint64_t logical_input_bytes = 0;
    std::uint64_t spooled_bytes = 0;
    std::uint64_t archive_bytes = 0;
    std::size_t entry_count = 0;
    // Largest scheduled batch; workers may finish before others start.
    std::size_t max_parallel_workers = 0;
    std::uint64_t peak_worker_reservation = 0;
};

class Ba2GnrlWriter {
public:
    // Writes a complete BA2 to a forward-only destination. The implementation never
    // seeks the destination. Payloads are prepared into an anonymous temporary spool
    // one item at a time, so RAM is O(buffer size + metadata), not O(archive size).
    static GnrlWriteStats write(const std::vector<InputEntry>& entries, SequentialWriter& output,
                                const GnrlWriteOptions& options = {});
};

// Bethesda/xEdit FO4 path hash: CRC32-table recurrence with initial value 0,
// no initial/final XOR, after ASCII lowercasing and slash normalization.
std::uint32_t fo4_bscrc32(std::string text);

} // namespace sevenbsa
