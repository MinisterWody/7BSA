#include "bsa_core.hpp"
#include "bsa_hash.hpp"
#include "zlib_extract.hpp"
#include "scratch_buffer.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <limits>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#include <zlib.h>

namespace sevenbsa {
namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

std::uint32_t read_u32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
           (std::uint32_t(p[3]) << 24);
}
std::uint64_t read_u64(const std::uint8_t* p) {
    std::uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) v |= std::uint64_t(p[i]) << (8 * i);
    return v;
}

// Seed-zero streaming XXH32, as specified by xxhash_spec.md. LZ4 frame
// checksums are not cryptographic hashes; no whole-file buffering is needed.
class Xxh32 {
    static constexpr std::uint32_t p1 = 0x9E3779B1u, p2 = 0x85EBCA77u, p3 = 0xC2B2AE3Du, p4 = 0x27D4EB2Fu,
                                   p5 = 0x165667B1u;
    std::array<std::uint32_t, 4> lanes_{p1 + p2, p2, 0, 0u - p1};
    std::array<std::uint8_t, 16> tail_{};
    std::size_t used_ = 0;
    std::uint64_t total_ = 0;
    void stripe(const std::uint8_t* p) {
        for (std::size_t i = 0; i < 4; ++i)
            lanes_[i] = std::rotl(lanes_[i] + read_u32(p + 4 * i) * p2, 13) * p1;
    }

public:
    void update(const std::uint8_t* p, std::size_t n) {
        if (!n) return;
        total_ += n;
        if (used_) {
            const auto take = std::min(n, tail_.size() - used_);
            std::memcpy(tail_.data() + used_, p, take);
            used_ += take;
            p += take;
            n -= take;
            if (used_ != tail_.size()) return;
            stripe(tail_.data());
            used_ = 0;
        }
        while (n >= 16) {
            stripe(p);
            p += 16;
            n -= 16;
        }
        if (n) std::memcpy(tail_.data(), p, n);
        used_ = n;
    }
    std::uint32_t digest() const {
        std::uint32_t h = total_ >= 16 ? std::rotl(lanes_[0], 1) + std::rotl(lanes_[1], 7) +
                                             std::rotl(lanes_[2], 12) + std::rotl(lanes_[3], 18)
                                       : p5;
        h += static_cast<std::uint32_t>(total_);
        std::size_t i = 0;
        for (; used_ - i >= 4; i += 4) h = std::rotl(h + read_u32(tail_.data() + i) * p3, 17) * p4;
        for (; i < used_; ++i) h = std::rotl(h + tail_[i] * p5, 11) * p1;
        h ^= h >> 15;
        h *= p2;
        h ^= h >> 13;
        h *= p3;
        h ^= h >> 16;
        return h;
    }
};

std::uint32_t xxh32(const std::uint8_t* p, std::size_t n) {
    Xxh32 h;
    h.update(p, n);
    return h.digest();
}

void checked_range(std::uint64_t offset, std::uint64_t length, std::optional<std::uint64_t> size,
                   const char* what) {
    if (length > std::numeric_limits<std::uint64_t>::max() - offset)
        fail(std::string(what) + " range overflows uint64");
    if (size && offset + length > *size) fail(std::string(what) + " lies beyond archive size");
}

std::string slash_to_backslash(std::string s) {
    for (char& c : s)
        if (c == '/') c = '\\';
    return s;
}

std::string ascii_lower(std::string s) {
    for (char& c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u >= 'A' && u <= 'Z') c = char(u + ('a' - 'A'));
    }
    return s;
}

std::string normalize_path(std::string s) {
    return ascii_lower(slash_to_backslash(std::move(s)));
}

std::string hash_label(const char* prefix, std::uint64_t hash, std::uint32_t ordinal) {
    static constexpr char hex[] = "0123456789abcdef";
    std::string h(16, '0');
    for (int i = 15; i >= 0; --i) {
        h[i] = hex[hash & 15u];
        hash >>= 4;
    }
    return std::string(prefix) + h + "_" + std::to_string(ordinal);
}

struct FolderRecord {
    std::uint64_t hash = 0;
    std::uint32_t count = 0;
    std::uint64_t offset = 0;
};

