#include "ba2_core.hpp"
#include "bsa_hash.hpp"
#include "bsa_core.hpp"
#include "zlib_extract.hpp"
#include "scratch_buffer.hpp"
#include "lz4_ratio.hpp"
#include "lz4_stream_extract.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <set>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <tuple>
#include <stdexcept>
#include <string_view>
#include <utility>
#include <future>
#include <deque>
#include <mutex>
#include <condition_variable>
#include <thread>
#include <chrono>
#include <atomic>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#include <zlib.h>
#ifdef SEVENBSA_HAVE_LIBDEFLATE
#include <libdeflate.h>
#ifdef SEVENBSA_STATIC_LIBDEFLATE
extern "C" int sevenbsa_libdeflate_set_near_optimal_level(libdeflate_compressor*, int);
extern "C" int sevenbsa_libdeflate_begin_trace(libdeflate_compressor*, const void*, std::size_t, void*,
                                               std::size_t);
extern "C" unsigned sevenbsa_libdeflate_end_trace(libdeflate_compressor*);
extern "C" int sevenbsa_libdeflate_trace_equivalent(const libdeflate_compressor*);
extern "C" std::size_t sevenbsa_libdeflate_fragment(libdeflate_compressor*, const void*, std::size_t, void*,
                                                    std::size_t, int);
extern "C" std::size_t sevenbsa_libdeflate_fragment_linked(libdeflate_compressor*, const void*, std::size_t,
                                                           std::size_t, void*, std::size_t, int);
#endif
#endif
#ifdef SEVENBSA_HAVE_LZ4
#include <lz4.h>
#ifdef SEVENBSA_STATIC_LZ4
#define LZ4_HC_STATIC_LINKING_ONLY
#endif
#include <lz4hc.h>
#include <lz4frame.h>
#endif

namespace sevenbsa {
namespace {

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

std::uint32_t payload_crc(std::uint32_t crc, const void* bytes, std::size_t len) {
#ifdef SEVENBSA_HAVE_LIBDEFLATE
    return libdeflate_crc32(crc, bytes, len);
#else
    return static_cast<std::uint32_t>(crc32(crc, static_cast<const Bytef*>(bytes), static_cast<uInt>(len)));
#endif
}

std::uint16_t read_u16(const std::uint8_t* p) {
    return static_cast<std::uint16_t>(p[0] | (std::uint16_t(p[1]) << 8));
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

// Coalesce small writes. Explicit finish on success; no destructor I/O.
class BufferedArchiveWriter final : public SequentialWriter {
    SequentialWriter& dest_;
    static constexpr std::size_t capacity = 64u << 10;
    detail::ScratchBuffer<std::uint8_t> buf_{capacity};
    std::size_t used_ = 0;

public:
    explicit BufferedArchiveWriter(SequentialWriter& dest) : dest_(dest) {}
    void finish() {
        if (used_) {
            dest_.write(buf_.data(), used_);
            used_ = 0;
        }
    }
    void write(const void* data, std::size_t size) override {
        if (!size) return;
        if (size >= capacity) {
            finish();
            dest_.write(data, size);
            return;
        }
        if (size > capacity - used_) finish();
        std::memcpy(buf_.data() + used_, data, size);
        used_ += size;
    }
};
void write_u16(SequentialWriter& w, std::uint16_t v) {
    const std::uint8_t b[2] = {std::uint8_t(v), std::uint8_t(v >> 8)};
    w.write(b, sizeof(b));
}
void write_u32(SequentialWriter& w, std::uint32_t v) {
    const std::uint8_t b[4] = {std::uint8_t(v), std::uint8_t(v >> 8), std::uint8_t(v >> 16),
                               std::uint8_t(v >> 24)};
    w.write(b, sizeof(b));
}
void write_u64(SequentialWriter& w, std::uint64_t v) {
    std::uint8_t b[8];
    for (unsigned i = 0; i < 8; ++i) b[i] = std::uint8_t(v >> (8 * i));
    w.write(b, sizeof(b));
}

void checked_range(std::uint64_t offset, std::uint64_t length, std::optional<std::uint64_t> size,
                   const char* what) {
    if (length > std::numeric_limits<std::uint64_t>::max() - offset)
        fail(std::string(what) + " range overflows uint64");
    if (size && offset + length > *size) fail(std::string(what) + " lies beyond archive size");
}

void check_ba2_payload_metadata(std::uint64_t offset, std::uint64_t length, std::uint64_t records_end,
                                std::uint64_t names_start, std::uint64_t names_end) {
    // Payload ranges were already checked for overflow and file bounds.
    if (!length) return;
    if (offset < records_end ||
        (names_start < names_end && offset < names_end && names_start < offset + length))
        fail("BA2 payload overlaps archive metadata");
}

std::string ascii_lower(std::string s) {
    for (char& c : s) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (u >= 'A' && u <= 'Z') c = char(u + ('a' - 'A'));
    }
    return s;
}

std::string slash_to_backslash(std::string s) {
    for (char& c : s)
        if (c == '/') c = '\\';
    return s;
}

std::string slash_to_forward(std::string s) {
    for (char& c : s)
        if (c == '\\') c = '/';
    return s;
}

struct NameParts {
    std::string directory;
    std::string stem;
    std::string extension;
};

NameParts split_name(const std::string& path) {
    std::string normalized = slash_to_backslash(path);
    const auto slash = normalized.find_last_of('\\');
    const std::string directory = slash == std::string::npos ? std::string{} : normalized.substr(0, slash);
    const std::string filename = slash == std::string::npos ? normalized : normalized.substr(slash + 1);
    if (filename.empty()) fail("archive member has an empty file name: " + path);
    const auto dot = filename.find_last_of('.');
    NameParts p;
    p.directory = directory;
    if (dot == std::string::npos) {
        p.stem = filename;
    } else {
        p.stem = filename.substr(0, dot);
        p.extension = filename.substr(dot + 1);
    }
    return p;
}

class TempSpool {
public:
    explicit TempSpool(std::size_t memory_limit = 1u << 20) : memory_limit_(memory_limit) {
        if (!memory_limit_) open_file();
    }

private:
    void open_file() {
#ifdef _WIN32
        // The CRT tmpfile implementation is not our synchronization boundary:
        // use an exclusive CREATE_NEW handle, with deletion on last close.
        // This is safe across parallel workers and independent host processes.
        std::wstring dir(32768, L'\0');
        auto n = GetTempPathW(static_cast<DWORD>(dir.size()), dir.data());
        if (!n || n >= dir.size()) fail("unable to resolve Windows temporary directory");
        dir.resize(n);
        static std::atomic<std::uint64_t> next{0};
        for (unsigned tries = 0; tries < 128; ++tries) {
            auto path = dir + L"7BSA-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                        std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(next.fetch_add(1)) +
                        L".tmp";
            handle_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (handle_ != INVALID_HANDLE_VALUE) return;
            const auto err = GetLastError();
            if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS)
                fail("unable to create exclusive Windows temporary spool (error " + std::to_string(err) +
                     ")");
        }
        fail("unable to allocate a unique Windows temporary spool");
#else
        file_ = std::tmpfile();
        if (!file_) fail("unable to create anonymous temporary spool");
#endif
    }

public:
    ~TempSpool() {
#ifdef _WIN32
        if (handle_ != INVALID_HANDLE_VALUE) CloseHandle(handle_);
#else
        if (file_) std::fclose(file_);
#endif
    }
    TempSpool(const TempSpool&) = delete;
    TempSpool& operator=(const TempSpool&) = delete;

    std::uint64_t tell() const { return memory_limit_ ? memory_pos_ : file_pos_; }
    const std::uint8_t* memory_view(std::uint64_t pos, std::uint64_t size) const {
        if (!memory_limit_) return nullptr;
        if (pos > memory_.size() || size > memory_.size() - pos)
            fail("temporary memory spool range outside data");
        return size ? memory_.data() + static_cast<std::size_t>(pos) : nullptr;
    }
    void seek(std::uint64_t pos) {
        if (memory_limit_) {
            if (pos > memory_.size()) fail("temporary memory spool seek outside data");
            memory_pos_ = static_cast<std::size_t>(pos);
            return;
        }
#ifdef _WIN32
        if (pos > std::uint64_t(std::numeric_limits<std::int64_t>::max()))
            fail("temporary spool offset exceeds int64");
        LARGE_INTEGER off{};
        off.QuadPart = static_cast<std::int64_t>(pos);
        if (!SetFilePointerEx(handle_, off, nullptr, FILE_BEGIN)) fail("temporary spool seek failed");
#else
        if (pos > std::uint64_t(std::numeric_limits<off_t>::max()) ||
            fseeko(file_, static_cast<off_t>(pos), SEEK_SET) != 0)
            fail("temporary spool seek failed");
#endif
        file_pos_ = pos;
    }
    void write(const void* data, std::size_t bytes) {
        if (!bytes) return;
        if (memory_limit_) {
            if (bytes <= memory_limit_ - memory_pos_) {
                const auto end = memory_pos_ + bytes;
                if (end > memory_.size()) memory_.resize(end);
                std::memcpy(memory_.data() + memory_pos_, data, bytes);
                memory_pos_ = end;
                return;
            }
            // Spill once, preserving already-written bytes and cursor.
            open_file();
            memory_limit_ = 0;
            write(memory_.data(), memory_.size());
            seek(memory_pos_);
            std::vector<std::uint8_t>().swap(memory_);
        }
#ifdef _WIN32
        const auto* p = static_cast<const std::uint8_t*>(data);
        const auto total = bytes;
        while (bytes) {
            auto n = static_cast<DWORD>(std::min<std::size_t>(bytes, 1u << 30));
            DWORD done = 0;
            if (!WriteFile(handle_, p, n, &done, nullptr) || !done || done > n)
                fail("temporary spool write failed");
            p += done;
            bytes -= done;
        }
        file_pos_ += total;
#else
        if (bytes && std::fwrite(data, 1, bytes, file_) != bytes) fail("temporary spool write failed");
        file_pos_ += bytes;
#endif
    }
    std::size_t read(void* data, std::size_t bytes) {
        if (memory_limit_) {
            const auto n = std::min(bytes, memory_.size() - memory_pos_);
            if (n) std::memcpy(data, memory_.data() + memory_pos_, n);
            memory_pos_ += n;
            return n;
        }
#ifdef _WIN32
        auto* p = static_cast<std::uint8_t*>(data);
        std::size_t total = 0;
        while (total < bytes) {
            auto n = static_cast<DWORD>(std::min<std::size_t>(bytes - total, 1u << 30));
            DWORD got = 0;
            if (!ReadFile(handle_, p + total, n, &got, nullptr) || got > n)
                fail("temporary spool read failed");
            if (!got) break;
            total += got;
        }
        file_pos_ += total;
        return total;
#else
        const auto got = std::fread(data, 1, bytes, file_);
        if (got < bytes && std::ferror(file_)) fail("temporary spool read failed");
        file_pos_ += got;
        return got;
#endif
    }

private:
    std::uint64_t file_pos_ = 0;
    std::size_t memory_limit_ = 0, memory_pos_ = 0;
    std::vector<std::uint8_t> memory_;
#ifdef _WIN32
    HANDLE handle_ = INVALID_HANDLE_VALUE;
#else
    FILE* file_ = nullptr;
#endif
};

// An internal capability of immutable, private staged streams only. Never
// reopen a user file or rewind a host callback to recover raw bytes.
class RawReplay {
public:
    virtual ~RawReplay() = default;
    virtual bool replayable() const noexcept = 0;
    virtual void copy_recent(TempSpool& dst, std::uint64_t size, std::size_t buffer_size) = 0;
};
class LimitedSequentialReader final : public SequentialReader, public RawReplay {
public:
    LimitedSequentialReader(SequentialReader& source, std::uint64_t remaining)
        : source_(source), remaining_(remaining), initial_(remaining) {}

    std::size_t read(void* dst, std::size_t capacity) override {
        if (remaining_ == 0) return 0;
        const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining_, capacity));
        const auto got = source_.read(dst, want);
        if (got == 0) fail("unexpected EOF in DDS payload");
        if (got > want) fail("input reader returned more bytes than requested");
        remaining_ -= got;
        return got;
    }

    std::uint64_t remaining() const noexcept { return remaining_; }
    bool replayable() const noexcept override {
        auto* replay = dynamic_cast<const RawReplay*>(&source_);
        return replay && replay->replayable();
    }
    void copy_recent(TempSpool& dst, std::uint64_t size, std::size_t buffer_size) override {
        auto* replay = dynamic_cast<RawReplay*>(&source_);
        if (!replay || !replay->replayable() || size > initial_ - remaining_)
            fail("invalid limited raw replay");
        replay->copy_recent(dst, size, buffer_size);
    }

private:
    SequentialReader& source_;
    std::uint64_t remaining_, initial_;
};

void read_exact(SequentialReader& in, void* dst, std::size_t bytes, const std::string& what) {
    auto* p = static_cast<std::uint8_t*>(dst);
    std::size_t done = 0;
    while (done < bytes) {
        const auto got = in.read(p + done, bytes - done);
        if (got == 0) fail("unexpected EOF reading " + what);
        if (got > bytes - done) fail("input reader returned more bytes than requested");
        done += got;
    }
}

std::uint32_t fourcc(const char a, const char b, const char c, const char d) {
    return std::uint32_t(std::uint8_t(a)) | (std::uint32_t(std::uint8_t(b)) << 8) |
           (std::uint32_t(std::uint8_t(c)) << 16) | (std::uint32_t(std::uint8_t(d)) << 24);
}

struct ParsedDds {
    std::uint32_t width = 0;
    std::uint32_t height = 0;
    std::uint32_t mips = 0;
    std::uint32_t dxgi = 0;
    bool cubemap = false;
    std::uint32_t header_size = 0;
};

std::uint32_t legacy_dxgi_from_pf(const std::uint8_t* dds) {
    constexpr std::uint32_t DDPF_ALPHAPIXELS = 0x1;
    constexpr std::uint32_t DDPF_ALPHA = 0x2;
    constexpr std::uint32_t DDPF_FOURCC = 0x4;
    constexpr std::uint32_t DDPF_RGB = 0x40;
    constexpr std::uint32_t DDPF_LUMINANCE = 0x20000;
    const std::uint32_t flags = read_u32(dds + 80);
    const std::uint32_t cc = read_u32(dds + 84);
    const std::uint32_t bits = read_u32(dds + 88);
    const std::uint32_t r = read_u32(dds + 92);
    const std::uint32_t g = read_u32(dds + 96);
    const std::uint32_t b = read_u32(dds + 100);
    const std::uint32_t a = read_u32(dds + 104);

    if (flags & DDPF_FOURCC) {
        if (cc == fourcc('D', 'X', 'T', '1')) return 71; // BC1_UNORM
        if (cc == fourcc('D', 'X', 'T', '3')) return 74; // BC2_UNORM
        if (cc == fourcc('D', 'X', 'T', '5')) return 77; // BC3_UNORM
        if (cc == fourcc('A', 'T', 'I', '1') || cc == fourcc('B', 'C', '4', 'U')) return 80;
        if (cc == fourcc('B', 'C', '4', 'S')) return 81;
        if (cc == fourcc('A', 'T', 'I', '2') || cc == fourcc('B', 'C', '5', 'U')) return 83;
        if (cc == fourcc('B', 'C', '5', 'S')) return 84;
        if (cc == fourcc('R', 'G', 'B', 'G')) return 68;
        if (cc == fourcc('G', 'R', 'G', 'B')) return 69;
        if (cc == fourcc('Y', 'U', 'Y', '2')) return 107;
        // Legacy numeric D3DFORMAT identifiers used by DDS writers.
        switch (cc) {
        case 36:
            return 11; // A16B16G16R16
        case 110:
            return 13; // Q16W16V16U16
        case 111:
            return 54; // R16F
        case 112:
            return 34; // G16R16F
        case 113:
            return 10; // A16B16G16R16F
        case 114:
            return 41; // R32F
        case 115:
            return 16; // G32R32F
        case 116:
            return 2; // A32B32G32R32F
        default:
            break;
        }
    }
    auto masks = [&](std::uint32_t rr, std::uint32_t gg, std::uint32_t bb, std::uint32_t aa) {
        return r == rr && g == gg && b == bb && a == aa;
    };
    if (flags & DDPF_RGB) {
        if (bits == 32 && masks(0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)) return 28;
        if (bits == 32 && masks(0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)) return 87;
        if (bits == 32 && masks(0x00FF0000, 0x0000FF00, 0x000000FF, 0)) return 88;
        if (bits == 32 && masks(0x3FF00000, 0x000FFC00, 0x000003FF, 0xC0000000)) return 24;
        if (bits == 32 && masks(0x0000FFFF, 0xFFFF0000, 0, 0)) return 35;
        if (bits == 32 && masks(0xFFFFFFFF, 0, 0, 0)) return 41;
        if (bits == 16 && masks(0xF800, 0x07E0, 0x001F, 0)) return 85;
        if (bits == 16 && masks(0x7C00, 0x03E0, 0x001F, 0x8000)) return 86;
        if (bits == 16 && masks(0x0F00, 0x00F0, 0x000F, 0xF000)) return 115;
        if (bits == 16 && masks(0x00FF, 0, 0, 0xFF00)) return 49;
        if (bits == 16 && masks(0xFFFF, 0, 0, 0)) return 56;
        if (bits == 8 && masks(0xFF, 0, 0, 0)) return 61;
    }
    if (flags & DDPF_LUMINANCE) {
        if (bits == 16 && masks(0xFFFF, 0, 0, 0)) return 56;
        if (bits == 16 && masks(0x00FF, 0, 0, 0xFF00)) return 49;
        if (bits == 8 && masks(0xFF, 0, 0, 0)) return 61;
    }
    if ((flags & DDPF_ALPHA) && bits == 8 && a == 0xFF) return 65;
    (void)DDPF_ALPHAPIXELS;
    return 0;
}

