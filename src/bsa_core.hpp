#pragma once

#include "ba2_core.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sevenbsa {

struct BsaEntry {
    std::string path;
    std::uint64_t folder_hash = 0;
    std::uint64_t file_hash = 0;
    std::uint32_t offset = 0;
    std::uint32_t stored_size = 0;   // excludes the two high flag bits.
    std::uint32_t unpacked_size = 0; // decoded payload size, embedded-name prefix excluded.
    bool compression_toggle = false; // XOR with archive compressed-by-default.
    bool unknown_size_flag = false;  // bit 31; retained but deliberately not interpreted.
    bool compressed = false;
    bool synthetic_path = false;          // missing name-table component(s).
    bool embedded_name_recovered = false; // full embedded path matched lookup keys.

    std::uint64_t packed_size() const noexcept { return stored_size; }
};

class BsaArchive {
public:
    static BsaArchive open(RandomAccessReader& reader);

    std::uint32_t version() const noexcept { return version_; }
    std::uint32_t archive_flags() const noexcept { return archive_flags_; }
    std::uint32_t file_flags() const noexcept { return file_flags_; }
    std::uint32_t folder_count() const noexcept { return folder_count_; }
    bool compressed_by_default() const noexcept { return compressed_by_default_; }
    bool directory_names_present() const noexcept { return directory_names_present_; }
    bool file_names_present() const noexcept { return file_names_present_; }
    bool embeds_file_names() const noexcept { return embed_file_names_; }
    const std::vector<BsaEntry>& entries() const noexcept { return entries_; }

    // Extracts one member. v103/v104 compressed members use zlib; v105 uses
    // the LZ4 frame format. The routine is bounded-memory: zlib streams and
    // LZ4 blocks are decoded incrementally rather than buffering a whole file.
    void extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                 std::size_t buffer_size = 1u << 20,
                 const std::function<void(std::uint64_t)>& progress = {}) const;

private:
    std::uint32_t version_ = 0;
    std::uint32_t archive_flags_ = 0;
    std::uint32_t file_flags_ = 0;
    std::uint32_t folder_count_ = 0;
    bool compressed_by_default_ = false;
    bool embed_file_names_ = false;
    bool directory_names_present_ = true;
    bool file_names_present_ = true;
    std::vector<BsaEntry> entries_;
};

// Experimental native creation APIs. The 7-Zip BSA profile remains read-only
// until Windows host, real-file and game validation gates are complete.
struct BsaWriteOptions : GnrlWriteOptions {
    BsaWriteOptions() { version = 104; }
    std::optional<std::uint32_t> archive_flags;
    std::optional<std::uint32_t> file_flags;
    std::uint64_t max_archive_bytes = 2ull << 30;
};

class BsaWriter {
public:
    static GnrlWriteStats write(const std::vector<InputEntry>& entries, SequentialWriter& output,
                                const BsaWriteOptions& options = {});
};

struct Tes3Entry {
    std::string path;
    std::uint64_t hash = 0;
    std::uint64_t offset = 0;
    std::uint32_t size = 0;
};

class Tes3Archive {
public:
    static Tes3Archive open(RandomAccessReader& reader);
    const std::vector<Tes3Entry>& entries() const noexcept { return entries_; }
    void extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                 std::size_t buffer_size = 1u << 20,
                 const std::function<void(std::uint64_t)>& progress = {}) const;

private:
    std::vector<Tes3Entry> entries_;
};

struct Tes3WriteOptions {
    bool share = true;
    std::size_t io_buffer_size = 1u << 20;
    std::uint64_t max_archive_bytes = 2ull << 30;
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
class Tes3Writer {
public:
    static GnrlWriteStats write(const std::vector<InputEntry>& entries, SequentialWriter& output,
                                const Tes3WriteOptions& options = {});
};

} // namespace sevenbsa