struct RawFileRecord {
    std::string folder;
    std::uint64_t folder_hash = 0;
    std::uint64_t file_hash = 0;
    std::uint32_t size = 0;
    std::uint32_t offset = 0;
    bool compression_toggle = false;
    bool unknown_size_flag = false;
};

// Recover only a bounded full embedded path whose lookup hashes and every
// available name-table component agree. Hashes are lookup keys, not proof
// of original identity; invalid/unmatched prefixes retain salvage labels.
std::optional<std::string> recover_embedded_path(std::string path, const RawFileRecord& raw,
                                                 bool folder_names, bool file_names,
                                                 const std::string& file_name) {
    if (!path.empty() && path.back() == '\0') path.pop_back();
    path = normalize_path(std::move(path));
    if (path.empty()) return std::nullopt;
    for (unsigned char c : path)
        if (c < 32 || c == 127 || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' ||
            c == '|')
            return std::nullopt;
    std::size_t start = 0;
    for (;;) {
        const auto end = path.find('\\', start);
        const auto component =
            std::string_view(path).substr(start, end == std::string::npos ? end : end - start);
        if (component.empty() || component.back() == '.' || component.back() == ' ') return std::nullopt;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    const auto sep = path.find_last_of('\\');
    const auto folder = sep == std::string::npos ? std::string{} : path.substr(0, sep);
    const auto name = sep == std::string::npos ? path : path.substr(sep + 1);
    if ((folder_names && folder != raw.folder) || (file_names && name != normalize_path(file_name)))
        return std::nullopt;
    const auto dot = name.find_last_of('.');
    const auto stem = std::string_view(name).substr(0, dot);
    const auto ext = dot == std::string::npos ? std::string_view{} : std::string_view(name).substr(dot);
    if (stem.empty() || detail::tes4_hash(folder) != raw.folder_hash ||
        detail::tes4_hash(stem, ext) != raw.file_hash)
        return std::nullopt;
    return path;
}

class BoundedCursor {
public:
    BoundedCursor(RandomAccessReader& reader, std::uint64_t offset, std::uint64_t length)
        : reader_(reader), pos_(offset), end_(offset + length) {
        if (end_ < offset) fail("bounded cursor range overflow");
    }

    std::uint64_t remaining() const noexcept { return end_ - pos_; }
    std::uint64_t position() const noexcept { return pos_; }

    void read_exact(void* dst, std::size_t bytes, const char* what) {
        if (bytes > remaining()) fail(std::string("truncated ") + what);
        if (bytes) reader_.read_at(pos_, dst, bytes);
        pos_ += bytes;
    }

    std::uint8_t u8(const char* what) {
        std::uint8_t b = 0;
        read_exact(&b, 1, what);
        return b;
    }
    std::uint32_t u32(const char* what) {
        std::array<std::uint8_t, 4> b{};
        read_exact(b.data(), b.size(), what);
        return read_u32(b.data());
    }
    std::uint64_t u64(const char* what) {
        std::array<std::uint8_t, 8> b{};
        read_exact(b.data(), b.size(), what);
        return read_u64(b.data());
    }

private:
    RandomAccessReader& reader_;
    std::uint64_t pos_ = 0;
    std::uint64_t end_ = 0;
};

void stream_stored(RandomAccessReader& reader, std::uint64_t offset, std::uint64_t size,
                   SequentialWriter& out, std::size_t buffer_size,
                   const std::function<void(std::uint64_t)>& progress) {
    if (buffer_size == 0) fail("invalid extraction buffer size");
    detail::ScratchBuffer<std::uint8_t> buf(
        static_cast<std::size_t>(std::min<std::uint64_t>(size, buffer_size)));
    std::uint64_t done = 0;
    while (done < size) {
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(size - done, buf.size()));
        reader.read_at(offset + done, buf.data(), take);
        out.write(buf.data(), take);
        done += take;
        if (progress) progress(done);
    }
    if (progress && size == 0) progress(0);
}