ParsedDds parse_dds_header(SequentialReader& source, std::array<std::uint8_t, 148>& bytes,
                           std::uint64_t& logical_read, const std::function<void(std::uint64_t)>& progress,
                           std::uint64_t progress_base, const std::string& path) {
    read_exact(source, bytes.data(), 128, "DDS header: " + path);
    logical_read += 128;
    if (progress) progress(progress_base + logical_read);
    if (std::memcmp(bytes.data(), "DDS ", 4) != 0 || read_u32(bytes.data() + 4) != 124 ||
        read_u32(bytes.data() + 76) != 32)
        fail("not a valid DDS file: " + path);

    ParsedDds out;
    out.height = read_u32(bytes.data() + 12);
    out.width = read_u32(bytes.data() + 16);
    out.mips = read_u32(bytes.data() + 28);
    if (out.mips == 0) out.mips = 1;
    if (out.width == 0 || out.height == 0 || out.width > 0xFFFFu || out.height > 0xFFFFu || out.mips > 0xFFu)
        fail("DDS dimensions/mip count do not fit DX10 BA2 record: " + path);

    constexpr std::uint32_t DDSD_DEPTH = 0x00800000u;
    constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x00000200u;
    constexpr std::uint32_t DDSCAPS2_VOLUME = 0x00200000u;
    const auto flags = read_u32(bytes.data() + 8);
    const auto depth = read_u32(bytes.data() + 24);
    const auto caps2 = read_u32(bytes.data() + 112);
    if ((caps2 & DDSCAPS2_VOLUME) || ((flags & DDSD_DEPTH) && depth > 1))
        fail("only 2D textures/cubemaps can be packed in DX10 BA2: " + path);

    const auto cc = read_u32(bytes.data() + 84);
    if (cc == fourcc('D', 'X', '1', '0')) {
        read_exact(source, bytes.data() + 128, 20, "DDS DX10 header: " + path);
        logical_read += 20;
        if (progress) progress(progress_base + logical_read);
        out.header_size = 148;
        out.dxgi = read_u32(bytes.data() + 128);
        const auto dimension = read_u32(bytes.data() + 132);
        const auto misc = read_u32(bytes.data() + 136);
        const auto array_size = read_u32(bytes.data() + 140);
        if (dimension != 3 || array_size != 1)
            fail("only non-array 2D DDS textures/cubemaps can be packed in DX10 BA2: " + path);
        out.cubemap = (misc & 0x4u) != 0;
    } else {
        out.header_size = 128;
        out.dxgi = legacy_dxgi_from_pf(bytes.data());
        out.cubemap = (caps2 & DDSCAPS2_CUBEMAP) != 0;
    }
    if (out.dxgi == 0 || out.dxgi > 255) fail("unsupported DDS/DXGI format for DX10 BA2: " + path);
    return out;
}

std::uint32_t dxgi_bpp_for_mips(std::uint32_t f) {
    switch (f) {
    case 1:
    case 2:
    case 3:
    case 4:
        return 128;
    case 5:
    case 6:
    case 7:
    case 8:
        return 96;
    case 9:
    case 10:
    case 11:
    case 12:
    case 13:
    case 14:
    case 15:
    case 16:
    case 17:
    case 18:
    case 19:
    case 20:
    case 21:
    case 22:
        return 64;
    case 23:
    case 24:
    case 25:
    case 26:
    case 27:
    case 28:
    case 29:
    case 30:
    case 31:
    case 32:
    case 33:
    case 34:
    case 35:
    case 36:
    case 37:
    case 38:
    case 39:
    case 40:
    case 41:
    case 42:
    case 43:
    case 44:
    case 45:
    case 46:
    case 47:
        return 32;
    case 48:
    case 49:
    case 50:
    case 51:
    case 52:
    case 53:
    case 54:
    case 55:
    case 56:
    case 57:
    case 58:
    case 59:
        return 16;
    case 60:
    case 61:
    case 62:
    case 63:
    case 64:
    case 65:
        return 8;
    case 66:
        return 1;
    case 67:
        return 32;
    case 68:
    case 69:
        return 32;
    case 70:
    case 71:
    case 72:
    case 79:
    case 80:
    case 81:
        return 4;
    case 73:
    case 74:
    case 75:
    case 76:
    case 77:
    case 78:
    case 82:
    case 83:
    case 84:
    case 94:
    case 95:
    case 96:
    case 97:
    case 98:
    case 99:
        return 8;
    case 85:
    case 86:
        return 16;
    case 87:
    case 88:
    case 89:
    case 90:
    case 91:
    case 92:
    case 93:
        return 32;
    case 100:
    case 101:
        return 32;
    case 102:
        return 64;
    case 103:
    case 104:
    case 105:
    case 106:
        return 0;
    case 107:
        return 16;
    case 108:
    case 109:
        return 32;
    case 110:
        return 64;
    case 111:
    case 112:
    case 113:
        return 8;
    case 114:
        return 16;
    case 115:
        return 16;
    default:
        return 0;
    }
}

bool dxgi_block_compressed(std::uint32_t f) {
    return (f >= 70 && f <= 84) || (f >= 94 && f <= 99);
}

std::uint64_t dxgi_mip_size(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                            std::uint32_t mip) {
    const std::uint64_t w =
        std::max<std::uint64_t>(1, std::uint64_t(width) >> std::min<std::uint32_t>(mip, 31));
    const std::uint64_t h =
        std::max<std::uint64_t>(1, std::uint64_t(height) >> std::min<std::uint32_t>(mip, 31));
    if (format == 68 || format == 69 || format == 107) return ((w + 1) >> 1) * 4 * h;
    if (format == 108 || format == 109) return ((w + 1) >> 1) * 8 * h;
    if (format == 103 || format == 106) return ((w + 1) >> 1) * 2 * (h + ((h + 1) >> 1));
    if (format == 104 || format == 105) return ((w + 1) >> 1) * 4 * (h + ((h + 1) >> 1));
    if (format == 110) return ((w + 3) >> 2) * 4 * h * 2;
    const auto bpp = dxgi_bpp_for_mips(format);
    if (bpp == 0) fail("unsupported DXGI format for mip sizing: " + std::to_string(format));
    if (dxgi_block_compressed(format)) return ((w + 3) / 4) * ((h + 3) / 4) * bpp * 2;
    return ((w * bpp + 7) / 8) * h;
}

std::uint8_t dx10_chunk_count(std::uint32_t width, std::uint32_t height, std::uint32_t mips, bool cubemap,
                              const Dx10WriteOptions& options) {
    if (cubemap) return 1;
    std::uint8_t result = 1;
    while (result < mips && result < options.max_chunk_count &&
           std::uint64_t(width) * height >=
               std::uint64_t(options.single_mip_chunk_x) * options.single_mip_chunk_y) {
        ++result;
        width = std::max<std::uint32_t>(1, width / 2);
        height = std::max<std::uint32_t>(1, height / 2);
    }
    return result;
}

struct PreparedDx10Chunk {
    Dx10Chunk record;
    std::uint64_t spool_offset = 0;
    std::uint64_t spool_size = 0;
    std::uint32_t content_crc = 0;
};
struct PreparedDx10Entry {
    Dx10Entry record;
    std::string table_name;
    std::vector<PreparedDx10Chunk> chunks;
    std::optional<std::size_t> shared_with;
};

struct PreparedEntry {
    GnrlEntry record;
    std::uint64_t spool_offset = 0;
    std::uint64_t spool_size = 0;
    std::string table_name;
    bool compressed = false;
    std::uint32_t content_crc = 0;
    std::optional<std::size_t> shared_with;
};

void copy_raw(SequentialReader& in, TempSpool& spool, std::uint64_t& input_size, std::uint32_t& content_crc,
              std::size_t buffer_size, const std::function<void(std::uint64_t)>& progress,
              std::uint64_t progress_base) {
    auto buffer = std::make_unique_for_overwrite<std::uint8_t[]>(buffer_size);
    content_crc = std::uint32_t{0};
    for (;;) {
        const auto got = in.read(buffer.get(), buffer_size);
        if (got == 0) break;
        if (got > buffer_size) fail("input reader returned too many bytes");
        spool.write(buffer.get(), got);
        content_crc = payload_crc(content_crc, buffer.get(), got);
        input_size += got;
        if (progress) progress(progress_base + input_size);
    }
}

// Only the pointer is thread-local. All allocations belong to a writer slot.
// Nested writers restore the enclosing scope; exceptions discard unfinished states.
struct CodecCache {
    z_stream z{};
    int zlevel = -1;
#ifdef SEVENBSA_HAVE_LIBDEFLATE
    libdeflate_compressor* ld = nullptr;
    int ldlevel = -1;
    libdeflate_compressor* probe = nullptr;
    std::array<libdeflate_compressor*, 3> best_ld{};
    // Operation-scoped exact memoization; CRC is only a lookup hint.
    static constexpr std::size_t memo_limit = 8u << 10;
    struct Memo {
        int level = -1;
        std::uint32_t crc = 0;
        std::vector<std::uint8_t> raw, packed;
    };
    std::array<Memo, 64> memo;
    Memo& memo_slot(std::uint32_t crc) { return memo[(crc ^ (crc >> 16)) % memo.size()]; }
#endif
#ifdef SEVENBSA_HAVE_LZ4
    LZ4F_cctx* frame = nullptr;
    std::unique_ptr<std::max_align_t[]> hc;
    bool hc_initialized = false;
#endif
    CodecCache() = default;
    CodecCache(const CodecCache&) = delete;
    CodecCache& operator=(const CodecCache&) = delete;
    ~CodecCache() {
        if (zlevel >= 0) deflateEnd(&z);
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        if (ld) libdeflate_free_compressor(ld);
        if (probe) libdeflate_free_compressor(probe);
        for (auto* c : best_ld)
            if (c) libdeflate_free_compressor(c);
#endif
#ifdef SEVENBSA_HAVE_LZ4
        if (frame) LZ4F_freeCompressionContext(frame);
#endif
    }
    z_stream& zlib(int level) {
        if (zlevel == level) {
            if (deflateReset(&z) != Z_OK) fail("zlib reset failed");
        } else {
            if (zlevel >= 0) deflateEnd(&z);
            z = {};
            zlevel = -1;
            if (deflateInit(&z, level) != Z_OK) fail("zlib deflateInit failed");
            zlevel = level;
        }
        return z;
    }
#ifdef SEVENBSA_HAVE_LIBDEFLATE
    libdeflate_compressor* entropy_probe() {
        if (!probe) probe = libdeflate_alloc_compressor(1);
        if (!probe) fail("libdeflate probe allocation failed");
        return probe;
    }
    libdeflate_compressor* best_libdeflate(int level) {
        if (level < 10 || level > 12) fail("invalid best level");
#ifdef SEVENBSA_STATIC_LIBDEFLATE
        // The vendored near-optimal layouts are interchangeable. Keep one
        // context and retain byte-identical candidate selection.
        if (!ld || ldlevel == level) return libdeflate(level);
        if (sevenbsa_libdeflate_set_near_optimal_level(ld, level)) {
            ldlevel = level;
            return ld;
        }
#endif
        auto& c = best_ld[static_cast<std::size_t>(level - 10)];
        if (!c) c = libdeflate_alloc_compressor(level);
        if (!c) fail("libdeflate best compressor allocation failed");
        return c;
    }
    libdeflate_compressor* libdeflate(int level) {
        if (!ld || ldlevel != level) {
#ifdef SEVENBSA_STATIC_LIBDEFLATE
            if (ld && sevenbsa_libdeflate_set_near_optimal_level(ld, level)) {
                ldlevel = level;
                return ld;
            }
#endif
            if (ld) libdeflate_free_compressor(ld);
            ld = libdeflate_alloc_compressor(level);
            ldlevel = level;
            if (!ld) fail("libdeflate compressor allocation failed");
        }
        return ld;
    }
#endif
#ifdef SEVENBSA_HAVE_LZ4
    void* lz4hc() {
        if (!hc) {
            const int size = LZ4_sizeofStateHC();
            if (size <= 0) fail("invalid LZ4 HC state size");
            hc = std::make_unique_for_overwrite<std::max_align_t[]>(
                (std::size_t(size) + sizeof(std::max_align_t) - 1) / sizeof(std::max_align_t));
        }
        return hc.get();
    }
    LZ4F_cctx* lz4frame() {
        if (!frame && LZ4F_isError(LZ4F_createCompressionContext(&frame, LZ4F_VERSION)))
            fail("LZ4 frame context failed");
        return frame;
    }
#endif
};
thread_local CodecCache* current_codecs = nullptr;
struct CodecScope {
    CodecCache* previous;
    explicit CodecScope(CodecCache* cache) : previous(current_codecs) { current_codecs = cache; }
    ~CodecScope() { current_codecs = previous; }
};
CodecCache& codecs() {
    if (!current_codecs) fail("missing writer codec scope");
    return *current_codecs;
}

void compress_zlib(SequentialReader& in, TempSpool& spool, std::uint64_t& input_size,
                   std::uint32_t& content_crc, std::size_t buffer_size, int level,
                   const std::function<void(std::uint64_t)>& progress, std::uint64_t progress_base) {
    auto& zs = codecs().zlib(level);
    content_crc = std::uint32_t{0};

    detail::ScratchBuffer<std::uint8_t> inbuf(buffer_size);
    detail::ScratchBuffer<std::uint8_t> outbuf(buffer_size);
    bool eof = false;
    do {
        const auto got = in.read(inbuf.data(), inbuf.size());
        if (got > inbuf.size()) fail("input reader returned too many bytes");
        input_size += got;
        if (progress && got) progress(progress_base + input_size);
        if (got) content_crc = payload_crc(content_crc, inbuf.data(), got);
        eof = (got == 0);
        zs.next_in = inbuf.data();
        zs.avail_in = static_cast<uInt>(got);
        const int flush = eof ? Z_FINISH : Z_NO_FLUSH;
        do {
            zs.next_out = outbuf.data();
            zs.avail_out = static_cast<uInt>(outbuf.size());
            const int rc = deflate(&zs, flush);
            if (rc != Z_OK && rc != Z_STREAM_END) fail("zlib deflate failed");
            const std::size_t produced = outbuf.size() - zs.avail_out;
            if (produced) spool.write(outbuf.data(), produced);
            if (rc == Z_STREAM_END) break;
        } while (zs.avail_out == 0 || (eof && zs.avail_in != 0));
    } while (!eof);
}

// A private encoded spool is sufficient to replay a forward-only input.
// This saves a full raw copy. On expansion, decode only our own completed
// stream, checking exact consumption, length and the original payload CRC.
// Already staged host inputs retain the cheaper immutable raw replay path.
void replay_encoded(TempSpool& encoded, TempSpool& dest, std::uint64_t packed, std::uint64_t logical,
                    std::uint32_t expected_crc, bool frame, std::size_t buffer_size,
                    const std::function<void(std::uint64_t)>& progress, std::uint64_t progress_base) {
    const auto step = std::min<std::size_t>(buffer_size, 1u << 20);
    detail::ScratchBuffer<std::uint8_t> inbuf(step), outbuf(step);
    encoded.seek(0);
    std::uint64_t left = packed, total = 0;
    std::uint32_t crc = 0;
    auto fill = [&]() {
        const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, step));
        if (encoded.read(inbuf.data(), n) != n) fail("short encoded replay spool");
        left -= n;
        return n;
    };
    auto emit = [&](std::size_t n) {
        if (n > logical - total) fail("encoded replay exceeds original size");
        if (n) {
            dest.write(outbuf.data(), n);
            crc = payload_crc(crc, outbuf.data(), n);
            total += n;
        }
        if (progress) progress(progress_base + logical);
    };
    if (!frame) {
        z_stream z{};
        if (inflateInit(&z) != Z_OK) fail("encoded replay inflateInit failed");
        struct End {
            z_stream* z;
            ~End() { inflateEnd(z); }
        } guard{&z};
        for (;;) {
            if (!z.avail_in && left) {
                z.avail_in = static_cast<uInt>(fill());
                z.next_in = inbuf.data();
            }
            const auto before = z.avail_in;
            z.next_out = outbuf.data();
            z.avail_out = static_cast<uInt>(step);
            const auto rc = inflate(&z, Z_NO_FLUSH);
            const auto produced = step - z.avail_out;
            if (rc != Z_OK && rc != Z_STREAM_END) fail("invalid encoded zlib replay");
            emit(produced);
            if (rc == Z_STREAM_END) {
                if (left || z.avail_in) fail("encoded replay trailing bytes");
                break;
            }
            if (!produced && before == z.avail_in) fail("stalled encoded zlib replay");
        }
    } else {
#ifdef SEVENBSA_HAVE_LZ4
        LZ4F_dctx* d = nullptr;
        if (LZ4F_isError(LZ4F_createDecompressionContext(&d, LZ4F_VERSION)))
            fail("encoded frame replay context failed");
        struct End {
            LZ4F_dctx* d;
            ~End() { LZ4F_freeDecompressionContext(d); }
        } guard{d};
        std::size_t pos = 0, available = 0;
        for (;;) {
            if (pos == available && left) {
                available = fill();
                pos = 0;
            }
            auto consumed = available - pos, produced = step;
            const auto rc =
                LZ4F_decompress(d, outbuf.data(), &produced, inbuf.data() + pos, &consumed, nullptr);
            if (LZ4F_isError(rc) || consumed > available - pos || produced > step)
                fail("invalid encoded frame replay");
            pos += consumed;
            emit(produced);
            if (!rc) {
                if (left || pos != available) fail("encoded frame replay trailing bytes");
                break;
            }
            if (!consumed && !produced) fail("stalled encoded frame replay");
        }
#else
        fail("LZ4 frame replay unavailable");
#endif
    }
    if (total != logical || crc != expected_crc) fail("encoded replay content verification failed");
}

template <class Encode>
bool stream_adaptive(SequentialReader& in, TempSpool& spool, std::uint64_t& logical, std::uint32_t& crc,
                     bool adaptive, std::size_t prefix, std::size_t buffer_size, bool frame,
                     const std::function<void(std::uint64_t)>& progress, std::uint64_t progress_base,
                     Encode encode) {
    if (!adaptive) {
        encode(in, spool);
        return true;
    }
    const auto start = spool.tell();
    if (auto* replay = dynamic_cast<RawReplay*>(&in); replay && replay->replayable()) {
        encode(in, spool);
        if (spool.tell() - start + prefix < logical) return true;
        spool.seek(start - prefix);
        replay->copy_recent(spool, logical, buffer_size);
        return false;
    }
    TempSpool encoded;
    encode(in, encoded);
    const auto packed = encoded.tell();
    if (packed + prefix < logical) {
        if (const auto* data = encoded.memory_view(0, packed)) {
            spool.write(data, static_cast<std::size_t>(packed));
            if (progress) progress(progress_base + logical);
        } else {
            encoded.seek(0);
            detail::ScratchBuffer<std::uint8_t> buf(static_cast<std::size_t>(
                std::min<std::uint64_t>(buffer_size, std::max<std::uint64_t>(1, packed))));
            for (auto left = packed; left;) {
                const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
                if (encoded.read(buf.data(), n) != n) fail("short encoded spool");
                spool.write(buf.data(), n);
                left -= n;
                if (progress) progress(progress_base + logical);
            }
        }
        return true;
    }
    spool.seek(start - prefix);
    replay_encoded(encoded, spool, packed, logical, crc, frame, buffer_size, progress, progress_base);
    return false;
}

