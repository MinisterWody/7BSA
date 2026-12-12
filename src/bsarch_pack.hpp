#pragma once
// BSArch-identical packing.
//
// pack() writes the archive BSArch v1.1 writes for the same files and switches, byte for byte, when
// BSArch runs single-threaded (-mt:no). BSArch's default multi-threaded mode stores the same
// records and the same compressed data, but places the data in whatever order its threads finish,
// so its output differs from run to run; -mt:no is its only reproducible output. pack() itself
// compresses on several threads and still produces that one reproducible result.
//
// The order of `sources` is BSArch's input order: the order in which BSArch reads the files from a
// folder. folder_walk_order() gives that order for a set of archive paths.
//
// Codecs are the unmodified library versions BSArch links: libdeflate 1.24 (level 12, files up to
// 8 MiB), zlib 1.3.1 (level 9, larger files), LZ4 1.10.0 (HC level 12, LZ4 frames for Skyrim SE).

#include "ba2_core.hpp" // SequentialWriter

#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace sevenbsa::bsarch {

// BSArch's archive types (its -tes3 ... -sf1dds switches; -fo3, -fnv and -tes5 are all FO3).
enum class ArchiveType { TES3, TES4, FO3, SSE, FO4, FO4DDS, SF, SFDDS };
// BSArch's -z:<type>; Default is the first codec BSArch lists for the archive type.
enum class Codec { Default, Zlib, LZ4, LZ4F };

// The data an existing archive stores for one file, in the archive's own form: one block per file,
// or one per chunk of a DX10 texture.
struct StoredData {
    struct Block {
        bool compressed = false;                  // `bytes` is a compressed stream (else the raw file data)
        std::uint32_t usize = 0;                  // uncompressed size
        std::uint16_t start_mip = 0, end_mip = 0; // DX10 chunks
        std::vector<std::uint8_t> bytes;          // BSA: without the embedded name and size prefix
    };
    std::vector<Block> blocks;
    Codec codec = Codec::Default;   // what the archive's reader decodes the compressed blocks with
    std::uint64_t size = 0;         // size of the whole file when unpacked
    std::vector<std::uint8_t> head; // DX10: the DDS header the unpacked file starts with
};

struct PackSource {
    // Asset path as BSArch stores it: single-byte (ASCII or ANSI code page) characters, the original
    // letter case, '\' or '/' between folders (both are accepted; '\' is stored).
    std::string name;
    std::uint64_t size = 0; // expected size, for progress only
    // Returns the complete file. Called at most once per source, on the thread that called pack().
    std::function<std::vector<std::uint8_t>()> load;
    // Optional, for files taken from an existing archive: fills in the data that archive stores for
    // the file and returns true. pack() then keeps those bytes instead of compressing the file again,
    // but only if they are exactly the blocks BSArch would store (the same chunks, compressed exactly
    // where BSArch compresses, with the codec pack() writes) and every compressed block decodes to its
    // full size (zlib also checks its Adler-32). Otherwise, or when this returns false or throws,
    // pack() calls load(). Called on the thread that called pack(), before load().
    std::function<bool(StoredData&)> stored;
};

// An output pack() can seek in. Positions count from the start of the archive.
class SeekableWriter : public SequentialWriter {
public:
    virtual void seek(std::uint64_t position) = 0;
};

struct PackOptions {
    ArchiveType type = ArchiveType::FO4;
    bool compress = false;           // BSArch -z
    Codec codec = Codec::Default;    // BSArch -z:<type>
    bool share = true;               // BSArch -share:yes (its default)
    std::uint32_t archive_flags = 0; // BSArch -af (0 = detect from the file list, as BSArch does)
    std::uint32_t file_flags = 0;    // BSArch -ff (0 = detect)
    // BA2 header version. 0 = what BSArch writes (FO4: 1; Starfield: 3 with LZ4, else 2). For FO4
    // archives 7 or 8 keeps a next-gen archive's version number, the only byte BSArch cannot write.
    std::uint32_t ba2_version = 0;
    // Add to Archive compression level, when `compress` is set. 5: BSArch's own archive. 1-4: the same
    // archive layout with faster encoders of the same codec (libdeflate 1/4/7/10; LZ4 fast/HC 2/4/9),
    // for zlib each block the smallest of the encoders up to that level, so never bigger than the level
    // below. 6-9: each compressed block is the smallest of BSArch's block and other encodings of the same
    // codec (more of them for higher levels; each one is decoded and checked before it is kept), so the
    // archive is never bigger than at level 5 or at the level below. At every level files are compressed
    // exactly where BSArch compresses them.
    int level = 5;
    // Speed only: the output is the same for any thread count and memory budget.
    std::size_t threads = 1;
    std::uint64_t memory_budget = 512ull << 20;
    // With a SeekableWriter, BA2 data goes straight into the archive and the header is filled in at
    // the end. false (tests) or a plain SequentialWriter: the data waits in a spool first, as it must
    // for BSA and Morrowind archives (BSArch writes their data in reverse load order).
    bool direct_write = true;
    std::uint64_t spool_memory = 64ull << 20;    // spool bytes kept in memory; the rest goes to a temp file
    std::function<void(std::uint64_t)> progress; // total size of the sources loaded so far
    std::function<void(std::size_t)> loaded;     // index of a source that has just been loaded
};

struct PackResult {
    std::uint64_t archive_size = 0;
    std::size_t files = 0;
    std::size_t shared_blocks = 0; // data blocks reused through -share
    std::size_t copied_files = 0;  // files whose stored data was kept (PackSource::stored)
};

// Throws std::runtime_error with BSArch's own message where BSArch would refuse the input. Inputs
// BSArch would turn into a broken archive are refused as well instead of being written: a BSA over
// the 2 GB limit (BSArch splits those into several archives), and name-hash collisions.
PackResult pack(const std::vector<PackSource>& sources, SequentialWriter& out, const PackOptions& options);

// The order in which BSArch reads a folder on NTFS (and under Wine): depth first, each folder's
// entries sorted by upper-cased name, files and subfolders interleaved by name. `paths` are UTF-8
// with '\' or '/' separators; the result lists indices into `paths`.
std::vector<std::size_t> folder_walk_order(const std::vector<std::string>& paths);

// BSArch's archive type for a game switch name ("tes3", "tes4", "fo3", "fnv", "tes5", "sse",
// "fo4", "fo4dds", "sf1", "sf1dds"). Throws for anything else.
ArchiveType parse_archive_type(const std::string& name);
Codec parse_codec(const std::string& name); // "", "zlib", "lz4", "lz4f"

} // namespace sevenbsa::bsarch