void inflate_zlib(RandomAccessReader& reader, std::uint64_t offset, std::uint64_t packed_size,
                  std::uint64_t unpacked_size, SequentialWriter& out, std::size_t buffer_size,
                  const std::function<void(std::uint64_t)>& progress, const std::string& path) {
    if (buffer_size == 0 || buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid extraction buffer size");
    if (detail::try_extract_libdeflate(reader, offset, packed_size, unpacked_size, out, buffer_size, progress,
                                       0, path))
        return;
    detail::ScratchBuffer<std::uint8_t> inbuf(buffer_size), outbuf(buffer_size);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) fail("zlib inflateInit failed");
    struct End {
        z_stream* z;
        ~End() { inflateEnd(z); }
    } end{&zs};

    std::uint64_t input_cursor = offset;
    std::uint64_t input_remaining = packed_size;
    std::uint64_t output_total = 0;
    bool ended = false;

    while (!ended) {
        if (zs.avail_in == 0 && input_remaining) {
            const auto take =
                static_cast<std::size_t>(std::min<std::uint64_t>(input_remaining, inbuf.size()));
            reader.read_at(input_cursor, inbuf.data(), take);
            input_cursor += take;
            input_remaining -= take;
            zs.next_in = inbuf.data();
            zs.avail_in = static_cast<uInt>(take);
        }
        zs.next_out = outbuf.data();
        zs.avail_out = static_cast<uInt>(outbuf.size());
        const int rc = inflate(&zs, Z_NO_FLUSH);
        if (rc == Z_STREAM_END)
            ended = true;
        else if (rc != Z_OK)
            fail("corrupt zlib stream in BSA member: " + path);

        const std::size_t produced = outbuf.size() - zs.avail_out;
        if (produced) {
            if (produced > unpacked_size - output_total)
                fail("BSA member expands beyond declared size: " + path);
            out.write(outbuf.data(), produced);
            output_total += produced;
            if (progress) progress(output_total);
        }
        if (!ended && zs.avail_in == 0 && input_remaining == 0 && produced == 0)
            fail("truncated zlib stream in BSA member: " + path);
    }

    if (output_total != unpacked_size) fail("BSA member decompressed size mismatch: " + path);
    if (input_remaining != 0 || zs.avail_in != 0) fail("BSA compressed member has trailing data: " + path);
    if (progress && output_total == 0) progress(0);
}

std::size_t lz4_block_max(std::uint8_t bd) {
    switch ((bd >> 4) & 0x07u) {
    case 4:
        return 64u * 1024u;
    case 5:
        return 256u * 1024u;
    case 6:
        return 1024u * 1024u;
    case 7:
        return 4u * 1024u * 1024u;
    default:
        fail("invalid LZ4 frame block-size code");
    }
}

void append_lz4_len(const std::vector<std::uint8_t>& src, std::size_t& ip, std::size_t& len,
                    const char* what) {
    while (true) {
        if (ip >= src.size()) fail(std::string("truncated LZ4 ") + what);
        const std::uint8_t b = src[ip++];
        if (len > std::numeric_limits<std::size_t>::max() - b) fail("LZ4 length overflow");
        len += b;
        if (b != 255) break;
    }
}

std::vector<std::uint8_t> decode_lz4_block(const std::vector<std::uint8_t>& src,
                                           const std::vector<std::uint8_t>& dictionary,
                                           std::size_t max_output) {
    std::vector<std::uint8_t> out;
    out.reserve(std::min<std::size_t>(max_output, 1u << 20));
    std::size_t ip = 0;
    while (ip < src.size()) {
        const std::uint8_t token = src[ip++];
        std::size_t literal_len = token >> 4;
        if (literal_len == 15) append_lz4_len(src, ip, literal_len, "literal length");
        if (literal_len > src.size() - ip) fail("truncated LZ4 literal run");
        if (literal_len > max_output - out.size()) fail("LZ4 block exceeds declared block size");
        out.insert(out.end(), src.begin() + static_cast<std::ptrdiff_t>(ip),
                   src.begin() + static_cast<std::ptrdiff_t>(ip + literal_len));
        ip += literal_len;
        if (ip == src.size()) break;
        if (src.size() - ip < 2) fail("truncated LZ4 match offset");
        const std::uint16_t offset = static_cast<std::uint16_t>(src[ip] | (std::uint16_t(src[ip + 1]) << 8));
        ip += 2;
        if (offset == 0) fail("invalid zero LZ4 match offset");

        std::size_t match_len = token & 0x0Fu;
        if (match_len == 15) append_lz4_len(src, ip, match_len, "match length");
        if (match_len > std::numeric_limits<std::size_t>::max() - 4) fail("LZ4 match length overflow");
        match_len += 4;
        if (match_len > max_output - out.size()) fail("LZ4 block exceeds declared block size");

        // Expand a verified match in bulk, preserving overlapping copies
        // and the original parser's accepted input grammar.
        const auto start = out.size();
        if (offset > dictionary.size() + start) fail("LZ4 match offset exceeds available history");
        out.resize(start + match_len);
        std::size_t written = 0;
        if (offset > start) {
            const auto from = dictionary.size() + start - offset;
            const auto n = std::min<std::size_t>(match_len, offset - start);
            std::memcpy(out.data() + start, dictionary.data() + from, n);
            written = n;
        }
        if (written < match_len) {
            const auto n = std::min<std::size_t>(match_len - written, offset - written);
            std::memcpy(out.data() + start + written, out.data() + start + written - offset, n);
            written += n;
        }
        while (written < match_len) {
            const auto n = std::min(written, match_len - written);
            std::memcpy(out.data() + start + written, out.data() + start, n);
            written += n;
        }
    }
    return out;
}