[[maybe_unused]] constexpr std::uint64_t kMaxLz4Block = 128u << 20;
bool supported_ba2_version(std::uint32_t version) {
    return version == 1 || version == 2 || version == 3 || version == 7 || version == 8;
}
std::uint64_t ba2_header_bytes(std::uint32_t version) {
    return version == 2 ? 32u : version == 3 ? 36u : 24u;
}
void read_ba2_extended_header(RandomAccessReader& reader, std::uint32_t version) {
    if (version != 2 && version != 3) return;
    std::array<std::uint8_t, 12> extra{};
    reader.read_at(24, extra.data(), static_cast<std::size_t>(ba2_header_bytes(version) - 24));
    // The 64-bit extension is currently 1 in BSArch-generated archives.
    // Preserve compatibility with unknown values; codec must be recognized.
    if (version == 3 && read_u32(extra.data() + 8) != 3)
        fail("unsupported Starfield BA2 v3 compression identifier");
}
void write_ba2_extended_header(SequentialWriter& out, std::uint32_t version) {
    if (version == 2 || version == 3) write_u64(out, 1);
    if (version == 3) write_u32(out, 3);
}
void extract_lz4_block(RandomAccessReader& reader, std::uint64_t offset, std::uint32_t packed_size,
                       std::uint32_t unpacked_size, SequentialWriter& out,
                       const std::function<void(std::uint64_t)>& progress, std::uint64_t base) {
#ifndef SEVENBSA_HAVE_LZ4
    (void)reader;
    (void)offset;
    (void)packed_size;
    (void)unpacked_size;
    (void)out;
    (void)progress;
    (void)base;
    fail("raw LZ4 support was not compiled in");
#else
    if (packed_size > static_cast<std::uint32_t>(LZ4_compressBound(static_cast<int>(kMaxLz4Block))) ||
        unpacked_size > kMaxLz4Block || packed_size == 0)
        fail("raw LZ4 block exceeds the configured safety limit");
    if (detail::stream_raw_lz4(unpacked_size)) {
        detail::extract_raw_lz4_stream(reader, offset, packed_size, unpacked_size, out, progress, base);
        return;
    }
    detail::ScratchBuffer<char> packed(packed_size);
    detail::ScratchBuffer<char> raw(std::max<std::size_t>(1, unpacked_size));
    reader.read_at(offset, packed.data(), packed.size());
    const int n = LZ4_decompress_safe(packed.data(), raw.data(), static_cast<int>(packed_size),
                                      static_cast<int>(unpacked_size));
    if (n < 0 || static_cast<std::uint32_t>(n) != unpacked_size)
        fail("invalid raw LZ4 block or decompressed size mismatch");
    if (n) out.write(raw.data(), static_cast<std::size_t>(n));
    if (progress) progress(base + unpacked_size);
#endif
}
template <class Options>
bool compress_lz4_block(SequentialReader& in, TempSpool& spool, std::uint64_t& input_size, std::uint32_t& crc,
                        const Options& options, std::optional<std::uint64_t> expected, std::uint64_t base) {
#ifndef SEVENBSA_HAVE_LZ4
    (void)in;
    (void)spool;
    (void)input_size;
    (void)crc;
    (void)options;
    (void)expected;
    (void)base;
    fail("raw LZ4 support was not compiled in");
#else
    if (!expected) {
        std::uint8_t extra;
        if (in.read(&extra, 1)) fail("raw LZ4 requires a declared input size");
        expected = 0;
    }
    if (*expected > kMaxLz4Block) fail("raw LZ4 block exceeds 128 MiB input safety limit");
    const auto size = static_cast<std::size_t>(*expected);
    detail::ScratchBuffer<char> raw(size ? size : 1);
    std::size_t done = 0;
    while (done < size) {
        const auto want = std::min(options.io_buffer_size, size - done);
        const auto n = in.read(raw.data() + done, want);
        if (!n || n > want) fail("input size changed while compressing raw LZ4");
        done += n;
        if (options.progress) options.progress(base + done);
    }
    std::uint8_t extra;
    if (in.read(&extra, 1)) fail("input size changed while compressing raw LZ4");
    input_size = size;
    crc = std::uint32_t{0};
    if (size) crc = payload_crc(crc, raw.data(), size);
    const int bound = LZ4_compressBound(static_cast<int>(size));
    if (bound <= 0) fail("raw LZ4 compression bound failed");
    detail::ScratchBuffer<char> packed(static_cast<std::size_t>(bound));
    auto& cache = codecs();
    void* state = cache.lz4hc();
    auto encode = [&](char* target, int level, int capacity) {
#ifdef SEVENBSA_STATIC_LZ4
        const int n = cache.hc_initialized
                          ? LZ4_compress_HC_extStateHC_fastReset(state, raw.data(), target,
                                                                 static_cast<int>(size), capacity, level)
                          : LZ4_compress_HC_extStateHC(state, raw.data(), target, static_cast<int>(size),
                                                       capacity, level);
        cache.hc_initialized = n > 0;
#else
        const int n =
            LZ4_compress_HC_extStateHC(state, raw.data(), target, static_cast<int>(size), capacity, level);
#endif
        return n;
    };
    int n = encode(packed.data(), options.lz4_level ? options.lz4_level : 9, bound);
    if (n <= 0) fail("raw LZ4 compression failed");
    if (!options.lz4_level && !detail::lz4_proves_minimal(raw.data(), size, n, options.store_if_larger)) {
        // If the cheap proof fails, compare complete encodings. Never
        // choose a larger result than the established level 12 baseline.
        // The vendored HC limited-output path never truncates input. Its
        // sequence-space checks include no more than the required final
        // literals, so a failed trial cannot beat this strict size target.
        // External codecs retain a full output buffer for compatibility.
#ifdef SEVENBSA_STATIC_LZ4
        const auto target =
            options.store_if_larger ? std::min<std::size_t>(size, n) : static_cast<std::size_t>(n);
        const int cap = target > 1 ? static_cast<int>(target - 1) : 0;
#else
        const int cap = bound;
#endif
        if (cap) {
            detail::ScratchBuffer<char> trial(static_cast<std::size_t>(cap));
            const auto m = encode(trial.data(), 12, cap);
            if (m > 0 && m < n) {
                packed = std::move(trial);
                n = m;
            }
#ifndef SEVENBSA_STATIC_LZ4
            if (m <= 0) fail("raw LZ4 trial failed");
#endif
        }
        if (options.progress) options.progress(base + size);
    }
    const bool compressed = !options.store_if_larger || static_cast<std::size_t>(n) < size;
    if (compressed)
        spool.write(packed.data(), static_cast<std::size_t>(n));
    else
        spool.write(raw.data(), size);
    if (options.progress && !size) options.progress(base);
    return compressed;
#endif
}

// Libdeflate requires a complete input and output buffer. Restrict its use to
// a caller-selected input ceiling; large or unknown streams use zlib only when
// the caller explicitly permits fallback. A strict request never silently
// switches backends. Input remains forward-only.
template <class Options> std::uint64_t effective_libdeflate_cap(const Options& opt) {
    if (!opt.libdeflate_adaptive) return opt.libdeflate_max_input_bytes;
    constexpr std::uint64_t MiB = 1ull << 20;
    const auto overhead = 18 * MiB + 3ull * opt.io_buffer_size + (opt.worker_input_safe ? 2 * MiB : 0) +
                          64 * MiB + (opt.share ? 2 * MiB : 0) + (opt.libdeflate_content ? 2 * MiB : 0) +
                          (opt.libdeflate_segmented ? 2 * MiB : 0);
    if (opt.worker_memory_budget <= overhead) return 0;
    return std::min<std::uint64_t>(opt.libdeflate_max_input_bytes, (opt.worker_memory_budget - overhead) / 3);
}
// Every sample must look close to uniformly distributed. A successful fast
// compression attempt always falls through to the regular high-ratio encoder.
// This is an opt-in heuristic, not a proof of incompressibility.
#ifdef SEVENBSA_HAVE_LIBDEFLATE
bool high_entropy_samples(const std::uint8_t* data, std::size_t size) {
    constexpr std::size_t window = 4096, samples = 8;
    if (size < 256u * 1024u) return false;
    for (std::size_t i = 0; i < samples; ++i) {
        std::array<unsigned, 256> histogram{};
        const auto offset = (size - window) * i / (samples - 1);
        for (std::size_t j = 0; j < window; ++j) ++histogram[data[offset + j]];
        unsigned sum = 0;
        for (auto count : histogram) {
            const int d = static_cast<int>(count) - 16;
            sum += static_cast<unsigned>(d * d);
        }
        // Pearson chi-square <= 400, with 255 degrees of freedom.
        if (sum > 6400) return false;
    }
    return true;
}
#endif
// Deterministic: independent of worker count, cache hits and machine speed.
inline int adaptive_libdeflate_level(std::uint64_t size) {
    return size <= (8u << 10) ? 12 : size <= (32u << 20) ? 10 : 11;
}
template <class Options> void validate_compression_backend(const Options& options) {
    if (options.version == 3 && options.compress) {
#ifndef SEVENBSA_HAVE_LZ4
        fail("raw LZ4 support was not compiled in");
#endif
        if (options.use_libdeflate) fail("libdeflate cannot encode a raw LZ4 archive");
        if (options.lz4_level < 0 || options.lz4_level > 12) fail("invalid LZ4 HC level");
    }
    if (options.libdeflate_linked && !options.libdeflate_segmented)
        fail("linked policy requires segmented mode");
    if (options.libdeflate_segmented &&
        (!options.libdeflate_adaptive || options.libdeflate_content || options.libdeflate_best))
        fail("segmented policy requires adaptive mode and excludes content/best");
#ifndef SEVENBSA_STATIC_LIBDEFLATE
    if (options.libdeflate_segmented) fail("segmented policy requires vendored libdeflate");
#endif
    if (options.libdeflate_best && (!options.libdeflate_adaptive || options.libdeflate_content))
        fail("best policy requires adaptive libdeflate and excludes content mode");
    if (options.libdeflate_content && !options.libdeflate_adaptive)
        fail("content policy requires adaptive libdeflate");
    if (options.libdeflate_adaptive && !options.use_libdeflate) fail("adaptive policy requires libdeflate");
    if (!options.use_libdeflate) return;
#ifndef SEVENBSA_HAVE_LIBDEFLATE
    fail("libdeflate backend was not compiled in");
#else
    if (options.libdeflate_level < 1 || options.libdeflate_level > 12) fail("invalid libdeflate level");
    if (options.libdeflate_max_input_bytes == 0 || options.libdeflate_max_input_bytes > (256u << 20))
        fail("libdeflate input ceiling exceeds selected policy limit");
#endif
}
template <class Options>
bool compress_selected(SequentialReader& in, TempSpool& spool, std::uint64_t& input_size,
                       std::uint32_t& content_crc, const Options& options,
                       std::optional<std::uint64_t> expected, std::uint64_t progress_base,
                       std::size_t legacy_prefix = 0) {
    if (options.version == 3) {
        return compress_lz4_block(in, spool, input_size, content_crc, options, expected, progress_base);
    }
    if (!options.use_libdeflate) {
        if (options.store_if_larger && expected && *expected <= (4u << 20)) {
            const auto size = static_cast<std::size_t>(*expected);
            detail::ScratchBuffer<std::uint8_t> raw(std::max<std::size_t>(size, 1));
            for (std::size_t done = 0; done < size;) {
                const auto want = std::min(options.io_buffer_size, size - done);
                const auto n = in.read(raw.data() + done, want);
                if (!n || n > want) fail("input size changed while compressing zlib");
                done += n;
                if (options.progress) options.progress(progress_base + done);
            }
            std::uint8_t extra;
            if (in.read(&extra, 1)) fail("input size changed while compressing zlib");
            input_size = size;
            content_crc = payload_crc(0, raw.data(), size);
            const auto cap = size > legacy_prefix ? size - legacy_prefix : 0;
            detail::ScratchBuffer<std::uint8_t> packed(std::max<std::size_t>(cap, 1));
            std::size_t len = 0;
            if (cap) {
                auto& z = codecs().zlib(options.zlib_level);
                z.next_in = raw.data();
                z.avail_in = static_cast<uInt>(size);
                z.next_out = packed.data();
                z.avail_out = static_cast<uInt>(cap);
                const int rc = deflate(&z, Z_FINISH);
                if (rc == Z_STREAM_END)
                    len = cap - z.avail_out;
                else if ((rc != Z_OK && rc != Z_BUF_ERROR) || z.avail_out != 0)
                    fail("zlib compression failed");
            }
            if (!len || len + legacy_prefix >= size) {
                if (legacy_prefix) spool.seek(spool.tell() - legacy_prefix);
                spool.write(raw.data(), size);
                return false;
            }
            spool.write(packed.data(), len);
            return true;
        }
        return stream_adaptive(in, spool, input_size, content_crc, options.store_if_larger, legacy_prefix,
                               options.io_buffer_size, false, options.progress, progress_base,
                               [&](SequentialReader& source, TempSpool& target) {
                                   compress_zlib(source, target, input_size, content_crc,
                                                 options.io_buffer_size, options.zlib_level, options.progress,
                                                 progress_base);
                               });
    }
#ifndef SEVENBSA_HAVE_LIBDEFLATE
    fail("libdeflate backend was not compiled in");
#else
    if (!expected) {
        std::uint8_t first;
        const auto n = in.read(&first, 1);
        if (n > 1) fail("input reader returned too many bytes");
        if (!n)
            expected = 0;
        else {
            if (!options.allow_streaming_fallback)
                fail("libdeflate requires a known size or explicit streaming fallback");
            class Prefix final : public SequentialReader {
                SequentialReader& source;
                std::uint8_t first;
                bool pending = true;

            public:
                Prefix(SequentialReader& source, std::uint8_t first) : source(source), first(first) {}
                std::size_t read(void* dst, std::size_t cap) override {
                    if (!cap) return 0;
                    if (pending) {
                        *static_cast<std::uint8_t*>(dst) = first;
                        pending = false;
                        return 1;
                    }
                    return source.read(dst, cap);
                }
            } prefix(in, first);
            return stream_adaptive(prefix, spool, input_size, content_crc, options.store_if_larger,
                                   legacy_prefix, options.io_buffer_size, false, options.progress,
                                   progress_base, [&](SequentialReader& source, TempSpool& target) {
                                       compress_zlib(source, target, input_size, content_crc,
                                                     options.io_buffer_size, options.zlib_level,
                                                     options.progress, progress_base);
                                   });
        }
    }
#ifdef SEVENBSA_STATIC_LIBDEFLATE
    // Independent raw fragments, one standard zlib stream. No concatenated
    // zlib members or nonstandard archive records. Keep bounded buffers and
    // use existing verified replay if the aggregate encoding expands.
    const auto segment_cap = effective_libdeflate_cap(options);
    if (options.libdeflate_segmented && segment_cap >= (1u << 20) && *expected > segment_cap) {
        return stream_adaptive(
            in, spool, input_size, content_crc, options.store_if_larger, legacy_prefix,
            options.io_buffer_size, false, options.progress, progress_base,
            [&](SequentialReader& source, TempSpool& target) {
                const std::uint8_t header[] = {0x78, 0xda};
                target.write(header, 2);
                input_size = 0;
                content_crc = 0;
                std::uint32_t adler = 1;
                const auto capacity = static_cast<std::size_t>(segment_cap);
                constexpr std::size_t window = 32768;
                const auto history_capacity = options.libdeflate_linked ? window : 0;
                std::array<std::uint8_t, window> history;
                std::size_t history_size = 0;
                auto* c = codecs().libdeflate(adaptive_libdeflate_level(capacity));
                const auto bound = libdeflate_deflate_compress_bound(c, capacity) + 6;
                // The serial member path may parallelize independent fragments.
                // Member workers already receive threads=1, preventing nested
                // parallelism. Keep boundaries independent of worker count.
                constexpr std::uint64_t MiB = 1ull << 20;
                const auto fixed =
                    90 * MiB + 3ull * options.io_buffer_size + (options.worker_input_safe ? 2 * MiB : 0);
                const auto lane_reserve = 3ull * capacity + 64 * MiB + history_capacity;
                const auto budget_lanes = options.worker_memory_budget > fixed
                                              ? (options.worker_memory_budget - fixed) / lane_reserve
                                              : 0;
                const auto segments = 1 + (*expected - 1) / capacity;
                const auto lanes = std::min<std::uint64_t>({options.threads, segments, budget_lanes});
                auto read_segment = [&](std::uint8_t* base) {
                    const auto prefix = history_size;
                    if (prefix) std::memcpy(base, history.data(), prefix);
                    auto* raw = base + prefix;
                    const auto size =
                        static_cast<std::size_t>(std::min<std::uint64_t>(capacity, *expected - input_size));
                    for (std::size_t pos = 0; pos < size;) {
                        const auto want = std::min(options.io_buffer_size, size - pos);
                        const auto got = source.read(raw + pos, want);
                        if (!got || got > want) fail("input size changed during segmented compression");
                        pos += got;
                        input_size += got;
                        if (options.progress) options.progress(progress_base + input_size);
                    }
                    content_crc = payload_crc(content_crc, raw, size);
                    adler = libdeflate_adler32(adler, raw, size);
                    if (history_capacity) {
                        // All nonfinal segments are >= 1 MiB; only the last
                        // can be shorter than the history window.
                        history_size = std::min(size, window);
                        if (history_size)
                            std::memcpy(history.data(), raw + size - history_size, history_size);
                    }
                    return std::pair{size, prefix};
                };
                if (lanes < 2) {
                    detail::ScratchBuffer<std::uint8_t> raw(capacity + history_capacity), encoded(bound);
                    while (input_size < *expected) {
                        const auto [size, prefix] = read_segment(raw.data());
                        c = codecs().libdeflate(adaptive_libdeflate_level(size));
                        const auto n = prefix
                                           ? sevenbsa_libdeflate_fragment_linked(c, raw.data(), prefix, size,
                                                                                 encoded.data(), bound,
                                                                                 input_size == *expected)
                                           : sevenbsa_libdeflate_fragment(c, raw.data(), size, encoded.data(),
                                                                          bound, input_size == *expected);
                        if (!n || n > bound) fail("segmented DEFLATE compression failed");
                        target.write(encoded.data(), n);
                        if (options.progress) options.progress(progress_base + input_size);
                    }
                } else {
                    struct SegmentJob {
                        detail::ScratchBuffer<std::uint8_t> raw, encoded;
                        CodecCache cache;
                        // Future destroyed first: async tasks finish before their buffers/cache.
                        std::future<std::size_t> result;
                        SegmentJob(std::size_t cap, std::size_t bound) : raw(cap), encoded(bound) {}
                    };
                    std::vector<std::unique_ptr<SegmentJob>> jobs;
                    for (std::uint64_t i = 0; i < lanes; ++i)
                        jobs.push_back(std::make_unique<SegmentJob>(capacity + history_capacity, bound));
                    while (input_size < *expected) {
                        std::size_t count = 0;
                        for (; count < jobs.size() && input_size < *expected; ++count) {
                            auto* job = jobs[count].get();
                            const auto [size, prefix] = read_segment(job->raw.data());
                            const bool final = input_size == *expected;
                            job->result = std::async(std::launch::async, [job, size, prefix, final, bound] {
                                auto* codec = job->cache.libdeflate(adaptive_libdeflate_level(size));
                                return prefix
                                           ? sevenbsa_libdeflate_fragment_linked(
                                                 codec, job->raw.data(), prefix, size, job->encoded.data(),
                                                 bound, final)
                                           : sevenbsa_libdeflate_fragment(codec, job->raw.data(), size,
                                                                          job->encoded.data(), bound, final);
                            });
                        }
                        for (std::size_t i = 0; i < count; ++i) {
                            auto& job = *jobs[i];
                            while (job.result.wait_for(std::chrono::milliseconds(50)) !=
                                   std::future_status::ready)
                                if (options.progress) options.progress(progress_base + input_size);
                            const auto n = job.result.get();
                            if (!n || n > bound) fail("segmented DEFLATE compression failed");
                            target.write(job.encoded.data(), n);
                            if (options.progress) options.progress(progress_base + input_size);
                        }
                    }
                }
                std::uint8_t extra;
                if (source.read(&extra, 1)) fail("input size changed during segmented compression");
                const std::uint8_t trailer[] = {
                    static_cast<std::uint8_t>(adler >> 24), static_cast<std::uint8_t>(adler >> 16),
                    static_cast<std::uint8_t>(adler >> 8), static_cast<std::uint8_t>(adler)};
                target.write(trailer, 4);
            });
    }
#endif
    if (*expected > effective_libdeflate_cap(options) ||
        (options.libdeflate_adaptive && !effective_libdeflate_cap(options))) {
        if (!options.allow_streaming_fallback) fail("libdeflate input exceeds configured ceiling");
        return stream_adaptive(in, spool, input_size, content_crc, options.store_if_larger, legacy_prefix,
                               options.io_buffer_size, false, options.progress, progress_base,
                               [&](SequentialReader& source, TempSpool& target) {
                                   compress_zlib(source, target, input_size, content_crc,
                                                 options.io_buffer_size, options.zlib_level, options.progress,
                                                 progress_base);
                               });
    }
    const auto size = static_cast<std::size_t>(*expected);
    detail::ScratchBuffer<std::uint8_t> raw(size ? size : 1);
    std::size_t done = 0;
    while (done < size) {
        const auto want = std::min(options.io_buffer_size, size - done);
        const auto got = in.read(raw.data() + done, want);
        if (!got || got > want) fail("input size changed while compressing with libdeflate");
        done += got;
        if (options.progress) options.progress(progress_base + done);
    }
    std::uint8_t extra;
    if (in.read(&extra, 1) != 0) fail("input size changed while compressing with libdeflate");
    input_size = size;
    content_crc = std::uint32_t{0};
    if (size) content_crc = payload_crc(content_crc, raw.data(), size);
    if (options.progress && !size) options.progress(progress_base);
    const int level =
        options.libdeflate_adaptive ? adaptive_libdeflate_level(size) : options.libdeflate_level;
    auto& cache = codecs();
    auto* memo =
        (options.share && size && size <= CodecCache::memo_limit) ? &cache.memo_slot(content_crc) : nullptr;
    if (memo && memo->level == level && memo->crc == content_crc && memo->raw.size() == size &&
        std::memcmp(memo->raw.data(), raw.data(), size) == 0) {
        const auto n = memo->packed.size();
        if (options.store_if_larger && n + legacy_prefix >= size) {
            if (legacy_prefix) spool.seek(spool.tell() - legacy_prefix);
            spool.write(raw.data(), size);
            return false;
        }
        spool.write(memo->packed.data(), n);
        return true;
    }
    auto* c = options.libdeflate_best ? cache.best_libdeflate(level) : cache.libdeflate(level);
    if (options.libdeflate_content && options.store_if_larger && high_entropy_samples(raw.data(), size)) {
        // High-ratio pilot windows catch repeated random-looking data and short
        // matches. Any savings veto the store shortcut; the normal encoder runs.
        // This is still a heuristic, not a proof about unsampled bytes.
        constexpr std::size_t pilot_size = 64u << 10;
        bool compressible = false;
        {
            detail::ScratchBuffer<std::uint8_t> pilot(pilot_size - 1);
            for (std::size_t i = 0; i < 3 && !compressible; ++i) {
                const auto offset = (size - pilot_size) * i / 2;
                compressible = libdeflate_zlib_compress(c, raw.data() + offset, pilot_size, pilot.data(),
                                                        pilot_size - 1) != 0;
            }
        }
        if (!compressible) {
            const auto cap = size > legacy_prefix ? size - legacy_prefix : 0;
            detail::ScratchBuffer<std::uint8_t> trial(std::max<std::size_t>(cap, 1));
            const auto n =
                cap ? libdeflate_zlib_compress(cache.entropy_probe(), raw.data(), size, trial.data(), cap)
                    : 0;
            if (!n || n + legacy_prefix >= size) {
                if (legacy_prefix) spool.seek(spool.tell() - legacy_prefix);
                spool.write(raw.data(), size);
                return false;
            }
        }
    }
    const auto bound = libdeflate_zlib_compress_bound(c, size);
    if (bound == 0 || bound > options.libdeflate_max_input_bytes * 2u + 4096u)
        fail("libdeflate output bound exceeds configured ceiling");
    const auto cap =
        options.store_if_larger ? std::min(bound, size > legacy_prefix ? size - legacy_prefix : 0) : bound;
    detail::ScratchBuffer<std::uint8_t> packed(std::max<std::size_t>(cap, 1));
#ifdef SEVENBSA_STATIC_LIBDEFLATE
    // Bounded optional match trace, scoped to this immutable payload and
    // destroyed even if a progress callback throws between candidates.
    struct TraceScope {
        libdeflate_compressor* codec = nullptr;
        std::unique_ptr<std::uint8_t[]> bytes;
        ~TraceScope() {
            if (codec) sevenbsa_libdeflate_end_trace(codec);
        }
    } trace;
    if (options.libdeflate_best && size >= 1024 && size <= 16u * 1024u * 1024u && cap) {
        // At most 8 MiB, covered by the existing conservative 64 MiB
        // codec-state reservation (the vendored best path uses one context).
        const auto capacity = std::min<std::size_t>(8 * size, 8u << 20);
        trace.bytes.reset(new (std::nothrow) std::uint8_t[capacity]);
        if (trace.bytes && sevenbsa_libdeflate_begin_trace(c, raw.data(), size, trace.bytes.get(), capacity))
            trace.codec = c;
    }
#endif
    auto n = cap ? libdeflate_zlib_compress(c, raw.data(), size, packed.data(), cap) : 0;
    if (options.libdeflate_best && cap && size) {
        // Include previous adaptive choice. Sampling is not proof of incompressibility.
        // Second output buffer is covered by the existing 3*cap reservation.
        // Stable ties retain the original adaptive candidate.
        for (int candidate : {10, 11, 12}) {
            if (candidate == level) continue;
            const auto trial_cap = n ? n - 1 : cap;
            if (!trial_cap) break;
#ifdef SEVENBSA_STATIC_LIBDEFLATE
            if (trace.codec && sevenbsa_libdeflate_trace_equivalent(trace.codec)) {
                // Preserve cancellation/progress callback opportunities.
                if (options.progress) options.progress(progress_base + size);
                continue;
            }
#endif
            detail::ScratchBuffer<std::uint8_t> trial(trial_cap);
            auto m = libdeflate_zlib_compress(cache.best_libdeflate(candidate), raw.data(), size,
                                              trial.data(), trial_cap);
            if (m && (!n || m < n)) {
                packed = std::move(trial);
                n = m;
            }
            if (options.progress) options.progress(progress_base + size);
        }
    }
    if (!n && !options.store_if_larger) fail("libdeflate compression failed");
    if (!n || (options.store_if_larger && n + legacy_prefix >= size)) {
        if (legacy_prefix) spool.seek(spool.tell() - legacy_prefix);
        spool.write(raw.data(), size);
        return false;
    }
    if (memo && n <= CodecCache::memo_limit && n < size) {
        memo->level = -1;
        memo->raw.assign(raw.data(), raw.data() + size);
        memo->packed.assign(packed.data(), packed.data() + n);
        memo->crc = content_crc;
        memo->level = level;
    }
    spool.write(packed.data(), n);
    return true;
#endif
}

bool spool_ranges_equal(TempSpool& spool, std::uint64_t a, std::uint64_t b, std::uint64_t size,
                        std::size_t buffer_size) {
    if (a == b || size == 0) return true;
    if (const auto* av = spool.memory_view(a, size)) {
        const auto* bv = spool.memory_view(b, size);
        return std::memcmp(av, bv, static_cast<std::size_t>(size)) == 0;
    }
    const std::size_t chunk_size =
        static_cast<std::size_t>(std::min<std::uint64_t>({buffer_size, 1u << 20, size}));
    detail::ScratchBuffer<std::uint8_t> abuf(chunk_size), bbuf(chunk_size);
    std::uint64_t done = 0;
    while (done < size) {
        const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(size - done, chunk_size));
        spool.seek(a + done);
        if (spool.read(abuf.data(), take) != take) fail("unexpected EOF comparing shared payload");
        spool.seek(b + done);
        if (spool.read(bbuf.data(), take) != take) fail("unexpected EOF comparing shared payload");
        if (std::memcmp(abuf.data(), bbuf.data(), take) != 0) return false;
        done += take;
    }
    return true;
}

} // namespace

DdsInfo inspect_dds(SequentialReader& reader, std::uint64_t declared_size, const std::string& path) {
    std::array<std::uint8_t, 148> header{};
    std::uint64_t consumed = 0;
    const auto dds = parse_dds_header(reader, header, consumed, {}, 0, path);
    std::uint64_t minimum = 0;
    for (std::uint32_t mip = 0; mip < dds.mips; ++mip) {
        const auto one = dxgi_mip_size(dds.width, dds.height, dds.dxgi, mip);
        if (one > UINT64_MAX - minimum) fail("DDS payload size overflow: " + path);
        minimum += one;
    }
    if (dds.cubemap) {
        if (minimum > UINT64_MAX / 6) fail("DDS cubemap size overflow: " + path);
        minimum *= 6;
    }
    if (declared_size < dds.header_size || minimum > declared_size - dds.header_size)
        fail("DDS data is shorter than its mipmaps: " + path);
    return {dds.width, dds.height, dds.mips, dds.dxgi, dds.header_size, dds.cubemap};
}

std::uint32_t fo4_bscrc32(std::string text) {
    static const std::array<std::uint32_t, 256> table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int bit = 0; bit < 8; ++bit) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            t[i] = c;
        }
        return t;
    }();
    text = ascii_lower(slash_to_backslash(std::move(text)));
    std::uint32_t result = 0;
    for (const unsigned char c : text) result = (result >> 8) ^ table[(result ^ c) & 0xFFu];
    return result;
}

Ba2GnrlArchive Ba2GnrlArchive::open(RandomAccessReader& reader) {
    std::array<std::uint8_t, 24> header{};
    reader.read_at(0, header.data(), header.size());
    if (std::memcmp(header.data(), "BTDX", 4) != 0) fail("not a BTDX archive");
    const std::uint32_t version = read_u32(header.data() + 4);
    if (!supported_ba2_version(version)) fail("unsupported BA2 version: " + std::to_string(version));
    read_ba2_extended_header(reader, version);
    if (std::memcmp(header.data() + 8, "GNRL", 4) != 0) fail("prototype supports GNRL BA2 only");
    const std::uint32_t count = read_u32(header.data() + 12);
    const std::uint64_t names = read_u64(header.data() + 16);
    if (count > 10'000'000u) fail("unreasonable BA2 file count");

    const std::uint64_t records_bytes = std::uint64_t(count) * 36u;
    const auto records_end = ba2_header_bytes(version) + records_bytes;
    checked_range(ba2_header_bytes(version), records_bytes, reader.size(), "BA2 record table");
    if (names != 0) {
        if (names < records_end) fail("BA2 name table overlaps record table");
        checked_range(names, 2ull * count, reader.size(), "BA2 minimum name table");
    }

    Ba2GnrlArchive arc;
    arc.version_ = version;
    arc.name_table_offset_ = names;
    arc.entries_.reserve(count);
    std::array<std::uint8_t, 36> rec{};
    for (std::uint32_t i = 0; i < count; ++i) {
        reader.read_at(ba2_header_bytes(version) + std::uint64_t(i) * 36u, rec.data(), rec.size());
        GnrlEntry e;
        e.name_hash = read_u32(rec.data());
        e.extension.assign(reinterpret_cast<const char*>(rec.data() + 4), 4);
        while (!e.extension.empty() && e.extension.back() == '\0') e.extension.pop_back();
        e.dir_hash = read_u32(rec.data() + 8);
        e.mod_index = rec[12];
        e.chunk_count = rec[13];
        e.chunk_header_size = read_u16(rec.data() + 14);
        e.offset = read_u64(rec.data() + 16);
        e.packed_size = read_u32(rec.data() + 24);
        e.unpacked_size = read_u32(rec.data() + 28);
        e.tail = read_u32(rec.data() + 32);
        if (e.chunk_count != 1) fail("GNRL record has chunk_count != 1");
        if (e.chunk_header_size != 16) fail("GNRL record has unexpected chunk header size");
        checked_range(e.offset, e.stored_size(), reader.size(), "BA2 member payload");
        arc.entries_.push_back(std::move(e));
    }

    std::uint64_t names_end = names;
    if (names != 0) {
        std::uint64_t cursor = names;
        std::array<std::uint8_t, 2> lenbuf{};
        for (auto& e : arc.entries_) {
            checked_range(cursor, 2, reader.size(), "BA2 member name length");
            reader.read_at(cursor, lenbuf.data(), lenbuf.size());
            cursor += 2;
            const std::uint16_t len = read_u16(lenbuf.data());
            if (!len) fail("BA2 member name is empty");
            checked_range(cursor, len, reader.size(), "BA2 member name");
            std::string name(len, '\0');
            if (len) reader.read_at(cursor, name.data(), len);
            cursor += len;
            if (name.find('\0') != std::string::npos) fail("BA2 member name contains embedded NUL");
            e.path = slash_to_backslash(std::move(name));
        }
        names_end = cursor;
    } else {
        static constexpr char hex[] = "0123456789ABCDEF";
        auto h32 = [&](std::uint32_t v) {
            std::string s(8, '0');
            for (int n = 7; n >= 0; --n) {
                s[n] = hex[v & 15u];
                v >>= 4;
            }
            return s;
        };
        for (auto& e : arc.entries_)
            e.path =
                h32(e.dir_hash) + "\\" + h32(e.name_hash) + (e.extension.empty() ? "" : "." + e.extension);
    }
    for (const auto& e : arc.entries_)
        check_ba2_payload_metadata(e.offset, e.stored_size(), records_end, names, names_end);
    return arc;
}

void Ba2GnrlArchive::extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                             std::size_t buffer_size,
                             const std::function<void(std::uint64_t)>& progress) const {
    if (index >= entries_.size()) fail("BA2 member index out of range");
    if (buffer_size == 0 || buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid extraction buffer size");
    const auto& e = entries_[index];
    if (version_ == 3 && e.compressed()) {
        extract_lz4_block(reader, e.offset, e.packed_size, e.unpacked_size, out, progress, 0);
        return;
    }
    if (e.compressed() && detail::try_extract_libdeflate(reader, e.offset, e.packed_size, e.unpacked_size,
                                                         out, buffer_size, progress, 0, e.path))
        return;
    detail::ScratchBuffer<std::uint8_t> inbuf(
        e.compressed() ? buffer_size
                       : static_cast<std::size_t>(std::min<std::uint64_t>(buffer_size, e.unpacked_size)));

    if (!e.compressed()) {
        std::uint64_t cursor = e.offset;
        std::uint64_t remaining = e.unpacked_size;
        while (remaining) {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, inbuf.size()));
            reader.read_at(cursor, inbuf.data(), take);
            out.write(inbuf.data(), take);
            cursor += take;
            remaining -= take;
            if (progress) progress(e.unpacked_size - remaining);
        }
        if (progress && e.unpacked_size == 0) progress(0);
        return;
    }

    detail::ScratchBuffer<std::uint8_t> outbuf(buffer_size);
    z_stream zs{};
    if (inflateInit(&zs) != Z_OK) fail("zlib inflateInit failed");
    struct End {
        z_stream* z;
        ~End() { inflateEnd(z); }
    } end{&zs};
    std::uint64_t input_cursor = e.offset;
    std::uint64_t input_remaining = e.packed_size;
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
            fail("corrupt zlib stream in BA2 member: " + e.path);
        const std::size_t produced = outbuf.size() - zs.avail_out;
        if (produced) {
            if (produced > e.unpacked_size - output_total)
                fail("BA2 member expands beyond declared size: " + e.path);
            out.write(outbuf.data(), produced);
            output_total += produced;
            if (progress) progress(output_total);
        }
        if (!ended && zs.avail_in == 0 && input_remaining == 0 && produced == 0)
            fail("truncated zlib stream in BA2 member: " + e.path);
    }
    if (output_total != e.unpacked_size) fail("BA2 member decompressed size mismatch: " + e.path);
    if (progress && output_total == 0) progress(0);
    if (input_remaining != 0 || zs.avail_in != 0) fail("BA2 compressed member has trailing data: " + e.path);
}