void update_dictionary(std::vector<std::uint8_t>& dict, const std::vector<std::uint8_t>& block) {
    constexpr std::size_t kWindow = 64u * 1024u;
    if (block.size() >= kWindow) {
        dict.assign(block.end() - static_cast<std::ptrdiff_t>(kWindow), block.end());
        return;
    }
    const std::size_t keep_old = std::min<std::size_t>(dict.size(), kWindow - block.size());
    std::vector<std::uint8_t> next;
    next.reserve(keep_old + block.size());
    if (keep_old) next.insert(next.end(), dict.end() - static_cast<std::ptrdiff_t>(keep_old), dict.end());
    next.insert(next.end(), block.begin(), block.end());
    dict.swap(next);
}

void inflate_lz4_frame(RandomAccessReader& reader, std::uint64_t offset, std::uint64_t packed_size,
                       std::uint64_t unpacked_size, SequentialWriter& out,
                       const std::function<void(std::uint64_t)>& progress, const std::string& path) {
    BoundedCursor cur(reader, offset, packed_size);
    if (cur.u32("LZ4 frame magic") != 0x184D2204u) fail("invalid LZ4 frame magic in BSA member: " + path);

    const std::uint8_t flg = cur.u8("LZ4 frame FLG");
    const std::uint8_t bd = cur.u8("LZ4 frame BD");
    if ((flg >> 6) != 0x01u) fail("unsupported LZ4 frame version in BSA member: " + path);
    if ((flg & 0x02u) != 0) fail("reserved LZ4 frame flag set in BSA member: " + path);
    if ((bd & 0x8Fu) != 0) fail("reserved LZ4 BD bits set in BSA member: " + path);

    const bool independent_blocks = (flg & 0x20u) != 0;
    const bool block_checksum = (flg & 0x10u) != 0;
    const bool content_size_present = (flg & 0x08u) != 0;
    const bool content_checksum = (flg & 0x04u) != 0;
    const bool dict_id_present = (flg & 0x01u) != 0;
    const std::size_t max_block = lz4_block_max(bd);

    std::array<std::uint8_t, 14> descriptor{flg, bd};
    std::size_t descriptor_len = 2;
    if (content_size_present) {
        cur.read_exact(descriptor.data() + descriptor_len, 8, "LZ4 frame content size");
        const std::uint64_t content_size = read_u64(descriptor.data() + descriptor_len);
        descriptor_len += 8;
        if (content_size != unpacked_size)
            fail("LZ4 frame content size disagrees with BSA declared size: " + path);
    }
    if (dict_id_present) fail("external LZ4 dictionaries are unsupported in BSA: " + path);
    if (cur.u8("LZ4 frame header checksum") != ((xxh32(descriptor.data(), descriptor_len) >> 8) & 0xFFu))
        fail("LZ4 header checksum mismatch in BSA member: " + path);
    Xxh32 content_hash;

    std::vector<std::uint8_t> dictionary;
    dictionary.reserve(64u * 1024u);
    std::uint64_t total = 0;
    while (true) {
        const std::uint32_t block_word = cur.u32("LZ4 block size");
        if (block_word == 0) break;
        const bool raw = (block_word & 0x80000000u) != 0;
        const std::uint32_t block_len = block_word & 0x7FFFFFFFu;
        if ((!raw && block_len == 0) || block_len > max_block)
            fail("invalid LZ4 block length in BSA member: " + path);
        std::vector<std::uint8_t> block(block_len);
        cur.read_exact(block.data(), block.size(), "LZ4 block payload");
        if (block_checksum && cur.u32("LZ4 block checksum") != xxh32(block.data(), block.size()))
            fail("LZ4 block checksum mismatch in BSA member: " + path);

        std::vector<std::uint8_t> decoded;
        if (raw)
            decoded = std::move(block);
        else
            decoded = decode_lz4_block(block, independent_blocks ? std::vector<std::uint8_t>{} : dictionary,
                                       max_block);

        if (decoded.size() > unpacked_size - total)
            fail("LZ4 BSA member expands beyond declared size: " + path);
        if (content_checksum) content_hash.update(decoded.data(), decoded.size());
        if (!decoded.empty()) out.write(decoded.data(), decoded.size());
        total += decoded.size();
        if (progress) progress(total);

        if (!independent_blocks) update_dictionary(dictionary, decoded);
    }
    if (content_checksum && cur.u32("LZ4 content checksum") != content_hash.digest())
        fail("LZ4 content checksum mismatch in BSA member: " + path);
    if (cur.remaining() != 0) fail("LZ4 frame has trailing data in BSA member: " + path);
    if (total != unpacked_size) fail("LZ4 BSA member decompressed size mismatch: " + path);
    if (progress && total == 0) progress(0);
}

} // namespace