namespace {

std::string hash_fallback_path(std::uint32_t dir_hash, std::uint32_t name_hash,
                               const std::string& extension) {
    static constexpr char hex[] = "0123456789ABCDEF";
    auto h32 = [&](std::uint32_t v) {
        std::string out(8, '0');
        for (int n = 7; n >= 0; --n) {
            out[n] = hex[v & 15u];
            v >>= 4;
        }
        return out;
    };
    return h32(dir_hash) + "\\" + h32(name_hash) + (extension.empty() ? "" : "." + extension);
}

std::optional<unsigned> dxgi_block_bytes(std::uint32_t f) {
    switch (f) {
    case 70:
    case 71:
    case 72: // BC1
    case 79:
    case 80:
    case 81: // BC4
        return 8;
    case 73:
    case 74:
    case 75: // BC2
    case 76:
    case 77:
    case 78: // BC3
    case 82:
    case 83:
    case 84: // BC5
    case 94:
    case 95:
    case 96: // BC6H
    case 97:
    case 98:
    case 99: // BC7
        return 16;
    default:
        return std::nullopt;
    }
}

std::optional<std::uint64_t> dxgi_row_pitch(std::uint32_t width, std::uint32_t format) {
    const std::uint64_t w = width;
    if (format == 68 || format == 69 || format == 107) return ((w + 1) / 2) * 4;
    if (format == 108 || format == 109) return ((w + 1) / 2) * 8;
    if (format == 103 || format == 106) return ((w + 1) / 2) * 2;
    if (format == 104 || format == 105) return ((w + 1) / 2) * 4;
    if (format == 110) return ((w + 3) / 4) * 4;
    const auto bpp = dxgi_bpp_for_mips(format);
    if (!bpp) return std::nullopt;
    return (w * bpp + 7) / 8;
}

std::array<std::uint8_t, 148> make_canonical_dds_dx10(const Dx10Entry& e) {
    constexpr std::uint32_t DDSD_CAPS = 0x1;
    constexpr std::uint32_t DDSD_HEIGHT = 0x2;
    constexpr std::uint32_t DDSD_WIDTH = 0x4;
    constexpr std::uint32_t DDSD_PITCH = 0x8;
    constexpr std::uint32_t DDSD_PIXELFORMAT = 0x1000;
    constexpr std::uint32_t DDSD_MIPMAPCOUNT = 0x20000;
    constexpr std::uint32_t DDSD_LINEARSIZE = 0x80000;
    constexpr std::uint32_t DDPF_FOURCC = 0x4;
    constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8;
    constexpr std::uint32_t DDSCAPS_TEXTURE = 0x1000;
    constexpr std::uint32_t DDSCAPS_MIPMAP = 0x400000;
    constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x200;
    constexpr std::uint32_t DDSCAPS2_CUBEMAP_ALLFACES = 0xFC00;
    constexpr std::uint32_t D3D10_RESOURCE_DIMENSION_TEXTURE2D = 3;
    constexpr std::uint32_t D3D11_RESOURCE_MISC_TEXTURECUBE = 0x4;

    std::array<std::uint8_t, 148> h{};
    std::memcpy(h.data(), "DDS ", 4);
    auto put32 = [&](std::size_t off, std::uint32_t v) {
        h[off] = std::uint8_t(v);
        h[off + 1] = std::uint8_t(v >> 8);
        h[off + 2] = std::uint8_t(v >> 16);
        h[off + 3] = std::uint8_t(v >> 24);
    };
    put32(4, 124);
    std::uint32_t flags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PIXELFORMAT | DDSD_MIPMAPCOUNT;
    std::uint32_t pitch_or_linear = 0;
    if (const auto block = dxgi_block_bytes(e.dxgi_format)) {
        flags |= DDSD_LINEARSIZE;
        const std::uint64_t bw = (std::uint64_t(e.width) + 3u) / 4u;
        const std::uint64_t bh = (std::uint64_t(e.height) + 3u) / 4u;
        const std::uint64_t n = bw * bh * *block;
        pitch_or_linear = static_cast<std::uint32_t>(std::min<std::uint64_t>(n, 0xFFFFFFFFu));
    } else if (const auto pitch = dxgi_row_pitch(e.width, e.dxgi_format)) {
        flags |= DDSD_PITCH;
        const std::uint64_t n = *pitch;
        pitch_or_linear = static_cast<std::uint32_t>(std::min<std::uint64_t>(n, 0xFFFFFFFFu));
    }
    put32(8, flags);
    put32(12, e.height);
    put32(16, e.width);
    put32(20, pitch_or_linear);
    put32(24, 0); // depth: 2D texture
    put32(28, e.num_mips);
    put32(76, 32); // DDS_PIXELFORMAT::dwSize
    put32(80, DDPF_FOURCC);
    put32(84, 0x30315844u); // 'DX10'
    std::uint32_t caps = DDSCAPS_TEXTURE;
    if (e.num_mips > 1) caps |= DDSCAPS_COMPLEX | DDSCAPS_MIPMAP;
    if (e.cubemap()) caps |= DDSCAPS_COMPLEX;
    put32(108, caps);
    if (e.cubemap()) put32(112, DDSCAPS2_CUBEMAP | DDSCAPS2_CUBEMAP_ALLFACES);
    put32(128, e.dxgi_format);
    put32(132, D3D10_RESOURCE_DIMENSION_TEXTURE2D);
    put32(136, e.cubemap() ? D3D11_RESOURCE_MISC_TEXTURECUBE : 0);
    put32(140, 1); // arraySize: one 2D texture or one cube
    put32(144, 0);
    return h;
}

void extract_ba2_region(RandomAccessReader& reader, std::uint64_t offset, std::uint32_t packed_size,
                        std::uint32_t unpacked_size, SequentialWriter& out, std::size_t buffer_size,
                        const std::function<void(std::uint64_t)>& progress, std::uint64_t progress_base,
                        const std::string& path) {
    if (packed_size && detail::try_extract_libdeflate(reader, offset, packed_size, unpacked_size, out,
                                                      buffer_size, progress, progress_base, path))
        return;
    detail::ScratchBuffer<std::uint8_t> inbuf(
        packed_size ? buffer_size
                    : static_cast<std::size_t>(std::min<std::uint64_t>(buffer_size, unpacked_size)));
    if (packed_size == 0) {
        std::uint64_t cursor = offset;
        std::uint64_t remaining = unpacked_size;
        while (remaining) {
            const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, inbuf.size()));
            reader.read_at(cursor, inbuf.data(), take);
            out.write(inbuf.data(), take);
            cursor += take;
            remaining -= take;
            if (progress) progress(progress_base + unpacked_size - remaining);
        }
        return;
    }

    detail::ScratchBuffer<std::uint8_t> outbuf(buffer_size);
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
            fail("corrupt zlib stream in BA2 member: " + path);
        const std::size_t produced = outbuf.size() - zs.avail_out;
        if (produced) {
            if (produced > unpacked_size - output_total)
                fail("BA2 member expands beyond declared size: " + path);
            out.write(outbuf.data(), produced);
            output_total += produced;
            if (progress) progress(progress_base + output_total);
        }
        if (!ended && zs.avail_in == 0 && input_remaining == 0 && produced == 0)
            fail("truncated zlib stream in BA2 member: " + path);
    }
    if (output_total != unpacked_size) fail("BA2 member decompressed size mismatch: " + path);
    if (input_remaining != 0 || zs.avail_in != 0) fail("BA2 compressed member has trailing data: " + path);
}

} // namespace

Ba2Dx10Archive Ba2Dx10Archive::open(RandomAccessReader& reader) {
    std::array<std::uint8_t, 24> header{};
    reader.read_at(0, header.data(), header.size());
    if (std::memcmp(header.data(), "BTDX", 4) != 0) fail("not a BTDX archive");
    const std::uint32_t version = read_u32(header.data() + 4);
    if (!supported_ba2_version(version)) fail("unsupported BA2 version: " + std::to_string(version));
    read_ba2_extended_header(reader, version);
    if (std::memcmp(header.data() + 8, "DX10", 4) != 0) fail("not a DX10 texture BA2");
    const std::uint32_t count = read_u32(header.data() + 12);
    const std::uint64_t names = read_u64(header.data() + 16);
    if (count > 10'000'000u) fail("unreasonable BA2 file count");
    // Every texture needs a file record and at least one chunk record.
    // Reject impossible counts before reserving an entries vector.
    const auto minimum_records_end = ba2_header_bytes(version) + 48ull * count;
    checked_range(ba2_header_bytes(version), 48ull * count, reader.size(), "DX10 minimum records");
    if (names != 0) {
        if (names < minimum_records_end) fail("BA2 name table overlaps minimum DX10 records");
        checked_range(names, 2ull * count, reader.size(), "BA2 minimum name table");
    }

    Ba2Dx10Archive arc;
    arc.version_ = version;
    arc.name_table_offset_ = names;
    arc.entries_.reserve(count);
    std::uint64_t cursor = ba2_header_bytes(version);
    std::array<std::uint8_t, 24> rec{};
    std::array<std::uint8_t, 24> chunk{};
    for (std::uint32_t i = 0; i < count; ++i) {
        checked_range(cursor, rec.size(), reader.size(), "DX10 file record");
        reader.read_at(cursor, rec.data(), rec.size());
        cursor += rec.size();
        Dx10Entry e;
        e.name_hash = read_u32(rec.data());
        e.extension.assign(reinterpret_cast<const char*>(rec.data() + 4), 4);
        while (!e.extension.empty() && e.extension.back() == '\0') e.extension.pop_back();
        e.dir_hash = read_u32(rec.data() + 8);
        e.mod_index = rec[12];
        e.chunk_count = rec[13];
        e.chunk_header_size = read_u16(rec.data() + 14);
        e.height = read_u16(rec.data() + 16);
        e.width = read_u16(rec.data() + 18);
        e.num_mips = rec[20];
        e.dxgi_format = rec[21];
        e.flags = rec[22];
        e.tile_mode = rec[23];
        // BSArch can read textures with >4 chunks. The writer deliberately
        // retains its engine-oriented four-chunk limit.
        if (e.chunk_count == 0 || e.chunk_count > e.num_mips) fail("DX10 record has invalid chunk count");
        if (e.chunk_header_size != 24) fail("DX10 record has unexpected chunk header size");
        if (e.width == 0 || e.height == 0 || e.num_mips == 0)
            fail("DX10 record has invalid texture dimensions/mips");
        if (e.dxgi_format == 0) fail("DX10 record uses DXGI_FORMAT_UNKNOWN");
        e.chunks.reserve(e.chunk_count);
        std::uint16_t previous_end = 0;
        for (std::uint8_t c = 0; c < e.chunk_count; ++c) {
            checked_range(cursor, chunk.size(), reader.size(), "DX10 chunk record");
            reader.read_at(cursor, chunk.data(), chunk.size());
            cursor += chunk.size();
            Dx10Chunk ch;
            ch.offset = read_u64(chunk.data());
            ch.packed_size = read_u32(chunk.data() + 8);
            ch.unpacked_size = read_u32(chunk.data() + 12);
            ch.start_mip = read_u16(chunk.data() + 16);
            ch.end_mip = read_u16(chunk.data() + 18);
            ch.tail = read_u32(chunk.data() + 20);
            if (ch.start_mip > ch.end_mip || ch.end_mip >= e.num_mips)
                fail("DX10 chunk has invalid mip range");
            if (c == 0) {
                if (ch.start_mip != 0) fail("DX10 first chunk does not start at mip 0");
            } else if (ch.start_mip != static_cast<std::uint16_t>(previous_end + 1)) {
                fail("DX10 chunk mip ranges are not contiguous");
            }
            previous_end = ch.end_mip;
            checked_range(ch.offset, ch.stored_size(), reader.size(), "DX10 chunk payload");
            e.chunks.push_back(ch);
        }
        if (previous_end != static_cast<std::uint16_t>(e.num_mips - 1))
            fail("DX10 chunk mip ranges do not cover all mips");
        // Preserve BSArch's logical chunk order, including multi-chunk cubes.
        // Validate that each known-format chunk contains at least its declared
        // mip payload. Extra bytes are retained (some archives pad the tail).
        // Unknown layouts remain extractable as opaque DDS data, as before.
        if (dxgi_bpp_for_mips(e.dxgi_format) != 0 || (e.dxgi_format >= 103 && e.dxgi_format <= 106)) {
            for (const auto& ch : e.chunks) {
                std::uint64_t required = 0;
                for (std::uint32_t mip = ch.start_mip; mip <= ch.end_mip; ++mip)
                    required += dxgi_mip_size(e.width, e.height, e.dxgi_format, mip);
                if (e.cubemap()) required *= 6;
                if (required > ch.unpacked_size) fail("DX10 chunk is shorter than its declared mip payload");
            }
        }
        arc.entries_.push_back(std::move(e));
    }

    const auto records_end = cursor;
    std::uint64_t names_end = names;
    if (names != 0) {
        if (names < records_end) fail("BA2 name table overlaps DX10 record table");
        cursor = names;
        std::array<std::uint8_t, 2> lenbuf{};
        for (auto& e : arc.entries_) {
            checked_range(cursor, 2, reader.size(), "BA2 member name length");
            reader.read_at(cursor, lenbuf.data(), lenbuf.size());
            cursor += 2;
            const std::uint16_t len = read_u16(lenbuf.data());
            if (!len) fail("BA2 member name is empty");
            checked_range(cursor, len, reader.size(), "BA2 member name");
            std::string name(len, '\0');
            if (len) reader.read_at(cursor, name.data(), len);
            cursor += len;
            if (name.find('\0') != std::string::npos) fail("BA2 member name contains embedded NUL");
            e.path = slash_to_backslash(std::move(name));
        }
        names_end = cursor;
    } else {
        for (auto& e : arc.entries_) e.path = hash_fallback_path(e.dir_hash, e.name_hash, e.extension);
    }
    for (const auto& e : arc.entries_)
        for (const auto& ch : e.chunks)
            check_ba2_payload_metadata(ch.offset, ch.stored_size(), records_end, names, names_end);
    return arc;
}