BsaArchive BsaArchive::open(RandomAccessReader& reader) {
    std::array<std::uint8_t, 36> header{};
    checked_range(0, header.size(), reader.size(), "BSA header");
    reader.read_at(0, header.data(), header.size());
    if (std::memcmp(header.data(), "BSA\0", 4) != 0) fail("not a BSA archive");

    const std::uint32_t version = read_u32(header.data() + 4);
    if (version != 103 && version != 104 && version != 105)
        fail("unsupported TES4-family BSA version: " + std::to_string(version));

    const std::uint64_t folder_table_offset = read_u32(header.data() + 8);
    const std::uint32_t archive_flags = read_u32(header.data() + 12);
    const std::uint32_t folder_count = read_u32(header.data() + 16);
    const std::uint32_t file_count = read_u32(header.data() + 20);
    const std::uint32_t total_folder_name_length = read_u32(header.data() + 24);
    const std::uint32_t total_file_name_length = read_u32(header.data() + 28);
    const std::uint32_t file_flags = read_u32(header.data() + 32);

    if (folder_count > 10'000'000u || file_count > 10'000'000u) fail("unreasonable BSA folder/file count");
    // BSArch reads physically present name tables even when the corresponding
    // flags are stale. Require actual complete tables, not merely flag bits.
    // A genuinely omitted table must have zero declared length and its
    // presence flag clear. Nonzero tables must still be complete.
    const bool folder_names = folder_count == 0 || total_folder_name_length != 0;
    const bool file_names = file_count == 0 || total_file_name_length != 0;
    if ((folder_names && total_folder_name_length < folder_count) ||
        (!folder_names && (archive_flags & 1u)) ||
        (file_names && std::uint64_t(total_file_name_length) < 2ull * file_count) ||
        (!file_names && (archive_flags & 2u)))
        fail("BSA inconsistent or incomplete name tables");
    if (folder_table_offset < 36) fail("BSA folder table overlaps header");

    const std::uint64_t folder_record_size = version == 105 ? 24u : 16u;
    const std::uint64_t folder_table_bytes = std::uint64_t(folder_count) * folder_record_size;
    checked_range(folder_table_offset, folder_table_bytes, reader.size(), "BSA folder record table");

    std::vector<FolderRecord> folders;
    folders.reserve(folder_count);
    std::uint64_t total_files_from_folders = 0;
    std::array<std::uint8_t, 24> fbuf{};
    for (std::uint32_t i = 0; i < folder_count; ++i) {
        const std::uint64_t off = folder_table_offset + std::uint64_t(i) * folder_record_size;
        reader.read_at(off, fbuf.data(), static_cast<std::size_t>(folder_record_size));
        FolderRecord f;
        f.hash = read_u64(fbuf.data());
        f.count = read_u32(fbuf.data() + 8);
        f.offset = version == 105 ? read_u64(fbuf.data() + 16) : read_u32(fbuf.data() + 12);
        if (f.count > 10'000'000u) fail("unreasonable BSA per-folder file count");
        total_files_from_folders += f.count;
        if (total_files_from_folders > 10'000'000u) fail("unreasonable BSA aggregate file count");
        folders.push_back(f);
    }
    if (total_files_from_folders != file_count)
        fail("BSA folder record counts disagree with header file count");

    std::uint64_t cursor = folder_table_offset + folder_table_bytes;
    std::uint64_t folder_names_seen = 0;
    // Bound the complete minimum metadata footprint before count-based allocation.
    checked_range(cursor,
                  (folder_names ? std::uint64_t(folder_count) : 0ull) + total_folder_name_length +
                      std::uint64_t(file_count) * 16 + total_file_name_length,
                  reader.size(), "BSA minimum metadata");
    std::vector<RawFileRecord> raw_files;
    raw_files.reserve(file_count);

    // Accept either canonical (filename-table-biased) offsets or consistently
    // unbiased physical block offsets. Never seek using these untrusted values;
    // validate them against the bounded sequential layout instead. Mixed or
    // arbitrary offsets remain errors, unlike BSArch's permissive reader.
    bool biased_offsets = true;
    bool physical_offsets = true;
    for (std::uint32_t fi = 0; fi < folder_count; ++fi) {
        const auto& folder = folders[fi];
        biased_offsets = biased_offsets && folder.offset == cursor + total_file_name_length;
        physical_offsets = physical_offsets && folder.offset == cursor;
        if (!biased_offsets && !physical_offsets)
            fail("BSA folder record offset disagrees with sequential folder layout");

        std::string folder_name;
        if (folder_names) {
            checked_range(cursor, 1, reader.size(), "BSA folder name length");
            std::uint8_t name_len = 0;
            reader.read_at(cursor, &name_len, 1);
            ++cursor;
            if (name_len == 0) fail("BSA folder name has zero length");
            checked_range(cursor, name_len, reader.size(), "BSA folder name");
            folder_name.assign(name_len, '\0');
            reader.read_at(cursor, folder_name.data(), name_len);
            cursor += name_len;
            folder_names_seen += name_len;
            if (folder_name.back() != '\0') fail("BSA folder name is not NUL terminated");
            folder_name.pop_back();
            if (folder_name.find('\0') != std::string::npos) fail("BSA folder name contains embedded NUL");
            folder_name = normalize_path(std::move(folder_name));
        } else {
            folder_name = hash_label("__bsa_folder_", folder.hash, fi);
        }

        const std::uint64_t records_bytes = std::uint64_t(folder.count) * 16u;
        checked_range(cursor, records_bytes, reader.size(), "BSA file record block");
        std::array<std::uint8_t, 16> rbuf{};
        for (std::uint32_t j = 0; j < folder.count; ++j) {
            reader.read_at(cursor, rbuf.data(), rbuf.size());
            cursor += rbuf.size();
            const std::uint32_t raw_size = read_u32(rbuf.data() + 8);
            RawFileRecord r;
            r.folder = folder_name;
            r.folder_hash = folder.hash;
            r.file_hash = read_u64(rbuf.data());
            r.size = raw_size & 0x3FFFFFFFu;
            r.offset = read_u32(rbuf.data() + 12);
            r.compression_toggle = (raw_size & 0x40000000u) != 0;
            r.unknown_size_flag = (raw_size & 0x80000000u) != 0;
            raw_files.push_back(std::move(r));
        }
    }

    if (folder_names_seen != total_folder_name_length)
        fail("BSA total folder-name length disagrees with parsed folder names");

    const std::uint64_t name_table_start = cursor;
    checked_range(name_table_start, total_file_name_length, reader.size(), "BSA file name table");
    const std::uint64_t name_table_end = name_table_start + total_file_name_length;

    BsaArchive arc;
    arc.version_ = version;
    arc.archive_flags_ = archive_flags;
    arc.file_flags_ = file_flags;
    arc.folder_count_ = folder_count;
    arc.directory_names_present_ = folder_names;
    arc.file_names_present_ = file_names;
    arc.compressed_by_default_ = (archive_flags & 0x4u) != 0;
    // In v103 bit 0x100 is not the embedded-file-name flag. Treat it as such
    // only for v104/v105.
    arc.embed_file_names_ = version >= 104 && (archive_flags & 0x100u) != 0;
    arc.entries_.reserve(file_count);

    for (std::uint32_t i = 0; i < file_count; ++i) {
        const auto& raw = raw_files[i];
        std::string file_name;
        if (file_names) {
            bool terminated = false;
            while (cursor < name_table_end) {
                std::uint8_t b = 0;
                reader.read_at(cursor++, &b, 1);
                if (b == 0) {
                    terminated = true;
                    break;
                }
                file_name.push_back(static_cast<char>(b));
            }
            if (!terminated) fail("truncated BSA file name table");
            if (file_name.empty()) fail("BSA file name is empty");
            if (file_name.find('\0') != std::string::npos) fail("BSA file name contains embedded NUL");
        } else {
            file_name = hash_label("__bsa_file_", raw.file_hash, i);
        }
        BsaEntry e;
        e.path = normalize_path(raw.folder.empty() ? file_name : raw.folder + "\\" + file_name);
        e.synthetic_path = !folder_names || !file_names;
        e.folder_hash = raw.folder_hash;
        e.file_hash = raw.file_hash;
        e.offset = raw.offset;
        e.stored_size = raw.size;
        e.compression_toggle = raw.compression_toggle;
        e.unknown_size_flag = raw.unknown_size_flag;
        e.compressed = arc.compressed_by_default_ != e.compression_toggle;
        checked_range(e.offset, e.stored_size, reader.size(), "BSA member payload");
        if (e.stored_size && e.offset < name_table_end)
            fail("BSA member overlaps archive metadata: " + e.path);

        // 7-Zip needs the logical size while listing an archive. Resolve it
        // cheaply at open time: raw members derive it from their record size;
        // compressed members store a u32 decoded-size word immediately before
        // the zlib/LZ4 stream. Embedded-name prefixes are part of stored_size.
        std::uint64_t body_pos = e.offset;
        std::uint64_t body_size = e.stored_size;
        if (arc.embed_file_names_) {
            if (body_size < 1) fail("BSA embedded-name member is too short: " + e.path);
            std::uint8_t len = 0;
            reader.read_at(body_pos, &len, 1);
            const std::uint64_t prefix = 1u + len;
            if (prefix > body_size) fail("BSA embedded name exceeds member size: " + e.path);
            checked_range(body_pos, prefix, reader.size(), "BSA embedded file name");
            if ((!folder_names || !file_names) && len) {
                std::string embedded(len, '\0');
                reader.read_at(body_pos + 1, embedded.data(), len);
                if (auto recovered = recover_embedded_path(std::move(embedded), raw, folder_names, file_names,
                                                           file_name)) {
                    e.path = std::move(*recovered);
                    e.embedded_name_recovered = true;
                    e.synthetic_path = false;
                }
            }
            body_pos += prefix;
            body_size -= prefix;
        }
        if (e.compressed) {
            if (body_size < 4) fail("compressed BSA member is too short for original-size header: " + e.path);
            std::array<std::uint8_t, 4> usize_buf{};
            reader.read_at(body_pos, usize_buf.data(), usize_buf.size());
            e.unpacked_size = read_u32(usize_buf.data());
        } else {
            if (body_size > std::numeric_limits<std::uint32_t>::max())
                fail("BSA raw member size exceeds uint32");
            e.unpacked_size = static_cast<std::uint32_t>(body_size);
        }
        arc.entries_.push_back(std::move(e));
    }
    if (cursor != name_table_end) fail("BSA file name table has trailing bytes");
    return arc;
}