void Ba2Dx10Archive::extract(RandomAccessReader& reader, std::size_t index, SequentialWriter& out,
                             std::size_t buffer_size,
                             const std::function<void(std::uint64_t)>& progress) const {
    if (index >= entries_.size()) fail("BA2 member index out of range");
    if (buffer_size == 0 || buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid extraction buffer size");
    const auto& e = entries_[index];
    const auto header = make_canonical_dds_dx10(e);
    out.write(header.data(), header.size());
    std::uint64_t done = header.size();
    if (progress) progress(done);
    for (const auto& ch : e.chunks) {
        if (version_ == 3 && ch.compressed())
            extract_lz4_block(reader, ch.offset, ch.packed_size, ch.unpacked_size, out, progress, done);
        else
            extract_ba2_region(reader, ch.offset, ch.packed_size, ch.unpacked_size, out, buffer_size,
                               progress, done, e.path);
        done += ch.unpacked_size;
    }
    if (done != e.reconstructed_size()) fail("DX10 reconstructed size mismatch: " + e.path);
}

// Host streams and host callbacks are caller-thread-only. For a parallel
// batch, stage raw inputs to private temporary files; only these files and
// private compressed spools are touched by workers. Join before returning or
// unwinding. Commit in input order so record offsets and deduplication do not
// depend on worker scheduling. A serial request retains the original path.
class SpoolInput final : public SequentialReader, public RawReplay {
    std::shared_ptr<TempSpool> spool_;
    std::uint32_t expected_crc_, crc_ = std::uint32_t{0};
    std::uint64_t expected_size_, read_ = 0;

public:
    SpoolInput(std::shared_ptr<TempSpool> s, std::uint64_t size, std::uint32_t crc)
        : spool_(std::move(s)), expected_crc_(crc), expected_size_(size) {
        spool_->seek(0);
    }
    std::size_t read(void* dst, std::size_t capacity) override {
        const auto n = spool_->read(dst, capacity);
        if (n > expected_size_ - read_) fail("staged input size increased");
        if (n) crc_ = payload_crc(crc_, dst, n);
        read_ += n;
        if (read_ == expected_size_ && crc_ != expected_crc_) fail("staged input checksum mismatch");
        if (!n && capacity && read_ != expected_size_) fail("truncated staged input");
        return n;
    }
    bool replayable() const noexcept override { return true; }
    void copy_recent(TempSpool& dst, std::uint64_t size, std::size_t buffer_size) override {
        if (size > read_ || spool_->tell() != read_) fail("invalid staged raw replay range");
        spool_->seek(read_ - size);
        detail::ScratchBuffer<std::uint8_t> buf(
            static_cast<std::size_t>(std::min<std::uint64_t>(buffer_size, std::max<std::uint64_t>(size, 1))));
        for (auto left = size; left;) {
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
            if (spool_->read(buf.data(), n) != n) fail("short staged raw replay");
            dst.write(buf.data(), n);
            left -= n;
        }
        if (spool_->tell() != read_) fail("staged raw replay cursor mismatch");
    }
};

template <class Options> std::uint64_t worker_reservation(const InputEntry& in, const Options& opt) {
    constexpr std::uint64_t MiB = 1ull << 20;
    // zlib buffers, CRT file buffers, stack, and conservative codec state.
    std::uint64_t n = 18 * MiB + 3ull * opt.io_buffer_size;
    if (opt.worker_input_safe) n += 2 * MiB;
    if constexpr (requires {
                      opt.version;
                      opt.use_libdeflate;
                  }) {
        if (opt.compress && in.compress) {
            // The extra encoded spool is needed for independent streaming inputs.
            // LZ4 frame replay may also allocate two internal 4 MiB blocks.
            if (opt.store_if_larger && opt.worker_input_safe && opt.version != 3 &&
                in.declared_size > (opt.version == 105   ? 4 * MiB
                                    : opt.use_libdeflate ? effective_libdeflate_cap(opt)
                                                         : 4 * MiB))
                n += (opt.version == 105 ? 12 : 2) * MiB;
            if (opt.version == 3) {
                const auto cap =
                    std::min<std::uint64_t>(in.declared_size ? in.declared_size : kMaxLz4Block, kMaxLz4Block);
                n += 3 * cap + 16 * MiB;
            } else if (opt.use_libdeflate) {
                const auto limit = effective_libdeflate_cap(opt);
                const auto cap = std::min<std::uint64_t>(in.declared_size ? in.declared_size : limit, limit);
                n += 3 * cap + 64 * MiB + (opt.share ? 2 * MiB : 0) + (opt.libdeflate_content ? 2 * MiB : 0);
            } else if (opt.version == 105)
                n += 16 * MiB;
            else if (opt.store_if_larger)
                n +=
                    2 * std::min<std::uint64_t>(in.declared_size ? in.declared_size : 4 * MiB, 4 * MiB) + MiB;
        }
    }
    return n;
}
template <class P, class Options, class Stats, class Prepare, class Rebase>
void prepare_in_order(const std::vector<InputEntry>& entries, TempSpool& final_spool, const Options& opt,
                      Stats& stats, std::vector<P>& prepared, Prepare prepare, Rebase rebase) {
    if (opt.threads < 1 || opt.threads > 64) fail("thread count must be 1..64");
    if (!opt.worker_memory_budget) fail("worker memory budget must be positive");
    auto done = [&](P&& p, std::uint64_t logical, std::size_t i) {
        stats.logical_input_bytes += logical;
        prepared.push_back(std::move(p));
        if (opt.entry_complete) opt.entry_complete(i);
    };
    std::shared_ptr<CodecCache> serial_codecs;
    std::vector<std::shared_ptr<CodecCache>> slot_codecs;
    auto needs_codec = [&](const InputEntry& in) {
        if constexpr (requires { opt.compress; })
            return opt.compress && in.compress;
        else
            return false;
    };
    auto serial = [&](std::size_t i) {
        slot_codecs.clear();
        if (needs_codec(entries[i]) && !serial_codecs) serial_codecs = std::make_shared<CodecCache>();
        CodecScope scope(serial_codecs.get());
        auto result = prepare(entries[i], final_spool, opt, stats.logical_input_bytes);
        if (opt.input_consumed) opt.input_consumed(i);
        stats.max_parallel_workers = std::max<std::size_t>(stats.max_parallel_workers, 1);
        done(std::move(result.first), result.second, i);
    };
    if (opt.threads == 1) {
        for (std::size_t i = 0; i < entries.size(); ++i) serial(i);
        return;
    }
    // Additional staged disk usage is limited per batch to 512 MiB of known
    // input. Unknown-size or oversized members use the serial path.
    constexpr std::uint64_t stage_cap = 512ull << 20;
    // Keep each codec slot on one thread. Grow only to actual scheduled
    // concurrency, never to the theoretical budget/requested worker count.
    // This also avoids distributing freed scratch buffers across idle arenas.
    struct Executor {
        struct Lane {
            std::mutex mutex;
            std::condition_variable cv;
            std::deque<std::function<void()>> queue;
            bool stopping = false, busy = false;
            std::thread worker;
            Lane()
                : worker([this] {
                      for (;;) {
                          std::function<void()> task;
                          {
                              std::unique_lock lock(mutex);
                              cv.wait(lock, [&] { return stopping || !queue.empty(); });
                              if (queue.empty()) return;
                              task = std::move(queue.front());
                              queue.pop_front();
                              busy = true;
                          }
                          task();
                          task = {};
                          {
                              std::lock_guard lock(mutex);
                              busy = false;
                          }
                          cv.notify_all();
                      }
                  }) {}
            ~Lane() {
                {
                    std::lock_guard lock(mutex);
                    stopping = true;
                }
                cv.notify_one();
                if (worker.joinable()) worker.join();
            }
            void wait_idle() {
                std::unique_lock lock(mutex);
                cv.wait(lock, [&] { return queue.empty() && !busy; });
            }
            void submit(std::function<void()> task) {
                {
                    std::lock_guard lock(mutex);
                    queue.push_back(std::move(task));
                }
                cv.notify_one();
            }
        };
        std::vector<std::unique_ptr<Lane>> workers;
        void ensure(std::size_t count) {
            while (workers.size() < count) workers.push_back(std::make_unique<Lane>());
        }
        void wait_idle() {
            for (auto& worker : workers) worker->wait_idle();
        }
        void submit(std::size_t lane, std::function<void()> task) {
            workers.at(lane)->submit(std::move(task));
        }
    };
    std::unique_ptr<Executor> executor;
    struct Job {
        InputEntry input;
        std::shared_ptr<TempSpool> raw;
        std::shared_ptr<TempSpool> packed;
        std::future<std::pair<P, std::uint64_t>> result;
    };
    detail::ScratchBuffer<std::uint8_t> transfer(opt.io_buffer_size);
    for (std::size_t first = 0; first < entries.size();) {
        std::size_t last = first;
        std::uint64_t reserve = 0, staged = 0;
        while (last < entries.size() && last - first < opt.threads) {
            const auto& input = entries[last];
            const auto cost = worker_reservation(input, opt);
            if (!input.declared_size || input.declared_size > stage_cap - staged ||
                cost > opt.worker_memory_budget - reserve)
                break;
            reserve += cost;
            staged += input.declared_size;
            ++last;
        }
        // A request can deliberately limit worker memory. If only one member
        // fits, use the existing streaming path (no parallel reservation).
        if (last - first < 2) {
            serial(first++);
            continue;
        }
        // Small files are dominated by task dispatch, future waits and
        // batch barriers. Submit up to eight consecutive jobs per lane.
        // Reserve the largest possible codec state per active lane plus a
        // separate 1 MiB per queued member for its private raw/packed spools
        // and task metadata. Grouping is never used for unknown/large inputs.
        std::size_t lanes = last - first, group_width = 1;
        constexpr std::size_t small_max = 64u << 10, max_group = 8;
        std::size_t small_count = 0;
        bool any_codec = false;
        while (first + small_count < entries.size() && small_count < lanes * max_group) {
            const auto& in = entries[first + small_count];
            if (!in.declared_size || in.declared_size > small_max) break;
            any_codec |= needs_codec(in);
            ++small_count;
        }
        if (small_count >= 2 * lanes) {
            InputEntry probe;
            probe.declared_size = small_max;
            probe.compress = any_codec;
            const auto worst = worker_reservation(probe, opt);
            for (std::size_t width = max_group; width >= 2; --width) {
                const auto count = std::min(small_count, lanes * width);
                const auto actual_width = (count + lanes - 1) / lanes;
                const auto actual_lanes = (count + actual_width - 1) / actual_width;
                // Do not reduce the number of active lanes to gain grouping.
                if (actual_lanes != lanes) continue;
                const auto queued = std::uint64_t(count) * (1u << 20);
                if (queued > opt.worker_memory_budget || worst > (opt.worker_memory_budget - queued) / lanes)
                    continue;
                last = first + count;
                group_width = actual_width;
                reserve = worst * lanes + queued;
                break;
            }
        }
        stats.max_parallel_workers = std::max(stats.max_parallel_workers, lanes);
        stats.peak_worker_reservation = std::max(stats.peak_worker_reservation, reserve);
        if (!executor) executor = std::make_unique<Executor>();
        executor->ensure(lanes);
        serial_codecs.reset();
        slot_codecs.resize(lanes);
        for (std::size_t lane = 0; lane < lanes; ++lane) {
            const auto begin = first + lane * group_width, end = std::min(last, begin + group_width);
            bool needed = false;
            for (auto i = begin; i < end; ++i) needed |= needs_codec(entries[i]);
            if (!needed)
                slot_codecs[lane].reset();
            else if (!slot_codecs[lane])
                slot_codecs[lane] = std::make_shared<CodecCache>();
        }
        std::vector<Job> jobs;
        jobs.reserve(last - first);
        auto local = opt;
        local.progress = {};
        local.entry_complete = {};
        local.input_consumed = {};
        local.threads = 1;
        std::uint64_t staged_progress = stats.logical_input_bytes;
        using Task = std::packaged_task<std::pair<P, std::uint64_t>()>;
        std::vector<std::shared_ptr<Task>> group;
        group.reserve(group_width);
        for (std::size_t i = first; i < last; ++i) {
            const auto& input = entries[i];
            if (!input.open) fail("input entry has no stream factory: " + input.path);
            Job job;
            job.packed = std::make_shared<TempSpool>(opt.worker_input_safe ? 1u << 20 : 256u << 10);
            job.input = input;
            if (!opt.worker_input_safe) {
                job.raw = std::make_shared<TempSpool>(256u << 10);
                auto source = input.open();
                if (!source) fail("input stream factory returned null: " + input.path);
                detail::ScratchBuffer<std::uint8_t> buf(static_cast<std::size_t>(
                    std::min<std::uint64_t>(opt.io_buffer_size, input.declared_size)));
                std::uint64_t n = 0;
                auto crc = std::uint32_t{0};
                while (n < input.declared_size) {
                    auto want = static_cast<std::size_t>(
                        std::min<std::uint64_t>(input.declared_size - n, buf.size()));
                    auto got = source->read(buf.data(), want);
                    if (!got || got > want) fail("input size changed while staging: " + input.path);
                    job.raw->write(buf.data(), got);
                    n += got;
                    crc = payload_crc(crc, buf.data(), got);
                    if (opt.progress) opt.progress(staged_progress + n);
                }
                std::uint8_t extra;
                if (source->read(&extra, 1)) fail("input size changed while staging: " + input.path);
                source.reset();
                staged_progress += n;
                if (opt.input_consumed) opt.input_consumed(i);
                job.input.open = [raw = job.raw, n, crc]() {
                    return std::make_unique<SpoolInput>(raw, n, crc);
                };
            }
            // Each task owns its spools. The executor drains and joins on unwind.
            auto copy = job.input;
            auto packed = job.packed;
            auto cache = slot_codecs[(i - first) / group_width];
            auto task = std::make_shared<Task>([prepare, copy, packed, local, cache]() {
                CodecScope scope(cache.get());
                return prepare(copy, *packed, local, 0);
            });
            job.result = task->get_future();
            jobs.push_back(std::move(job));
            if (group_width == 1)
                executor->submit(i - first, [task] { (*task)(); });
            else {
                group.push_back(std::move(task));
                if (group.size() == group_width || i + 1 == last) {
                    // Each lane owns its jobs/spools; exactly one task at a
                    // time uses the lane's codec cache, even on cancellation.
                    executor->submit((i - first) / group_width, [tasks = std::move(group)] {
                        for (const auto& t : tasks) (*t)();
                    });
                    group.clear();
                    group.reserve(group_width);
                }
            }
        }
        auto& buf = transfer;
        for (std::size_t j = 0; j < jobs.size(); ++j) {
            auto& job = jobs[j];
            while (job.result.wait_for(std::chrono::milliseconds(50)) != std::future_status::ready)
                if (opt.progress) opt.progress(staged_progress); // cancellation polling, caller only
            auto result = job.result.get();
            if (result.second != job.input.declared_size) fail("staged input size mismatch");
            if (opt.worker_input_safe) {
                staged_progress += result.second;
                if (opt.input_consumed) opt.input_consumed(first + j);
                if (opt.progress) opt.progress(staged_progress);
            }
            const auto end = job.packed->tell();
            const auto base = final_spool.tell();
            rebase(result.first, base);
            if (const auto* bytes = job.packed->memory_view(0, end)) {
                final_spool.write(bytes, static_cast<std::size_t>(end));
                if (opt.progress) opt.progress(staged_progress);
            } else {
                job.packed->seek(0);
                for (std::uint64_t left = end; left;) {
                    auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
                    if (job.packed->read(buf.data(), n) != n) fail("short worker spool");
                    final_spool.write(buf.data(), n);
                    left -= n;
                    if (opt.progress) opt.progress(staged_progress);
                }
            }
            done(std::move(result.first), result.second, first + j);
        }
        // A ready future means encoding finished, but its task can still
        // hold the previous slot's cache. Release all task captures before
        // resizing the lane reservation or entering the serial path.
        executor->wait_idle();
        first = last;
    }
}

Dx10WriteStats Ba2Dx10Writer::write(const std::vector<InputEntry>& entries, SequentialWriter& destination,
                                    const Dx10WriteOptions& options) {
    BufferedArchiveWriter output(destination);
    if (!supported_ba2_version(options.version)) fail("unsupported DX10 writer version");
    if (entries.size() > std::numeric_limits<std::uint32_t>::max()) fail("too many BA2 entries");
    if (options.io_buffer_size == 0 || options.io_buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid DX10 writer buffer size");
    if (options.zlib_level < Z_NO_COMPRESSION || options.zlib_level > Z_BEST_COMPRESSION)
        fail("invalid zlib compression level");
    validate_compression_backend(options);
    if (options.max_chunk_count == 0 || options.max_chunk_count > 4)
        fail("DX10 max chunk count must be between 1 and 4");
    if (options.single_mip_chunk_x == 0 || options.single_mip_chunk_y == 0)
        fail("DX10 single-mip chunk thresholds must be nonzero");

    TempSpool spool;
    std::vector<PreparedDx10Entry> prepared;
    prepared.reserve(entries.size());
    Dx10WriteStats stats;
    stats.entry_count = entries.size();

    auto prepare = [](const InputEntry& input, TempSpool& spool, const Dx10WriteOptions& options,
                      std::uint64_t base) -> std::pair<PreparedDx10Entry, std::uint64_t> {
        if (!input.open) fail("input entry has no stream factory: " + input.path);
        auto source = input.open();
        if (!source) fail("input stream factory returned null: " + input.path);

        PreparedDx10Entry p;
        p.table_name = slash_to_forward(input.path);
        if (p.table_name.find('\0') != std::string::npos)
            fail("BA2 member name contains embedded NUL: " + input.path);
        if (p.table_name.size() > std::numeric_limits<std::uint16_t>::max())
            fail("BA2 member name exceeds uint16 length: " + input.path);
        const NameParts np = split_name(input.path);
        p.record.dir_hash = fo4_bscrc32(np.directory);
        p.record.name_hash = fo4_bscrc32(np.stem);
        p.record.extension = ascii_lower(np.extension);
        if (p.record.extension.size() > 4) p.record.extension.resize(4);
        p.record.tile_mode = 8; // PC linear DDS path used by Archive2/xEdit.

        std::array<std::uint8_t, 148> header{};
        std::uint64_t consumed = 0;
        const auto dds = parse_dds_header(*source, header, consumed, options.progress, base, input.path);
        p.record.width = static_cast<std::uint16_t>(dds.width);
        p.record.height = static_cast<std::uint16_t>(dds.height);
        p.record.num_mips = static_cast<std::uint8_t>(dds.mips);
        p.record.dxgi_format = static_cast<std::uint8_t>(dds.dxgi);
        p.record.flags = dds.cubemap ? 0x01u : 0u;
        p.record.chunk_header_size = 24;
        p.record.chunk_count = dx10_chunk_count(dds.width, dds.height, dds.mips, dds.cubemap, options);

        std::uint64_t minimum_payload = 0;
        for (std::uint32_t mip = 0; mip < dds.mips; ++mip) {
            const auto one = dxgi_mip_size(dds.width, dds.height, dds.dxgi, mip);
            if (one > std::numeric_limits<std::uint64_t>::max() - minimum_payload)
                fail("DDS payload size overflow: " + input.path);
            minimum_payload += one;
        }
        if (dds.cubemap) {
            if (minimum_payload > std::numeric_limits<std::uint64_t>::max() / 6)
                fail("DDS cubemap size overflow: " + input.path);
            minimum_payload *= 6;
        }
        if (input.declared_size != 0 && input.declared_size < dds.header_size + minimum_payload)
            fail("DDS data is shorter than its mipmaps: " + input.path);
        if (input.declared_size != 0 && input.declared_size < dds.header_size)
            fail("declared DDS size is shorter than its header: " + input.path);

        std::uint64_t known_remaining = input.declared_size ? input.declared_size - dds.header_size : 0;
        std::uint64_t payload_consumed = 0;
        p.chunks.reserve(p.record.chunk_count);
        p.record.chunks.reserve(p.record.chunk_count);

        for (std::uint8_t ci = 0; ci < p.record.chunk_count; ++ci) {
            PreparedDx10Chunk pc;
            pc.record.start_mip = ci;
            if (ci + 1 == p.record.chunk_count)
                pc.record.end_mip = static_cast<std::uint16_t>(dds.mips - 1);
            else
                pc.record.end_mip = ci;
            pc.spool_offset = spool.tell();

            std::uint64_t desired = 0;
            if (ci + 1 < p.record.chunk_count) {
                desired = dxgi_mip_size(dds.width, dds.height, dds.dxgi, ci);
            } else if (input.declared_size != 0) {
                if (known_remaining < payload_consumed) fail("DDS declared-size accounting underflow");
                desired = known_remaining - payload_consumed;
            }

            std::uint64_t logical = 0;
            std::uint32_t& ignored_crc = pc.content_crc;
            bool compress = options.compress && input.compress;
            if (ci + 1 == p.record.chunk_count && input.declared_size == 0) {
                if (compress)
                    compress = compress_selected(*source, spool, logical, ignored_crc, options, std::nullopt,
                                                 base + consumed + payload_consumed);
                else
                    copy_raw(*source, spool, logical, ignored_crc, options.io_buffer_size, options.progress,
                             base + consumed + payload_consumed);
            } else {
                LimitedSequentialReader limited(*source, desired);
                if (compress)
                    compress = compress_selected(limited, spool, logical, ignored_crc, options, desired,
                                                 base + consumed + payload_consumed);
                else
                    copy_raw(limited, spool, logical, ignored_crc, options.io_buffer_size, options.progress,
                             base + consumed + payload_consumed);
                if (limited.remaining() != 0) fail("DDS chunk was not fully consumed: " + input.path);
            }
            pc.spool_size = spool.tell() - pc.spool_offset;
            if (logical > std::numeric_limits<std::uint32_t>::max() ||
                pc.spool_size > std::numeric_limits<std::uint32_t>::max())
                fail("DX10 texture chunk exceeds uint32 size: " + input.path);
            pc.record.unpacked_size = static_cast<std::uint32_t>(logical);
            pc.record.packed_size = compress ? static_cast<std::uint32_t>(pc.spool_size) : 0;
            payload_consumed += logical;
            p.record.chunks.push_back(pc.record);
            p.chunks.push_back(pc);
        }

        if (payload_consumed < minimum_payload) fail("DDS data is shorter than its mipmaps: " + input.path);
        if (input.declared_size != 0) {
            if (consumed + payload_consumed != input.declared_size)
                fail("input size changed while packing: " + input.path);
            std::uint8_t extra = 0;
            if (source->read(&extra, 1) != 0) fail("input size changed while packing: " + input.path);
        }
        return {std::move(p), consumed + payload_consumed};
    };
    prepare_in_order(entries, spool, options, stats, prepared, prepare,
                     [](PreparedDx10Entry& p, std::uint64_t base) {
                         for (auto& c : p.chunks) c.spool_offset += base;
                     });
    stats.spooled_bytes = spool.tell();

    // BSArch shares complete identical textures, not arbitrary independently
    // matching chunks. Require identical metadata, chunk layout, compression
    // representation and verified bytes, never only a hash.
    using TextureKey = std::vector<std::uint64_t>;
    std::map<TextureKey, std::vector<std::size_t>> texture_candidates;
    if (options.share)
        for (std::size_t i = 0; i < prepared.size(); ++i) {
            auto& p = prepared[i];
            TextureKey key{p.record.width, p.record.height,    p.record.num_mips, p.record.dxgi_format,
                           p.record.flags, p.record.tile_mode, p.chunks.size()};
            for (const auto& ch : p.chunks) {
                key.insert(key.end(), {ch.record.start_mip, ch.record.end_mip, ch.record.unpacked_size,
                                       ch.record.packed_size, ch.spool_size, ch.content_crc});
            }
            auto& candidates = texture_candidates[key];
            for (auto j : candidates) {
                const auto& q = prepared[j];
                bool same = true;
                for (std::size_t k = 0; k < p.chunks.size(); ++k) {
                    if (!spool_ranges_equal(spool, p.chunks[k].spool_offset, q.chunks[k].spool_offset,
                                            p.chunks[k].spool_size, options.io_buffer_size)) {
                        same = false;
                        break;
                    }
                }
                if (same) {
                    p.shared_with = j;
                    break;
                }
            }
            if (!p.shared_with) candidates.push_back(i);
        }

    std::uint64_t data_start = ba2_header_bytes(options.version);
    for (const auto& p : prepared) {
        const std::uint64_t record_bytes = 24u + 24u * p.chunks.size();
        if (record_bytes > std::numeric_limits<std::uint64_t>::max() - data_start)
            fail("DX10 record table size overflow");
        data_start += record_bytes;
    }
    std::uint64_t cursor = data_start;
    for (auto& p : prepared) {
        if (p.shared_with) {
            const auto& q = prepared[*p.shared_with];
            for (std::size_t i = 0; i < p.chunks.size(); ++i) {
                p.chunks[i].record.offset = q.chunks[i].record.offset;
                p.record.chunks[i].offset = q.chunks[i].record.offset;
            }
            continue;
        }
        for (std::size_t i = 0; i < p.chunks.size(); ++i) {
            p.chunks[i].record.offset = cursor;
            p.record.chunks[i].offset = cursor;
            if (p.chunks[i].spool_size > std::numeric_limits<std::uint64_t>::max() - cursor)
                fail("DX10 output offset overflow");
            cursor += p.chunks[i].spool_size;
        }
    }
    const std::uint64_t name_table = cursor;

    output.write("BTDX", 4);
    write_u32(output, options.version);
    output.write("DX10", 4);
    write_u32(output, static_cast<std::uint32_t>(prepared.size()));
    write_u64(output, name_table);
    write_ba2_extended_header(output, options.version);

    for (const auto& p : prepared) {
        write_u32(output, p.record.name_hash);
        char ext[4]{};
        std::memcpy(ext, p.record.extension.data(), std::min<std::size_t>(4, p.record.extension.size()));
        output.write(ext, sizeof(ext));
        write_u32(output, p.record.dir_hash);
        const std::uint8_t mod_and_chunks[2] = {0, static_cast<std::uint8_t>(p.chunks.size())};
        output.write(mod_and_chunks, sizeof(mod_and_chunks));
        write_u16(output, 24);
        write_u16(output, p.record.height);
        write_u16(output, p.record.width);
        const std::uint8_t meta[4] = {p.record.num_mips, p.record.dxgi_format, p.record.flags,
                                      p.record.tile_mode};
        output.write(meta, sizeof(meta));
        for (const auto& ch : p.chunks) {
            write_u64(output, ch.record.offset);
            write_u32(output, ch.record.packed_size);
            write_u32(output, ch.record.unpacked_size);
            write_u16(output, ch.record.start_mip);
            write_u16(output, ch.record.end_mip);
            write_u32(output, 0xBAADF00D);
        }
    }

    detail::ScratchBuffer<std::uint8_t> buffer(options.io_buffer_size);
    for (const auto& p : prepared) {
        if (p.shared_with) continue;
        for (const auto& ch : p.chunks) {
            spool.seek(ch.spool_offset);
            std::uint64_t remaining = ch.spool_size;
            while (remaining) {
                const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
                const auto got = spool.read(buffer.data(), want);
                if (got != want) fail("unexpected EOF in DX10 temporary spool");
                output.write(buffer.data(), got);
                remaining -= got;
            }
        }
    }

    cursor = name_table;
    for (const auto& p : prepared) {
        write_u16(output, static_cast<std::uint16_t>(p.table_name.size()));
        if (!p.table_name.empty()) output.write(p.table_name.data(), p.table_name.size());
        cursor += 2 + p.table_name.size();
    }
    stats.archive_bytes = cursor;
    output.finish();
    return stats;
}

GnrlWriteStats Ba2GnrlWriter::write(const std::vector<InputEntry>& entries, SequentialWriter& destination,
                                    const GnrlWriteOptions& options) {
    BufferedArchiveWriter output(destination);
    if (!supported_ba2_version(options.version)) fail("unsupported GNRL writer version");
    if (entries.size() > std::numeric_limits<std::uint32_t>::max()) fail("too many BA2 entries");
    if (options.io_buffer_size == 0 || options.io_buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid writer buffer size");
    if (options.zlib_level < Z_NO_COMPRESSION || options.zlib_level > Z_BEST_COMPRESSION)
        fail("invalid zlib compression level");
    validate_compression_backend(options);

    TempSpool spool;
    std::vector<PreparedEntry> prepared;
    prepared.reserve(entries.size());
    GnrlWriteStats stats;
    stats.entry_count = entries.size();

    auto prepare = [](const InputEntry& input, TempSpool& spool, const GnrlWriteOptions& options,
                      std::uint64_t base) -> std::pair<PreparedEntry, std::uint64_t> {
        if (!input.open) fail("input entry has no stream factory: " + input.path);
        if (input.declared_size > std::numeric_limits<std::uint32_t>::max())
            fail("individual GNRL member exceeds uint32 unpacked size: " + input.path);
        auto source = input.open();
        if (!source) fail("input stream factory returned null: " + input.path);
        PreparedEntry p;
        p.table_name = slash_to_forward(input.path);
        if (p.table_name.find('\0') != std::string::npos)
            fail("BA2 member name contains embedded NUL: " + input.path);
        if (p.table_name.size() > std::numeric_limits<std::uint16_t>::max())
            fail("BA2 member name exceeds uint16 length: " + input.path);
        const NameParts np = split_name(input.path);
        p.record.dir_hash = fo4_bscrc32(np.directory);
        p.record.name_hash = fo4_bscrc32(np.stem);
        p.record.extension = ascii_lower(np.extension);
        if (p.record.extension.size() > 4) p.record.extension.resize(4);
        p.spool_offset = spool.tell();
        std::uint64_t logical = 0;
        p.compressed = options.compress && input.compress;
        if (p.compressed)
            p.compressed = compress_selected(
                *source, spool, logical, p.content_crc, options,
                input.declared_size ? std::optional<std::uint64_t>(input.declared_size) : std::nullopt, base);
        else
            copy_raw(*source, spool, logical, p.content_crc, options.io_buffer_size, options.progress, base);
        p.spool_size = spool.tell() - p.spool_offset;
        if (logical > std::numeric_limits<std::uint32_t>::max())
            fail("individual GNRL member exceeds uint32 unpacked size: " + input.path);
        if (p.spool_size > std::numeric_limits<std::uint32_t>::max())
            fail("individual GNRL member exceeds uint32 stored size: " + input.path);
        if (input.declared_size != 0 && input.declared_size != logical)
            fail("input size changed while packing: " + input.path);
        p.record.unpacked_size = static_cast<std::uint32_t>(logical);
        p.record.packed_size = p.compressed ? static_cast<std::uint32_t>(p.spool_size) : 0;
        return {std::move(p), logical};
    };
    prepare_in_order(entries, spool, options, stats, prepared, prepare,
                     [](PreparedEntry& p, std::uint64_t base) { p.spool_offset += base; });
    stats.spooled_bytes = spool.tell();

    // Share byte-identical payloads. CRC/size are only a candidate index; every
    // match is verified byte-for-byte in the spool before offsets are shared.
    using ShareKey = std::tuple<bool, std::uint64_t, std::uint64_t, std::uint32_t>;
    std::map<ShareKey, std::vector<std::size_t>> share_candidates;
    if (options.share)
        for (std::size_t i = 0; i < prepared.size(); ++i) {
            auto& p = prepared[i];
            const ShareKey key{p.compressed, p.record.unpacked_size, p.spool_size, p.content_crc};
            auto& candidates = share_candidates[key];
            for (const std::size_t j : candidates) {
                const auto& q = prepared[j];
                if (spool_ranges_equal(spool, p.spool_offset, q.spool_offset, p.spool_size,
                                       options.io_buffer_size)) {
                    p.shared_with = j;
                    break;
                }
            }
            if (!p.shared_with) candidates.push_back(i);
        }

    const std::uint64_t data_start = ba2_header_bytes(options.version) + 36u * prepared.size();
    std::uint64_t cursor = data_start;
    for (std::size_t i = 0; i < prepared.size(); ++i) {
        auto& p = prepared[i];
        if (p.shared_with) {
            p.record.offset = prepared[*p.shared_with].record.offset;
            continue;
        }
        p.record.offset = cursor;
        if (p.spool_size > std::numeric_limits<std::uint64_t>::max() - cursor)
            fail("BA2 output offset overflow");
        cursor += p.spool_size;
    }
    const std::uint64_t name_table = cursor;

    output.write("BTDX", 4);
    write_u32(output, options.version);
    output.write("GNRL", 4);
    write_u32(output, static_cast<std::uint32_t>(prepared.size()));
    write_u64(output, name_table);
    write_ba2_extended_header(output, options.version);

    for (const auto& p : prepared) {
        write_u32(output, p.record.name_hash);
        char ext[4]{};
        std::memcpy(ext, p.record.extension.data(), std::min<std::size_t>(4, p.record.extension.size()));
        output.write(ext, sizeof(ext));
        write_u32(output, p.record.dir_hash);
        const std::uint8_t prefix[4] = {0, 1, 16, 0}; // modIndex, chunks, headerSize LE
        output.write(prefix, sizeof(prefix));
        write_u64(output, p.record.offset);
        write_u32(output, p.record.packed_size);
        write_u32(output, p.record.unpacked_size);
        write_u32(output, 0xBAADF00D);
    }

    detail::ScratchBuffer<std::uint8_t> buffer(options.io_buffer_size);
    for (const auto& p : prepared) {
        if (p.shared_with) continue;
        spool.seek(p.spool_offset);
        std::uint64_t remaining = p.spool_size;
        while (remaining) {
            const auto want = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, buffer.size()));
            const auto got = spool.read(buffer.data(), want);
            if (got != want) fail("unexpected EOF in temporary spool");
            output.write(buffer.data(), got);
            remaining -= got;
        }
    }

    for (const auto& p : prepared) {
        write_u16(output, static_cast<std::uint16_t>(p.table_name.size()));
        if (!p.table_name.empty()) output.write(p.table_name.data(), p.table_name.size());
        cursor += 2 + p.table_name.size();
    }
    stats.archive_bytes = cursor;
    output.finish();
    return stats;
}

namespace {
struct LegacyPrepared {
    std::string path, folder, name;
    std::uint64_t hash = 0, folder_hash = 0;
    std::uint64_t spool_offset = 0, spool_size = 0, offset = 0;
    std::uint32_t raw_size = 0, crc = 0;
    bool compressed = false;
    std::optional<std::size_t> shared;
};

std::string checked_legacy_path(std::string path) {
    path = ascii_lower(slash_to_backslash(std::move(path)));
    if (path.empty() || path.front() == '\\' || path.back() == '\\' || path.find(':') != std::string::npos ||
        path.find('\0') != std::string::npos)
        fail("invalid legacy archive member path");
    std::size_t pos = 0;
    for (;;) {
        const auto next = path.find('\\', pos);
        const auto part = path.substr(pos, next == std::string::npos ? next : next - pos);
        if (part.empty() || part == "." || part == "..") fail("invalid legacy path component");
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    if (path.size() > 65534) fail("legacy member path too long");
    return path;
}

// Format hash recurrences, independently checked against BSArch-generated
// directory records. These hashes are lookup keys, never integrity checks.
std::uint64_t tes3_hash(const std::string& p) {
    std::uint32_t lo = 0, hi = 0;
    const auto mid = p.size() / 2;
    for (std::size_t i = 0; i < mid; ++i)
        lo ^= std::uint32_t(static_cast<unsigned char>(p[i])) << ((i % 4) * 8);
    for (std::size_t i = mid; i < p.size(); ++i) {
        const auto v = std::uint32_t(static_cast<unsigned char>(p[i])) << (((i - mid) % 4) * 8);
        hi = std::rotr(hi ^ v, static_cast<int>(v & 31));
    }
    return (std::uint64_t(hi) << 32) | lo;
}

void legacy_share(TempSpool& spool, std::vector<LegacyPrepared>& p, bool share, std::size_t bufsize) {
    if (!share) return;
    std::map<std::tuple<bool, std::uint32_t, std::uint64_t, std::uint32_t>, std::vector<std::size_t>>
        candidates;
    for (std::size_t i = 0; i < p.size(); ++i) {
        auto& e = p[i];
        auto& v = candidates[{e.compressed, e.raw_size, e.spool_size, e.crc}];
        for (auto j : v)
            if (spool_ranges_equal(spool, e.spool_offset, p[j].spool_offset, e.spool_size, bufsize)) {
                e.shared = j;
                break;
            }
        if (!e.shared) v.push_back(i);
    }
}
void copy_legacy_spool(TempSpool& spool, const std::vector<LegacyPrepared>& p, SequentialWriter& out,
                       std::size_t bufsize) {
    detail::ScratchBuffer<std::uint8_t> buf(bufsize);
    for (const auto& e : p)
        if (!e.shared) {
            spool.seek(e.spool_offset);
            for (std::uint64_t left = e.spool_size; left;) {
                auto n = static_cast<std::size_t>(std::min<std::uint64_t>(left, buf.size()));
                if (spool.read(buf.data(), n) != n) fail("truncated legacy writer spool");
                out.write(buf.data(), n);
                left -= n;
            }
        }
}
void legacy_spool_u32(TempSpool& spool, std::uint32_t v) {
    const std::uint8_t b[4] = {std::uint8_t(v), std::uint8_t(v >> 8), std::uint8_t(v >> 16),
                               std::uint8_t(v >> 24)};
    spool.write(b, 4);
}
void legacy_limit(std::uint64_t size, std::uint64_t limit) {
    if (size > limit || size > std::numeric_limits<std::uint32_t>::max())
        fail("legacy archive exceeds configured size limit; split into separate archives");
}

bool compress_lz4_frame(SequentialReader& in, TempSpool& spool, std::uint64_t& logical, std::uint32_t& crc,
                        const BsaWriteOptions& opt, std::uint64_t base, std::uint64_t expected) {
#ifndef SEVENBSA_HAVE_LZ4
    (void)in;
    (void)spool;
    (void)logical;
    (void)crc;
    (void)opt;
    (void)base;
    (void)expected;
    fail("LZ4 frame encoder was not compiled in");
#else
    if (opt.lz4_level < 0 || opt.lz4_level > 12) fail("invalid LZ4 frame level");
    LZ4F_preferences_t pref{};
    constexpr std::size_t max_buffered = 4u << 20;
    pref.frameInfo.blockSizeID = expected <= (64u << 10)    ? LZ4F_max64KB
                                 : expected <= (256u << 10) ? LZ4F_max256KB
                                 : expected <= (1u << 20)   ? LZ4F_max1MB
                                                            : LZ4F_max4MB;
    pref.frameInfo.blockMode = LZ4F_blockIndependent;
    pref.compressionLevel = opt.lz4_level ? opt.lz4_level : 12;
    auto* ctx = codecs().lz4frame();
    // Both buffered and streaming auto modes use independent LZ4F blocks.
    // Encode a complete one-block frame using the upstream implementation,
    // so the level comparison includes its real stored-block behavior.
    auto frame_trial = [&](const std::uint8_t* raw, std::size_t size,
                           detail::ScratchBuffer<std::uint8_t>& packed, std::size_t bound) {
        auto encode = [&](std::uint8_t* output, int level) {
            pref.compressionLevel = level;
            std::size_t pos = 0;
            auto append = [&](std::size_t n) {
                if (LZ4F_isError(n) || n > bound - pos) fail("LZ4 frame encode failed");
                pos += n;
            };
            append(LZ4F_compressBegin(ctx, output, bound, &pref));
            append(LZ4F_compressUpdate(ctx, output + pos, bound - pos, raw, size, nullptr));
            append(LZ4F_compressEnd(ctx, output + pos, bound - pos, nullptr));
            return pos;
        };
        auto pos = encode(packed.data(), opt.lz4_level ? opt.lz4_level : 9);
        if (!opt.lz4_level) {
            // These writer preferences produce one independent block, a
            // seven-byte header, four-byte block size and four-byte endmark.
            // Check the emitted structure before applying the block proof.
            bool proven = false;
            if (pos >= 15 && packed.data()[4] == 0x60) {
                const auto* b = packed.data() + 7;
                const auto field = std::uint32_t(b[0]) | (std::uint32_t(b[1]) << 8) |
                                   (std::uint32_t(b[2]) << 16) | (std::uint32_t(b[3]) << 24);
                const auto block_size = field & 0x7fffffffu;
                if (block_size == pos - 15 && std::all_of(packed.data() + pos - 4, packed.data() + pos,
                                                          [](std::uint8_t x) { return x == 0; }))
                    proven = detail::lz4_proves_minimal(raw, size, block_size, true);
            }
            if (!proven) {
                detail::ScratchBuffer<std::uint8_t> trial(bound);
                const auto m = encode(trial.data(), 12);
                if (m < pos) {
                    packed = std::move(trial);
                    pos = m;
                }
                if (opt.progress) opt.progress(base + logical);
            }
        }
        return pos;
    };
    // Buffer known members up to 4 MiB; larger/unknown ones stream.
    if (expected && expected <= max_buffered) {
        const auto size = static_cast<std::size_t>(expected);
        detail::ScratchBuffer<std::uint8_t> raw(size);
        for (std::size_t done = 0; done < size;) {
            const auto want = std::min(opt.io_buffer_size, size - done);
            const auto n = in.read(raw.data() + done, want);
            if (!n || n > want) fail("input size changed while compressing LZ4 frame");
            done += n;
            if (opt.progress) opt.progress(base + done);
        }
        std::uint8_t extra;
        if (in.read(&extra, 1)) fail("input size changed while compressing LZ4 frame");
        logical = size;
        crc = payload_crc(0, raw.data(), size);
        pref.autoFlush = 1;
        const auto bound =
            LZ4F_compressBound(size, &pref) + LZ4F_compressBound(0, &pref) + LZ4F_HEADER_SIZE_MAX;
        detail::ScratchBuffer<std::uint8_t> packed(bound);
        auto pos = frame_trial(raw.data(), size, packed, bound);
        if (opt.store_if_larger && pos + 4 >= size) {
            spool.seek(spool.tell() - 4);
            spool.write(raw.data(), size);
            return false;
        }
        spool.write(packed.data(), pos);
        return true;
    }
    if (!opt.lz4_level) {
        return stream_adaptive(
            in, spool, logical, crc, opt.store_if_larger, 4, opt.io_buffer_size, true, opt.progress, base,
            [&](SequentialReader& source, TempSpool& target) {
                // The fixed encoder uses independent blocks of these same sizes.
                // Each complete trial has the same header and no block/content
                // checksum. Combine its block(s), not its header/endmark, into
                // ONE ordinary frame. Selecting the smaller per block cannot
                // increase the final frame size versus either fixed level.
                const auto block = expected ? max_buffered : std::size_t(64u << 10);
                pref.autoFlush = 1;
                const auto bound =
                    LZ4F_compressBound(block, &pref) + LZ4F_compressBound(0, &pref) + LZ4F_HEADER_SIZE_MAX;
                detail::ScratchBuffer<std::uint8_t> raw(block), packed(bound);
                std::array<std::uint8_t, 7> header{};
                bool started = false;
                crc = 0;
                for (;;) {
                    std::size_t got = 0;
                    while (got < block) {
                        const auto want = std::min(opt.io_buffer_size, block - got);
                        const auto n = source.read(raw.data() + got, want);
                        if (n > want) fail("invalid reader count");
                        if (!n) break;
                        crc = payload_crc(crc, raw.data() + got, n);
                        got += n;
                        logical += n;
                        if (opt.progress) opt.progress(base + logical);
                    }
                    if (!got && started) break;
                    const auto pos = frame_trial(raw.data(), got, packed, bound);
                    const auto* data = packed.data();
                    if (pos < 11 || data[0] != 4 || data[1] != 0x22 || data[2] != 0x4d || data[3] != 0x18 ||
                        data[4] != 0x60 ||
                        !std::all_of(data + pos - 4, data + pos, [](std::uint8_t x) { return x == 0; }))
                        fail("unexpected independent LZ4 frame structure");
                    if (!started) {
                        std::copy_n(data, header.size(), header.begin());
                        target.write(header.data(), header.size());
                        started = true;
                    } else if (!std::equal(header.begin(), header.end(), data))
                        fail("LZ4 frame header changed between blocks");
                    if (pos > 11) target.write(data + 7, pos - 11);
                    if (got < block) break;
                }
                const std::uint8_t endmark[4] = {};
                target.write(endmark, sizeof(endmark));
            });
    }
    return stream_adaptive(
        in, spool, logical, crc, opt.store_if_larger, 4, opt.io_buffer_size, true, opt.progress, base,
        [&](SequentialReader& source, TempSpool& target) {
            const auto step = std::min<std::size_t>(opt.io_buffer_size, expected ? max_buffered : 64u << 10);
            detail::ScratchBuffer<std::uint8_t> inbuf(step),
                outbuf(std::max<std::size_t>(LZ4F_compressBound(step, &pref), LZ4F_compressBound(0, &pref)) +
                       LZ4F_HEADER_SIZE_MAX);
            auto emit = [&](std::size_t n) {
                if (LZ4F_isError(n)) fail("LZ4 frame encode failed");
                target.write(outbuf.data(), n);
            };
            emit(LZ4F_compressBegin(ctx, outbuf.data(), outbuf.size(), &pref));
            crc = std::uint32_t{0};
            for (;;) {
                auto n = source.read(inbuf.data(), inbuf.size());
                if (n > inbuf.size()) fail("invalid reader count");
                if (!n) break;
                logical += n;
                crc = payload_crc(crc, inbuf.data(), n);
                if (opt.progress) opt.progress(base + logical);
                emit(LZ4F_compressUpdate(ctx, outbuf.data(), outbuf.size(), inbuf.data(), n, nullptr));
            }
            emit(LZ4F_compressEnd(ctx, outbuf.data(), outbuf.size(), nullptr));
        });
#endif
}

// BSArch's default file category selection is directory-first, with
// extension fallback. TES4 additionally sets the XML bit independent
// of category; v104 combines sound and voice category flags.
std::uint32_t legacy_file_flag(std::uint32_t version, std::string_view path) {
    const auto slash = path.find('\\');
    const auto root = slash == std::string_view::npos ? std::string_view{} : path.substr(0, slash);
    const auto dot = path.find_last_of('.');
    const auto sep = path.find_last_of('\\');
    const auto ext = (dot == std::string_view::npos || (sep != std::string_view::npos && dot < sep))
                         ? std::string_view{}
                         : path.substr(dot);
    const std::uint32_t audio = version == 104 ? 24u : 16u;
    const std::uint32_t fallback = version == 105 ? 0u : 256u;
    std::uint32_t flag = 0;
    if (root == "meshes")
        flag = 1;
    else if (root == "textures")
        flag = 2;
    else if (root == "sound") {
        if (version == 104)
            flag = 24;
        else
            flag = path.starts_with("sound\\voice\\") ? 16 : 8;
    } else if (root == "menus")
        flag = version == 103 ? 32 : 0;
    else if (root == "fonts")
        flag = version == 103 ? 128 : 0;
    else if (root == "trees")
        flag = 64;
    else if (root == "lodsettings")
        flag = 1 | fallback;
    else if (ext == ".nif" || ext == ".kf" || ext == ".hkx")
        flag = 1;
    else if (ext == ".dds" || ext == ".tga" || ext == ".png")
        flag = 2;
    else if (ext == ".wav" || ext == ".mp3" || ext == ".xwm" || ext == ".ogg" || ext == ".fuz" ||
             ext == ".lip")
        flag = audio;
    else if (ext == ".spt")
        flag = 64;
    else if (ext == ".xml")
        flag = version == 103 ? 32 : 0;
    else if (ext == ".fnt" || ext == ".tex")
        flag = version == 103 ? 128 : 0;
    else
        flag = fallback;
    if (version == 103 && ext == ".xml") flag |= 4;
    return flag;
}
} // namespace

GnrlWriteStats Tes3Writer::write(const std::vector<InputEntry>& inputs, SequentialWriter& destination,
                                 const Tes3WriteOptions& opt) {
    BufferedArchiveWriter out(destination);
    if (inputs.size() > 10'000'000u || !opt.io_buffer_size ||
        opt.io_buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid TES3 writer limits");
    TempSpool spool;
    std::vector<LegacyPrepared> p;
    p.reserve(inputs.size());
    GnrlWriteStats stats;
    stats.entry_count = inputs.size();
    std::set<std::string> paths;
    auto prepare = [](const InputEntry& in, TempSpool& spool, const Tes3WriteOptions& opt,
                      std::uint64_t base) -> std::pair<LegacyPrepared, std::uint64_t> {
        LegacyPrepared e;
        e.path = checked_legacy_path(in.path);
        e.hash = tes3_hash(e.path);
        if (!in.open) fail("missing input stream");
        auto r = in.open();
        if (!r) fail("missing input stream");
        e.spool_offset = spool.tell();
        std::uint64_t n = 0;
        copy_raw(*r, spool, n, e.crc, opt.io_buffer_size, opt.progress, base);
        if (n > std::numeric_limits<std::uint32_t>::max() || (in.declared_size && n != in.declared_size))
            fail("TES3 input size mismatch");
        e.raw_size = static_cast<std::uint32_t>(n);
        e.spool_size = n;
        return {std::move(e), n};
    };
    prepare_in_order(inputs, spool, opt, stats, p, prepare,
                     [](LegacyPrepared& e, std::uint64_t base) { e.spool_offset += base; });
    for (const auto& e : p) {
        if (!paths.insert(e.path).second) fail("duplicate legacy archive path");
    }
    stats.spooled_bytes = spool.tell();
    legacy_share(spool, p, opt.share, opt.io_buffer_size);
    std::uint64_t names = 0;
    for (const auto& e : p) names += e.path.size() + 1;
    const auto hashstart = 12ull + 12ull * p.size() + names;
    const auto datastart = hashstart + 8ull * p.size();
    std::uint64_t cursor = 0;
    for (std::size_t i = 0; i < p.size(); ++i) {
        auto& e = p[i];
        if (e.shared)
            e.offset = p[*e.shared].offset;
        else {
            e.offset = cursor;
            cursor += e.spool_size;
        }
    }
    legacy_limit(datastart + cursor, opt.max_archive_bytes);
    std::vector<std::size_t> order(p.size());
    for (std::size_t i = 0; i < p.size(); ++i) order[i] = i;
    std::sort(order.begin(), order.end(), [&](auto a, auto b) {
        return std::tuple(std::uint32_t(p[a].hash), std::uint32_t(p[a].hash >> 32), p[a].path) <
               std::tuple(std::uint32_t(p[b].hash), std::uint32_t(p[b].hash >> 32), p[b].path);
    });
    write_u32(out, 0x100);
    write_u32(out, static_cast<std::uint32_t>(hashstart - 12));
    write_u32(out, static_cast<std::uint32_t>(p.size()));
    for (auto i : order) {
        write_u32(out, p[i].raw_size);
        write_u32(out, static_cast<std::uint32_t>(p[i].offset));
    }
    std::uint32_t nameoff = 0;
    for (auto i : order) {
        write_u32(out, nameoff);
        nameoff += static_cast<std::uint32_t>(p[i].path.size() + 1);
    }
    for (auto i : order) out.write(p[i].path.c_str(), p[i].path.size() + 1);
    for (auto i : order) write_u64(out, p[i].hash);
    copy_legacy_spool(spool, p, out, opt.io_buffer_size);
    stats.archive_bytes = datastart + cursor;
    out.finish();
    return stats;
}

GnrlWriteStats BsaWriter::write(const std::vector<InputEntry>& inputs, SequentialWriter& destination,
                                const BsaWriteOptions& opt) {
    BufferedArchiveWriter out(destination);
    if (opt.version != 103 && opt.version != 104 && opt.version != 105)
        fail("unsupported TES4 BSA writer version");
    if (inputs.size() > 10'000'000u || !opt.io_buffer_size ||
        opt.io_buffer_size > std::numeric_limits<uInt>::max())
        fail("invalid BSA writer limits");
    if (opt.zlib_level < 0 || opt.zlib_level > 9) fail("invalid BSA zlib level");
    if (opt.version == 105 && opt.compress && opt.use_libdeflate)
        fail("SSE compression requires LZ4 frame, not libdeflate");
    if (opt.version != 105) validate_compression_backend(opt);
    // BSArch's explicit nonzero -af forces names and clears embedded-name bit.
    // 0 selects defaults; compression bit in a custom flag controls the XOR.
    std::uint32_t flags = opt.archive_flags.value_or(0);
    if (!flags)
        flags = (opt.version == 103 ? 0x693u : 0x93u) | (opt.compress ? 4u : 0u);
    else
        flags = (flags | 3u) & ~0x100u;
    const bool default_compressed = (flags & 4u) != 0;
    std::uint32_t file_flags = 0;
    TempSpool spool;
    std::vector<LegacyPrepared> p;
    p.reserve(inputs.size());
    std::set<std::string> paths;
    GnrlWriteStats stats;
    stats.entry_count = inputs.size();
    auto prepare = [](const InputEntry& in, TempSpool& spool, const BsaWriteOptions& opt,
                      std::uint64_t base) -> std::pair<LegacyPrepared, std::uint64_t> {
        LegacyPrepared e;
        e.path = checked_legacy_path(in.path);
        const auto sep = e.path.find_last_of('\\');
        e.folder = sep == std::string::npos ? "" : e.path.substr(0, sep);
        e.name = sep == std::string::npos ? e.path : e.path.substr(sep + 1);
        if (e.folder.size() > 254 || e.name.size() > 255) fail("BSA folder/file name too long");
        e.folder_hash = detail::tes4_hash(e.folder, {}, opt.version == 103);
        const auto dot = e.name.find_last_of('.');
        const auto stem = dot == std::string::npos ? e.name : e.name.substr(0, dot);
        const auto ext = dot == std::string::npos ? std::string{} : e.name.substr(dot);
        e.hash = detail::tes4_hash(stem, ext, opt.version == 103);
        if (!in.open) fail("missing input stream");
        auto r = in.open();
        if (!r) fail("missing input stream");
        e.spool_offset = spool.tell();
        e.compressed = opt.compress && in.compress;
        std::uint64_t n = 0;
        if (e.compressed) {
            legacy_spool_u32(spool, 0);
            if (opt.version == 105)
                e.compressed = compress_lz4_frame(*r, spool, n, e.crc, opt, base, in.declared_size);
            else
                e.compressed = compress_selected(
                    *r, spool, n, e.crc, opt,
                    in.declared_size ? std::optional<std::uint64_t>(in.declared_size) : std::nullopt, base,
                    4);
        } else
            copy_raw(*r, spool, n, e.crc, opt.io_buffer_size, opt.progress, base);
        const auto end = spool.tell();
        if (n > std::numeric_limits<std::uint32_t>::max() || (in.declared_size && n != in.declared_size))
            fail("BSA input size mismatch");
        e.raw_size = static_cast<std::uint32_t>(n);
        e.spool_size = end - e.spool_offset;
        if (e.spool_size > 0x3fffffffu) fail("BSA member exceeds 30-bit stored size");
        if (e.compressed) {
            spool.seek(e.spool_offset);
            legacy_spool_u32(spool, e.raw_size);
            spool.seek(end);
        }
        return {std::move(e), n};
    };
    prepare_in_order(inputs, spool, opt, stats, p, prepare,
                     [](LegacyPrepared& e, std::uint64_t base) { e.spool_offset += base; });
    for (const auto& e : p) {
        if (!paths.insert(e.path).second) fail("duplicate legacy archive path");
        file_flags |= legacy_file_flag(opt.version, e.path);
    }
    if (opt.file_flags && *opt.file_flags) file_flags = *opt.file_flags;
    stats.spooled_bytes = spool.tell();
    legacy_share(spool, p, opt.share, opt.io_buffer_size);
    // The engine binary searches folder and file hashes. Do not rely on input order.
    struct Folder {
        std::uint64_t hash;
        std::string name;
        std::vector<std::size_t> files;
        std::uint64_t offset = 0;
    };
    std::map<std::pair<std::uint64_t, std::string>, std::vector<std::size_t>> groups;
    for (std::size_t i = 0; i < p.size(); ++i) groups[{p[i].folder_hash, p[i].folder}].push_back(i);
    std::vector<Folder> folders;
    std::uint64_t foldernames = 0, filenames = 0;
    for (auto& [key, indices] : groups) {
        std::sort(indices.begin(), indices.end(), [&](auto a, auto b) {
            return std::tie(p[a].hash, p[a].name) < std::tie(p[b].hash, p[b].name);
        });
        foldernames += key.second.size() + 1;
        for (auto i : indices) filenames += p[i].name.size() + 1;
        folders.push_back({key.first, key.second, std::move(indices), 0});
    }
    std::uint64_t cursor = 36ull + (opt.version == 105 ? 24ull : 16ull) * folders.size();
    for (auto& f : folders) {
        f.offset = cursor + filenames;
        cursor += f.name.size() + 2 + 16ull * f.files.size();
    }
    cursor += filenames;
    for (std::size_t i = 0; i < p.size(); ++i) {
        auto& e = p[i];
        if (e.shared)
            e.offset = p[*e.shared].offset;
        else {
            e.offset = cursor;
            cursor += e.spool_size;
        }
    }
    legacy_limit(cursor, opt.max_archive_bytes);
    out.write("BSA\0", 4);
    write_u32(out, opt.version);
    write_u32(out, 36);
    write_u32(out, flags);
    write_u32(out, static_cast<std::uint32_t>(folders.size()));
    write_u32(out, static_cast<std::uint32_t>(p.size()));
    write_u32(out, static_cast<std::uint32_t>(foldernames));
    write_u32(out, static_cast<std::uint32_t>(filenames));
    write_u32(out, file_flags);
    for (const auto& f : folders) {
        write_u64(out, f.hash);
        write_u32(out, static_cast<std::uint32_t>(f.files.size()));
        if (opt.version == 105) {
            write_u32(out, 0);
            write_u64(out, f.offset);
        } else
            write_u32(out, static_cast<std::uint32_t>(f.offset));
    }
    for (const auto& f : folders) {
        const auto len = static_cast<std::uint8_t>(f.name.size() + 1);
        out.write(&len, 1);
        out.write(f.name.c_str(), len);
        for (auto i : f.files) {
            const auto& e = p[i];
            write_u64(out, e.hash);
            write_u32(out, static_cast<std::uint32_t>(e.spool_size) |
                               (e.compressed != default_compressed ? 0x40000000u : 0));
            write_u32(out, static_cast<std::uint32_t>(e.offset));
        }
    }
    for (const auto& f : folders)
        for (auto i : f.files) out.write(p[i].name.c_str(), p[i].name.size() + 1);
    copy_legacy_spool(spool, p, out, opt.io_buffer_size);
    stats.archive_bytes = cursor;
    out.finish();
    return stats;
}

} // namespace sevenbsa