void BsaArchive::extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                         std::size_t buffer_size, const std::function<void(std::uint64_t)>& progress) const {
    if (index >= entries_.size()) fail("BSA member index out of range");
    if (buffer_size == 0) fail("invalid extraction buffer size");
    const auto& e = entries_[index];

    std::uint64_t pos = e.offset;
    std::uint64_t body_size = e.stored_size;
    if (embed_file_names_) {
        if (body_size < 1) fail("BSA embedded-name member is too short: " + e.path);
        std::uint8_t len = 0;
        reader.read_at(pos, &len, 1);
        const std::uint64_t prefix = 1u + len;
        if (prefix > body_size) fail("BSA embedded name exceeds member size: " + e.path);
        checked_range(pos, prefix, reader.size(), "BSA embedded file name");
        pos += prefix;
        body_size -= prefix;
    }

    if (!e.compressed) {
        if (body_size != e.unpacked_size) fail("BSA raw member size changed after open: " + e.path);
        stream_stored(reader, pos, body_size, out, buffer_size, progress);
        return;
    }

    if (body_size < 4) fail("compressed BSA member is too short for original-size header: " + e.path);
    std::array<std::uint8_t, 4> usize_buf{};
    reader.read_at(pos, usize_buf.data(), usize_buf.size());
    const std::uint64_t unpacked_size = read_u32(usize_buf.data());
    if (unpacked_size != e.unpacked_size)
        fail("BSA member decoded-size header changed after open: " + e.path);
    pos += 4;
    body_size -= 4;

    if (body_size == 0) {
        if (unpacked_size != 0) fail("compressed BSA member has no compressed stream: " + e.path);
        if (progress) progress(0);
        return;
    }

    if (version_ >= 105)
        inflate_lz4_frame(reader, pos, body_size, unpacked_size, out, progress, e.path);
    else
        inflate_zlib(reader, pos, body_size, unpacked_size, out, buffer_size, progress, e.path);
}

Tes3Archive Tes3Archive::open(RandomAccessReader& reader) {
    std::array<std::uint8_t, 12> h{};
    reader.read_at(0, h.data(), h.size());
    if (read_u32(h.data()) != 0x100u) fail("not a TES3 BSA");
    const std::uint64_t count = read_u32(h.data() + 8);
    if (count > 10'000'000u) fail("unreasonable TES3 member count");
    const std::uint64_t hash_start = 12ull + read_u32(h.data() + 4);
    const std::uint64_t name_start = 12ull + 12ull * count;
    if (hash_start < name_start) fail("TES3 name table overlaps records");
    const std::uint64_t data_start = hash_start + 8ull * count;
    checked_range(0, data_start, reader.size(), "TES3 metadata");
    Tes3Archive arc;
    arc.entries_.reserve(static_cast<std::size_t>(count));
    for (std::uint64_t i = 0; i < count; ++i) {
        std::array<std::uint8_t, 8> rec{};
        reader.read_at(12 + 8 * i, rec.data(), 8);
        Tes3Entry e;
        e.size = read_u32(rec.data());
        e.offset = data_start + read_u32(rec.data() + 4);
        checked_range(e.offset, e.size, reader.size(), "TES3 member");
        reader.read_at(hash_start + 8 * i, rec.data(), 8);
        e.hash = read_u64(rec.data());
        reader.read_at(12 + 8 * count + 4 * i, rec.data(), 4);
        const auto npos = name_start + read_u32(rec.data());
        if (npos >= hash_start) fail("TES3 name offset outside table");
        BoundedCursor c(reader, npos, hash_start - npos);
        bool terminated = false;
        while (c.remaining() && e.path.size() < 65535) {
            const auto v = c.u8("TES3 name");
            if (!v) {
                terminated = true;
                break;
            }
            e.path.push_back(static_cast<char>(v));
        }
        if (!terminated || e.path.empty()) fail("invalid TES3 name");
        e.path = normalize_path(std::move(e.path));
        arc.entries_.push_back(std::move(e));
    }
    return arc;
}

void Tes3Archive::extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                          std::size_t buffer_size, const std::function<void(std::uint64_t)>& progress) const {
    if (index >= entries_.size()) fail("TES3 member index out of range");
    const auto& e = entries_[index];
    stream_stored(reader, e.offset, e.size, out, buffer_size, progress);
}

} // namespace sevenbsa
