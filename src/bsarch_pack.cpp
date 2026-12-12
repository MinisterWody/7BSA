// BSArch-identical packing; see bsarch_pack.hpp. The steps follow BSArch v1.1 (xEdit:
// BSArch.dpr, Core/wbBSArchive.pas, Core/wbCompression.pas, Core/wbHash.pas) when it runs with
// -mt:no. Comments name the BSArch routine each step reproduces.

#include "bsarch_pack.hpp"

#include "bsarch_dds.hpp"
#include "sha256.hpp"

// Unmodified codec libraries, the same versions BSArch links; their symbols carry a bsarch_ prefix.
#include "../third_party/upstream/bsarch_prefix.h"
#include "../third_party/upstream/libdeflate-1.24/libdeflate.h"
#include "../third_party/upstream/lz4-1.10.0/lib/lz4frame.h"
#include "../third_party/upstream/lz4-1.10.0/lib/lz4hc.h"
#include "../third_party/upstream/lz4-1.10.0/lib/xxhash.h"
#include <zlib.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <exception>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <tuple>
#include <utility>

#ifdef _WIN32
#include <windows.h>
#else
#include <cstdio>
#endif

namespace sevenbsa::bsarch {
namespace {

using Bytes = std::vector<std::uint8_t>;
namespace dds = bsarch_dds;

[[noreturn]] void fail(const std::string& message) {
    throw std::runtime_error(message);
}

// --- Names -----------------------------------------------------------------------------------------

// Delphi's LowerCase: ASCII letters only.
std::string lower_ascii(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}
bool ends_with_ci(const std::string& s, const char* suffix) {
    const std::size_t n = std::strlen(suffix);
    return s.size() >= n && lower_ascii(s.substr(s.size() - n)) == suffix;
}
bool starts_with_ci(const std::string& s, const std::string& prefix) {
    return s.size() >= prefix.size() && lower_ascii(s.substr(0, prefix.size())) == lower_ascii(prefix);
}
// TwbAsset.SplitDirName on a name whose separators are already '\'.
void split_dir_name(const std::string& name, std::string& dir, std::string& file) {
    const auto p = name.rfind('\\');
    if (p == std::string::npos) {
        dir.clear();
        file = name;
    } else {
        dir = name.substr(0, p);
        file = name.substr(p + 1);
    }
}
// TwbCustomBSArchive.IsTextureName / IsCubemapName
bool is_texture_name(const std::string& n) {
    return ends_with_ci(n, ".dds") || ends_with_ci(n, ".ddx");
}
bool is_cubemap_name(const std::string& n) {
    return lower_ascii(n).find("_e.dd") != std::string::npos;
}

// --- Asset types (TwbAsset.cBSAssets, in BSArch's order) -------------------------------------------

enum class Asset {
    None,
    Mesh,
    Texture,
    Material,
    Geometry,
    Sound,
    Voice,
    Music,
    Script,
    Source,
    SourceSSE,
    Strings,
    SpeedTree,
    Video,
    LODSettings,
    DistantLOD,
    Interface,
    Program,
    Menus,
    Font,
    Facegen,
    LSData,
    Shaders,
    ShadersFX,
    Grass,
    PreVis,
    Seq,
    DialogueViews,
    BookArt,
    Icon,
    Splash
};
struct AssetDesc {
    Asset type;
    const char* root;
    std::vector<const char*> ext;
};
const std::vector<AssetDesc>& assets() {
    static const std::vector<AssetDesc> table = {
        {Asset::Mesh,
         "meshes",
         {".nif", ".kf", ".kfm", ".egm", ".egt", ".tri", ".psa", ".hkt", ".hkx", ".ssf", ".btr", ".bto",
          ".btt", ".dtl"}},
        {Asset::Texture, "textures", {".dds", ".tga", ".png"}},
        {Asset::Material, "materials", {".bgsm", ".bgem"}},
        {Asset::Geometry, "geometries", {".mesh"}},
        {Asset::Voice, "sound\\voice", {".lip", ".wav", ".xwm", ".mp3", ".ogg", ".fuz"}},
        {Asset::Sound, "sound", {".wav", ".xwm", ".ogg"}},
        {Asset::Music, "music", {".xwm", ".mp3"}},
        {Asset::Source, "scripts\\source", {".psc"}},
        {Asset::SourceSSE, "source\\scripts", {".psc"}},
        {Asset::Script, "scripts", {".pex", ".psc"}},
        {Asset::Strings, "strings", {".strings", ".ilstrings", ".dlstrings"}},
        {Asset::SpeedTree, "trees", {".spt"}},
        {Asset::Video, "video", {".bik", ".bk2"}},
        {Asset::LODSettings, "lodsettings", {".lodsettings", ".dlodsettings", ".lod"}},
        {Asset::DistantLOD, "distantlod", {".cmp", ".lod"}},
        {Asset::Interface, "interface", {".swf", ".png", ".txt"}},
        {Asset::Program, "programs", {".swf"}},
        {Asset::Menus, "menus", {".xml", ".htm", ".txt", ".scc", ".bat"}},
        {Asset::Font, "fonts", {".fnt", ".tex"}},
        {Asset::Facegen, "facegen", {".ctl"}},
        {Asset::LSData, "lsdata", {".dat"}},
        {Asset::Shaders, "shaders", {".sdp"}},
        {Asset::ShadersFX, "shadersfx", {".fxp"}},
        {Asset::Grass, "grass", {".gid"}},
        {Asset::PreVis, "vis", {".uvd"}},
        {Asset::Seq, "seq", {".seq"}},
        {Asset::DialogueViews, "dialogueviews", {".xml"}},
        {Asset::BookArt, "bookart", {".dds", ".tga"}},
        {Asset::Icon, "icons", {".dds", ".tga"}},
        {Asset::Splash, "splash", {".dds", ".tga"}},
    };
    return table;
}
// TwbAsset.AssetTypeByFolder
Asset asset_by_folder(const std::string& name) {
    for (const auto& a : assets())
        if (lower_ascii(name) == a.root || starts_with_ci(name, std::string(a.root) + "\\")) return a.type;
    return Asset::None;
}
// TwbAsset.AssetTypeByExtension: the text from the last '.' of the whole path.
Asset asset_by_extension(const std::string& name) {
    const auto dot = name.rfind('.');
    if (dot == std::string::npos) return Asset::None;
    const auto ext = lower_ascii(name.substr(dot));
    for (const auto& a : assets())
        for (const char* e : a.ext)
            if (ext == e) return a.type;
    return Asset::None;
}
// TwbAsset.DoNotCompress: sound, voice, music and strings stay uncompressed, except .fuz and .hkx.
bool do_not_compress(const std::string& name) {
    const auto t = asset_by_folder(name);
    return (t == Asset::Sound || t == Asset::Voice || t == Asset::Music || t == Asset::Strings) &&
           !ends_with_ci(name, ".fuz") && !ends_with_ci(name, ".hkx");
}

// --- Flags (TwbCustomBSArchive.DetectFlags) ---------------------------------------------------------

constexpr std::uint32_t ARCHIVE_PATHNAMES = 0x1, ARCHIVE_FILENAMES = 0x2, ARCHIVE_COMPRESS = 0x4,
                        ARCHIVE_RETAINNAME = 0x10, ARCHIVE_STARTUPSTR = 0x80, ARCHIVE_EMBEDNAME = 0x100,
                        ARCHIVE_XMEM = 0x200, ARCHIVE_UNKNOWN10 = 0x400,
                        ARCHIVE_DEFAULT = ARCHIVE_PATHNAMES | ARCHIVE_FILENAMES;
constexpr std::uint32_t FILE_MESHES = 0x1, FILE_TEXTURES = 0x2, FILE_MENUS = 0x4, FILE_SOUNDS = 0x8,
                        FILE_VOICES = 0x10, FILE_SHADERS = 0x20, FILE_TREES = 0x40, FILE_FONTS = 0x80,
                        FILE_MISC = 0x100;
constexpr std::uint32_t FILE_SIZE_COMPRESS = 0x40000000;
constexpr std::int64_t BSA_MAX_OFFSET = 0x7FFFFFFF; // High(Integer): BSArch's BSA split size

struct Flags {
    std::uint32_t archive = 0, file = 0;
    bool textures_only = false;
};
Flags detect_flags(ArchiveType type, const std::vector<std::string>& names,
                   const std::vector<bool>& compress) {
    Flags f;
    f.archive = ARCHIVE_DEFAULT;
    if (type == ArchiveType::TES4) f.archive |= ARCHIVE_EMBEDNAME | ARCHIVE_XMEM | ARCHIVE_UNKNOWN10;
    f.textures_only = !names.empty();
    for (const auto& n : names) {
        if (!is_texture_name(n)) f.textures_only = false;
        auto t = asset_by_folder(n);
        if (t == Asset::None) t = asset_by_extension(n);
        switch (t) {
        case Asset::Mesh:
            f.file |= FILE_MESHES;
            break;
        case Asset::Texture:
            f.file |= FILE_TEXTURES;
            break;
        case Asset::Sound:
            f.file |= FILE_SOUNDS;
            break;
        case Asset::Voice:
            f.file |= FILE_VOICES;
            break;
        case Asset::SpeedTree:
            f.file |= FILE_TREES;
            break;
        case Asset::Font:
            f.file |= FILE_FONTS;
            break;
        case Asset::Menus:
            f.file |= FILE_SHADERS;
            break;
        case Asset::DistantLOD:
        case Asset::LODSettings:
            f.file |= FILE_MESHES | FILE_MISC;
            break;
        default:
            f.file |= FILE_MISC;
            break;
        }
        if (type == ArchiveType::FO3 && (t == Asset::Sound || t == Asset::Voice))
            f.file |= FILE_SOUNDS | FILE_VOICES;
        if (type == ArchiveType::TES4 && ends_with_ci(n, ".xml")) f.file |= FILE_MENUS;
        if (t == Asset::Script) f.archive |= ARCHIVE_RETAINNAME;
    }
    if (type != ArchiveType::TES4) f.file &= ~(FILE_MENUS | FILE_SHADERS | FILE_FONTS);
    if (type == ArchiveType::SSE) f.file &= ~FILE_MISC;
    if (f.textures_only) f.archive |= ARCHIVE_EMBEDNAME;
    if (f.file & FILE_MESHES) f.archive |= ARCHIVE_STARTUPSTR;
    if (f.file & FILE_SOUNDS) f.archive |= ARCHIVE_RETAINNAME;
    for (bool c : compress)
        if (c) {
            f.archive |= ARCHIVE_COMPRESS;
            break;
        }
    return f;
}

// --- Hashes (wbHash.pas) ------------------------------------------------------------------------------

// TwbHash.TES3, on the lower-cased name.
std::uint64_t tes3_hash(const std::string& lowered) {
    const std::size_t len = lowered.size(), half = len / 2;
    std::uint32_t sum = 0, off = 0;
    for (std::size_t i = 0; i < half; ++i) {
        sum ^= std::uint32_t(std::uint8_t(lowered[i])) << (off & 0x1F);
        off += 8;
    }
    const std::uint32_t low = sum;
    sum = 0;
    off = 0;
    for (std::size_t i = half; i < len; ++i) {
        const std::uint32_t temp = std::uint32_t(std::uint8_t(lowered[i])) << (off & 0x1F);
        sum ^= temp;
        const std::uint32_t n = temp & 0x1F;
        if (n) sum = (sum >> n) | (sum << (32 - n)); // Delphi shifts count modulo 32: n = 0 keeps sum
        off += 8;
    }
    return std::uint64_t(low) | (std::uint64_t(sum) << 32);
}

// TwbHash._TES4: TES4 (Oblivion) rolls signed bytes, the later games unsigned ones.
std::uint64_t tes4_hash(const std::string& text, bool has_extension, bool signed_bytes) {
    std::string s, e;
    const auto dot = text.rfind('.');
    if (has_extension && dot != std::string::npos) {
        s = lower_ascii(text.substr(0, dot));
        e = lower_ascii(text.substr(dot));
    } else {
        s = lower_ascii(text);
    }
    const std::size_t l = s.size();
    std::uint8_t lo[4] = {0, 0, 0, 0};
    if (l > 0) lo[0] = std::uint8_t(s[l - 1]);
    if (l > 2) lo[1] = std::uint8_t(s[l - 2]);
    lo[2] = std::uint8_t(l);
    if (l > 0) lo[3] = std::uint8_t(s[0]);
    std::uint64_t result = std::uint64_t(lo[0]) | (std::uint64_t(lo[1]) << 8) | (std::uint64_t(lo[2]) << 16) |
                           (std::uint64_t(lo[3]) << 24);
    if (e == ".kf")
        result |= 0x80;
    else if (e == ".nif")
        result |= 0x8000;
    else if (e == ".dds")
        result |= 0x8080;
    else if (e == ".wav")
        result |= 0x80000000u;
    auto roll = [&](const std::string& str, std::size_t from, std::size_t to) { // [from, to)
        std::uint32_t h = 0;
        for (std::size_t i = from; i < to; ++i) {
            const std::uint8_t c = std::uint8_t(str[i]);
            h = c + (h << 6) + (h << 16) - h;
            if (signed_bytes && c > 127) h -= 256;
        }
        return h;
    };
    result += std::uint64_t(l >= 4 ? roll(s, 1, l - 2) : 0) << 32;
    result += std::uint64_t(roll(e, 0, e.size())) << 32;
    return result;
}

// TwbHash.FO4 = TwbHash.BSCRC32 of the lower-cased text.
std::uint32_t fo4_hash(const std::string& text) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t crc = 0;
    for (char ch : lower_ascii(text))
        crc = (crc >> 8) ^ table[(crc ^ std::uint8_t(ch == '/' ? '\\' : ch)) & 0xFF];
    return crc;
}

// --- Codecs (wbCompression.pas) ---------------------------------------------------------------------

constexpr std::size_t LIBDEFLATE_MAX_DATASIZE = 8u << 20; // libdeflate up to this size, zlib above
constexpr int LIBDEFLATE_LEVEL = 12;
constexpr int ZLIB_LEVEL = 9;
constexpr int LZ4_LEVEL = 12; // LZ4HC_CLEVEL_MAX

// One per worker thread: BSArch allocates a compressor per call; reusing one gives the same output.
struct CodecState {
    libdeflate_compressor* deflate = nullptr;
    std::array<libdeflate_compressor*, 13> levels{}; // PackOptions::effort candidates, by level
    CodecState() = default;
    CodecState(const CodecState&) = delete;
    CodecState& operator=(const CodecState&) = delete;
    ~CodecState() {
        if (deflate) libdeflate_free_compressor(deflate);
        for (auto* c : levels)
            if (c) libdeflate_free_compressor(c);
    }
};

Bytes compress_zlib(CodecState& st, const std::uint8_t* src, std::size_t size) {
    static const std::uint8_t empty = 0;
    if (!src) src = &empty;
    Bytes out;
    if (size <= LIBDEFLATE_MAX_DATASIZE) { // LibDeflateCompress
        if (!st.deflate) st.deflate = libdeflate_alloc_compressor(LIBDEFLATE_LEVEL);
        if (!st.deflate) throw std::bad_alloc();
        out.resize(libdeflate_zlib_compress_bound(st.deflate, size));
        const auto n = libdeflate_zlib_compress(st.deflate, src, size, out.data(), out.size());
        if (!n) fail("LibDeflate error: Compression failed");
        out.resize(n);
    } else { // ZLibCompress
        if (size > std::numeric_limits<uLong>::max()) fail("ZLib error: input too large");
        uLongf n = compressBound(uLong(size));
        out.resize(n);
        const int r = compress2(out.data(), &n, src, uLong(size), ZLIB_LEVEL);
        if (r == Z_MEM_ERROR) throw std::bad_alloc();
        if (r != Z_OK) fail("ZLib error " + std::to_string(r));
        out.resize(n);
    }
    return out;
}

Bytes compress_lz4(const std::uint8_t* src, std::size_t size) { // LZ4Compress
    if (size > std::size_t(LZ4_MAX_INPUT_SIZE)) fail("LZ4 error: input too large");
    Bytes out(std::size_t(LZ4_compressBound(int(size))) + 1);
    // BSArch points an empty input at the output buffer (LZ4_compress_HC needs a valid pointer).
    const char* in = size ? reinterpret_cast<const char*>(src) : reinterpret_cast<const char*>(out.data());
    const int n = LZ4_compress_HC(in, reinterpret_cast<char*>(out.data()), int(size),
                                  LZ4_compressBound(int(size)), LZ4_LEVEL);
    if (n <= 0) fail("LZ4 error: Compression failed");
    out.resize(std::size_t(n));
    return out;
}

Bytes compress_lz4f(const std::uint8_t* src, std::size_t size) { // LZ4FCompress
    LZ4F_preferences_t prefs;
    std::memset(&prefs, 0, sizeof(prefs));
    prefs.compressionLevel = LZ4_LEVEL;
    prefs.autoFlush = 1;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.frameInfo.blockSizeID = LZ4F_max4MB;
    static const std::uint8_t empty = 0;
    Bytes out(LZ4F_compressFrameBound(size, &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), size ? src : &empty, size, &prefs);
    if (LZ4F_isError(n)) fail(std::string("LZ4F compression error: ") + LZ4F_getErrorName(n));
    out.resize(n);
    return out;
}

// --- More compression (PackOptions::effort) ------------------------------------------------------------
// Other encodings of the same codec, for Add to Archive levels 6-9. Each returns a complete stream the
// game decodes exactly like BSArch's, or nothing when the encoder fails.

Bytes deflate_with_libdeflate(CodecState& st, int level, const std::uint8_t* src, std::size_t size) {
    auto*& c = st.levels.at(std::size_t(level));
    if (!c) c = libdeflate_alloc_compressor(level);
    if (!c) throw std::bad_alloc();
    Bytes out(libdeflate_zlib_compress_bound(c, size));
    const auto n = libdeflate_zlib_compress(c, src, size, out.data(), out.size());
    out.resize(n);
    return out;
}

Bytes deflate_with_zlib(int level, int mem_level, int strategy, const std::uint8_t* src, std::size_t size) {
    if (size > std::numeric_limits<uInt>::max()) return {};
    z_stream z{};
    if (deflateInit2(&z, level, Z_DEFLATED, 15, mem_level, strategy) != Z_OK) throw std::bad_alloc();
    Bytes out(deflateBound(&z, uLong(size)));
    z.next_in = const_cast<Bytef*>(src);
    z.avail_in = uInt(size);
    z.next_out = out.data();
    z.avail_out = uInt(std::min<std::size_t>(out.size(), std::numeric_limits<uInt>::max()));
    const int r = deflate(&z, Z_FINISH);
    const auto n = std::size_t(z.total_out);
    deflateEnd(&z);
    if (r != Z_STREAM_END) return {};
    out.resize(n);
    return out;
}

Bytes lz4_with(int level, const std::uint8_t* src, std::size_t size) {
    if (!size || size > std::size_t(LZ4_MAX_INPUT_SIZE)) return {};
    Bytes out(static_cast<std::size_t>(LZ4_compressBound(int(size))));
    const int n = LZ4_compress_HC(reinterpret_cast<const char*>(src), reinterpret_cast<char*>(out.data()),
                                  int(size), int(out.size()), level);
    if (n <= 0) return {};
    out.resize(std::size_t(n));
    return out;
}

Bytes lz4f_with(int level, const std::uint8_t* src, std::size_t size) {
    LZ4F_preferences_t prefs; // BSArch's frame settings, another level
    std::memset(&prefs, 0, sizeof(prefs));
    prefs.compressionLevel = level;
    prefs.autoFlush = 1;
    prefs.frameInfo.blockMode = LZ4F_blockIndependent;
    prefs.frameInfo.blockSizeID = LZ4F_max4MB;
    static const std::uint8_t empty = 0;
    Bytes out(LZ4F_compressFrameBound(size, &prefs));
    const auto n = LZ4F_compressFrame(out.data(), out.size(), size ? src : &empty, size, &prefs);
    if (LZ4F_isError(n)) return {};
    out.resize(n);
    return out;
}

// True when `block` decodes to exactly the `size` bytes at `src`.
// Levels 1-4: one faster encoder of the same codec per level.
Bytes encode_fast(CodecState& st, Codec codec, int level, const std::uint8_t* src, std::size_t size) {
    switch (codec) {
    case Codec::Zlib: {
        static constexpr int kLibdeflate[] = {0, 1, 4, 7, 10};
        Bytes out = deflate_with_libdeflate(st, kLibdeflate[level], src, size);
        if (out.empty()) fail("LibDeflate error: Compression failed");
        return out;
    }
    case Codec::LZ4: {
        if (size > std::size_t(LZ4_MAX_INPUT_SIZE)) fail("LZ4 error: input too large");
        static constexpr int kHc[] = {0, 0, 2, 4, 9};
        Bytes out(static_cast<std::size_t>(LZ4_compressBound(int(size))) + 1);
        const char* in =
            size ? reinterpret_cast<const char*>(src) : reinterpret_cast<const char*>(out.data());
        const int n = level == 1 ? LZ4_compress_default(in, reinterpret_cast<char*>(out.data()), int(size),
                                                        LZ4_compressBound(int(size)))
                                 : LZ4_compress_HC(in, reinterpret_cast<char*>(out.data()), int(size),
                                                   LZ4_compressBound(int(size)), kHc[level]);
        if (n <= 0) fail("LZ4 error: Compression failed");
        out.resize(std::size_t(n));
        return out;
    }
    case Codec::LZ4F: {
        static constexpr int kFrame[] = {0, 1, 2, 4, 9}; // frame level 1 is LZ4's fast mode
        Bytes out = lz4f_with(kFrame[level], src, size);
        if (out.empty()) fail("LZ4F compression error");
        return out;
    }
    default:
        fail("Undefined compression type");
    }
}

bool decodes_to(Codec codec, const Bytes& block, const std::uint8_t* src, std::size_t size);

// Levels 1-4. zlib: the smallest of the encoders of this level and the levels below it, so a higher level
// never gives a bigger block; a lower level's block replaces this level's only when it is strictly smaller
// and decodes back to exactly the input. LZ4: this level's encoder alone, because running the lower ones
// too would make level 4 slower than level 5 on textures (LZ4 HC 12 is fast on them).
Bytes compress_fast(CodecState& st, Codec codec, int level, const std::uint8_t* src, std::size_t size) {
    static const std::uint8_t empty = 0;
    if (!src) src = &empty;
    Bytes best = encode_fast(st, codec, level, src, size);
    for (int lower = level - 1; codec == Codec::Zlib && lower >= 1 && size; --lower) {
        Bytes candidate = encode_fast(st, codec, lower, src, size);
        if (candidate.size() < best.size() && decodes_to(codec, candidate, src, size))
            best = std::move(candidate);
    }
    return best;
}

bool decodes_to(Codec codec, const Bytes& block, const std::uint8_t* src, std::size_t size) {
    Bytes dst(std::max<std::size_t>(size, 1));
    switch (codec) {
    case Codec::Zlib: {
        uLongf n = uLong(size);
        uLong in = uLong(block.size());
        return uncompress2(dst.data(), &n, block.data(), &in) == Z_OK && n == size && in == block.size() &&
               std::memcmp(dst.data(), src, size) == 0;
    }
    case Codec::LZ4: {
        const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(block.data()),
                                          reinterpret_cast<char*>(dst.data()), int(block.size()), int(size));
        return n == int(size) && std::memcmp(dst.data(), src, size) == 0;
    }
    case Codec::LZ4F: {
        LZ4F_dctx* ctx = nullptr;
        if (LZ4F_isError(LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION))) throw std::bad_alloc();
        std::size_t in_pos = 0, out_pos = 0;
        bool ok = false;
        for (;;) {
            std::size_t in_n = block.size() - in_pos, out_n = size - out_pos;
            const auto r =
                LZ4F_decompress(ctx, dst.data() + out_pos, &out_n, block.data() + in_pos, &in_n, nullptr);
            if (LZ4F_isError(r)) break;
            in_pos += in_n;
            out_pos += out_n;
            if (r == 0) {
                ok = in_pos == block.size() && out_pos == size;
                break;
            }
            if (in_n == 0 && out_n == 0) break;
        }
        LZ4F_freeDecompressionContext(ctx);
        return ok && std::memcmp(dst.data(), src, size) == 0;
    }
    default:
        return false;
    }
}

// The smallest of `best` (BSArch's block) and the encodings of `effort` 1..4. A candidate replaces it
// only when it is strictly smaller and decodes back to exactly the input.
Bytes compress_more(CodecState& st, Codec codec, int effort, const std::uint8_t* src, std::size_t size,
                    Bytes best) {
    if (effort <= 0 || !size || size > 0x7FFFFFFFull) return best;
    auto consider = [&](Bytes candidate) {
        if (!candidate.empty() && candidate.size() < best.size() && decodes_to(codec, candidate, src, size))
            best = std::move(candidate);
    };
    switch (codec) {
    case Codec::Zlib:
        // Level 6: libdeflate 12 for blocks BSArch gives to zlib 9, and libdeflate 11 for every block.
        if (size > LIBDEFLATE_MAX_DATASIZE) consider(deflate_with_libdeflate(st, 12, src, size));
        consider(deflate_with_libdeflate(st, 11, src, size));
        if (effort >= 2) consider(deflate_with_libdeflate(st, 10, src, size));             // 7
        if (effort >= 3) consider(deflate_with_zlib(9, 9, Z_DEFAULT_STRATEGY, src, size)); // 8
        if (effort >= 4) consider(deflate_with_zlib(9, 9, Z_FILTERED, src, size));         // 9
        break;
    case Codec::LZ4:
    case Codec::LZ4F:
        for (int level = 11; level >= 12 - effort; --level) // 6: HC 11, 7: + 10, 8: + 9, 9: + 8
            consider(codec == Codec::LZ4 ? lz4_with(level, src, size) : lz4f_with(level, src, size));
        break;
    default:
        break;
    }
    return best;
}

// --- Checking stored data ------------------------------------------------------------------------------

// True when `src` is one complete, valid compressed stream of the codec that decodes to exactly `usize`
// bytes with nothing left over. zlib streams are checked against their Adler-32 checksum as well.
bool verify_block(Codec codec, const Bytes& src, std::uint32_t usize) {
    Bytes dst(std::max<std::size_t>(usize, 1));
    switch (codec) {
    case Codec::Zlib: {
        uLongf out = usize;
        uLong in = uLong(src.size());
        if (src.size() > std::numeric_limits<uLong>::max()) return false;
        const int r = uncompress2(dst.data(), &out, src.data(), &in);
        return r == Z_OK && out == usize && in == src.size();
    }
    case Codec::LZ4: {
        if (src.empty() || src.size() > std::size_t(LZ4_MAX_INPUT_SIZE) ||
            usize > std::uint32_t(LZ4_MAX_INPUT_SIZE))
            return false;
        const int n = LZ4_decompress_safe(reinterpret_cast<const char*>(src.data()),
                                          reinterpret_cast<char*>(dst.data()), int(src.size()), int(usize));
        return n >= 0 && std::uint32_t(n) == usize;
    }
    case Codec::LZ4F: {
        LZ4F_dctx* ctx = nullptr;
        if (LZ4F_isError(LZ4F_createDecompressionContext(&ctx, LZ4F_VERSION))) throw std::bad_alloc();
        std::size_t in_pos = 0, out_pos = 0;
        bool ok = false;
        for (;;) {
            std::size_t in_n = src.size() - in_pos, out_n = usize - out_pos;
            const auto r =
                LZ4F_decompress(ctx, dst.data() + out_pos, &out_n, src.data() + in_pos, &in_n, nullptr);
            if (LZ4F_isError(r)) break;
            in_pos += in_n;
            out_pos += out_n;
            if (r == 0) { // end of the frame
                ok = in_pos == src.size() && out_pos == usize;
                break;
            }
            if (in_n == 0 && out_n == 0) break; // no progress: truncated, or more output than usize
        }
        LZ4F_freeDecompressionContext(ctx);
        return ok;
    }
    default:
        return false;
    }
}

// --- Temporary storage for prepared data ---------------------------------------------------------------

// Prepared (compressed) data waits here until the archive layout is known, when the data cannot go
// straight into the archive. Up to `memory_limit` bytes stay in memory; anything beyond goes to an
// exclusive temporary file deleted on close.
class Spool {
public:
    explicit Spool(std::uint64_t memory_limit) : memory_limit_(memory_limit) {}
    Spool(const Spool&) = delete;
    Spool& operator=(const Spool&) = delete;
    ~Spool() {
#ifdef _WIN32
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
#else
        if (file_) std::fclose(file_);
#endif
    }
    std::uint64_t append(const std::uint8_t* data, std::size_t size) {
        const std::uint64_t at = size_;
        if (!size) return at;
        if (!has_file() && memory_.size() + size <= memory_limit_) {
            memory_.insert(memory_.end(), data, data + size);
        } else {
            if (!has_file()) open_file();
            write_file(file_size_, data, size);
            file_size_ += size;
        }
        size_ += size;
        return at;
    }
    void read(std::uint64_t at, std::uint8_t* out, std::size_t size) {
        if (!size) return;
        if (at > size_ || size > size_ - at) fail("internal error: spool range");
        const std::uint64_t mem = memory_.size();
        if (at < mem) {
            const auto n = std::size_t(std::min<std::uint64_t>(size, mem - at));
            std::memcpy(out, memory_.data() + at, n);
            at += n;
            out += n;
            size -= n;
        }
        if (size) read_file(at - mem, out, size);
    }

private:
    std::uint64_t memory_limit_;
    std::vector<std::uint8_t> memory_;
    std::uint64_t size_ = 0, file_size_ = 0;
#ifdef _WIN32
    HANDLE file_ = INVALID_HANDLE_VALUE;
    bool has_file() const { return file_ != INVALID_HANDLE_VALUE; }
    void open_file() {
        std::wstring dir(32768, L'\0');
        const auto n = GetTempPathW(DWORD(dir.size()), dir.data());
        if (!n || n >= dir.size()) fail("Temporary folder not found");
        dir.resize(n);
        static std::atomic<std::uint64_t> next{0};
        for (int tries = 0; tries < 128; ++tries) {
            const auto path = dir + L"7BSA-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                              std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(next.fetch_add(1)) +
                              L".tmp";
            file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (file_ != INVALID_HANDLE_VALUE) return;
            const auto err = GetLastError();
            if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS)
                fail("Temporary file error " + std::to_string(err));
        }
        fail("Temporary file error: no unique name");
    }
    void seek(std::uint64_t at) {
        LARGE_INTEGER li;
        li.QuadPart = std::int64_t(at);
        if (!SetFilePointerEx(file_, li, nullptr, FILE_BEGIN)) fail("Temporary file seek failed");
    }
    void write_file(std::uint64_t at, const std::uint8_t* data, std::size_t size) {
        seek(at);
        while (size) {
            const DWORD chunk = DWORD(std::min<std::size_t>(size, 1u << 30));
            DWORD done = 0;
            if (!WriteFile(file_, data, chunk, &done, nullptr) || done != chunk)
                fail("Temporary file write failed");
            data += done;
            size -= done;
        }
    }
    void read_file(std::uint64_t at, std::uint8_t* out, std::size_t size) {
        seek(at);
        while (size) {
            const DWORD chunk = DWORD(std::min<std::size_t>(size, 1u << 30));
            DWORD done = 0;
            if (!ReadFile(file_, out, chunk, &done, nullptr) || done != chunk)
                fail("Temporary file read failed");
            out += done;
            size -= done;
        }
    }
#else
    std::FILE* file_ = nullptr;
    bool has_file() const { return file_ != nullptr; }
    void open_file() {
        file_ = std::tmpfile();
        if (!file_) fail("Temporary file error");
    }
    void write_file(std::uint64_t at, const std::uint8_t* data, std::size_t size) {
        if (fseeko(file_, off_t(at), SEEK_SET) != 0 || std::fwrite(data, 1, size, file_) != size)
            fail("Temporary file write failed");
    }
    void read_file(std::uint64_t at, std::uint8_t* out, std::size_t size) {
        if (fseeko(file_, off_t(at), SEEK_SET) != 0 || std::fread(out, 1, size, file_) != size)
            fail("Temporary file read failed");
    }
#endif
};

// --- Prepared files -------------------------------------------------------------------------------------

// One block of archive data: a whole file, or one mip chunk of a texture.
struct Block {
    std::uint32_t usize = 0;                  // uncompressed size
    std::uint64_t at = 0;                     // spool: position of the stored bytes in the spool
    std::uint32_t stored = 0;                 // stored (compressed or raw) size
    std::uint64_t hash = 0;                   // XXH64 of the stored bytes, to find candidates for -share
    Sha256Digest sha{};                       // direct writing: SHA-256 of the stored bytes
    std::uint16_t start_mip = 0, end_mip = 0; // DX10 chunks
    bool ready = false;
    // Direct writing: the stored bytes until they are written (payload->data() + payload_offset).
    std::shared_ptr<const Bytes> payload;
    std::size_t payload_offset = 0;
    std::uint64_t held = 0; // bytes counted against the memory budget until written
};

struct File {
    std::string name;      // asset name with '\' separators, original case
    bool compress = false; // per file: -z and not TwbAsset.DoNotCompress
    bool planned = false;  // blocks are known (the file was loaded, or its stored data accepted)
    bool counted = false;  // its size was added to the progress
    std::vector<Block> blocks;
    // DX10 record
    std::uint16_t width = 0, height = 0;
    std::uint8_t mips = 0, dxgi = 0, dds_flags = 0, tile_mode = 0;
};

// TwbBSArchive.AddFile for a DX10 archive: reads the record fields from the DDS header `d` of a texture
// of `size` bytes (after any R8G8B8 conversion) and plans its chunks; returns the header size.
std::size_t plan_texture(File& f, const std::uint8_t* d, std::size_t size) {
    const auto dxgi = dds::dxgi_format(d);
    if (dxgi == 0) fail("Unsupported DDS format: " + f.name);
    dds::check_fits_record(d, f.name);
    const auto head = dds::header_size(d);
    if (dds::mips_size(d) > std::int64_t(size - head))
        fail("Texture data is shorter than its mipmaps: " + f.name);
    f.dxgi = std::uint8_t(dxgi);
    f.width = std::uint16_t(dds::rd32(d + dds::kWidth));
    f.height = std::uint16_t(dds::rd32(d + dds::kHeight));
    f.mips = std::uint8_t(dds::rd32(d + dds::kMipMapCount));
    if (f.mips == 0) ++f.mips; // DirectXTex forces a 0 mip count to 1
    f.tile_mode = std::uint8_t(dds::tile_mode(d));
    f.dds_flags = 0;
    std::uint32_t chunks;
    if (dds::is_cubemap(d)) {
        f.dds_flags |= 0x01;
        chunks = 1; // cubemaps are not chunked
    } else {
        chunks = dds::mip_chunk_count(f.width, f.height, f.mips);
    }
    f.blocks.clear();
    std::size_t off = head;
    for (std::uint32_t i = 0; i < chunks; ++i) {
        std::size_t n;
        Block b;
        b.start_mip = std::uint16_t(i);
        if (i + 1 < chunks) {
            b.end_mip = std::uint16_t(i);
            n = std::size_t(dds::mip_size(f.width, f.height, f.dxgi, int(i)));
        } else { // the last chunk stores all remaining mipmaps
            b.end_mip = std::uint16_t(f.mips - 1);
            n = size - off;
        }
        b.usize = std::uint32_t(n);
        f.blocks.push_back(b);
        off += n;
    }
    if (f.blocks.empty()) f.blocks.resize(1);
    return head;
}

// --- Worker threads -------------------------------------------------------------------------------------

enum class JobKind {
    Compress, // compress data[offset, offset + size)
    Hash,     // hash data[offset, offset + size) as it is stored (uncompressed)
    Verify    // check and hash a file's stored data taken from an existing archive
};
struct Job {
    JobKind kind = JobKind::Compress;
    std::shared_ptr<const Bytes> data; // keeps the file alive until all its blocks are done
    std::size_t offset = 0, size = 0;
    File* file = nullptr;
    std::size_t file_index = 0;
    std::size_t block = 0;
    std::shared_ptr<const StoredData> stored; // Verify
    std::uint64_t verify_cost = 0;            // Verify: memory counted for the check
};
struct Done {
    Job job;
    Bytes out;
    std::uint64_t hash = 0;
    Sha256Digest sha{};
    bool ok = true;                    // Verify: every block checked out
    std::vector<std::uint64_t> hashes; // Verify: per block
    std::vector<Sha256Digest> shas;    // Verify: per block
    std::exception_ptr error;
};

class Compressor {
public:
    Compressor(Codec codec, int level, std::size_t threads, bool sha)
        : codec_(codec), level_(level), sha_(sha) {
        if (threads > 1)
            for (std::size_t i = 0; i < threads; ++i) workers_.emplace_back([this] { run(); });
    }
    Compressor(const Compressor&) = delete;
    Compressor& operator=(const Compressor&) = delete;
    ~Compressor() {
        {
            std::lock_guard<std::mutex> lock(m_);
            stop_ = true;
        }
        cv_job_.notify_all();
        for (auto& t : workers_) t.join();
    }
    bool threaded() const { return !workers_.empty(); }
    void submit(Job job) {
        if (!threaded()) {
            Done d;
            d.job = std::move(job);
            execute(main_state_, d);
            std::lock_guard<std::mutex> lock(m_);
            done_.push_back(std::move(d));
            return;
        }
        {
            std::lock_guard<std::mutex> lock(m_);
            jobs_.push_back(std::move(job));
        }
        cv_job_.notify_one();
    }
    // Waits for one finished job unless `wait` is false; returns false when there is none.
    bool next(Done& out, bool wait) {
        std::unique_lock<std::mutex> lock(m_);
        if (wait) cv_done_.wait(lock, [this] { return !done_.empty() || (jobs_.empty() && running_ == 0); });
        if (done_.empty()) return false;
        out = std::move(done_.front());
        done_.pop_front();
        return true;
    }

private:
    Bytes compress(CodecState& st, const std::uint8_t* src, std::size_t size) const {
        switch (codec_) {
        case Codec::Zlib:
            return compress_zlib(st, src, size);
        case Codec::LZ4:
            return compress_lz4(src, size);
        case Codec::LZ4F:
            return compress_lz4f(src, size);
        default:
            fail("Undefined compression type");
        }
    }
    void execute(CodecState& st, Done& d) const {
        try {
            const Job& j = d.job;
            switch (j.kind) {
            case JobKind::Compress:
                if (level_ < 5) {
                    d.out = compress_fast(st, codec_, level_, j.data->data() + j.offset, j.size);
                } else {
                    d.out = compress(st, j.data->data() + j.offset, j.size);
                    if (level_ > 5)
                        d.out = compress_more(st, codec_, level_ - 5, j.data->data() + j.offset, j.size,
                                              std::move(d.out));
                }
                d.hash = XXH64(d.out.data(), d.out.size(), 0);
                if (sha_) d.sha = sha256(d.out.data(), d.out.size());
                break;
            case JobKind::Hash: {
                const std::uint8_t* p = j.size ? j.data->data() + j.offset : nullptr;
                d.hash = XXH64(p, j.size, 0);
                if (sha_) d.sha = sha256(p, j.size);
                break;
            }
            case JobKind::Verify:
                for (const auto& b : j.stored->blocks) {
                    if (b.compressed && !verify_block(codec_, b.bytes, b.usize)) {
                        d.ok = false;
                        break;
                    }
                    d.hashes.push_back(XXH64(b.bytes.empty() ? nullptr : b.bytes.data(), b.bytes.size(), 0));
                    if (sha_) d.shas.push_back(sha256(b.bytes.data(), b.bytes.size()));
                }
                break;
            }
        } catch (...) {
            d.error = std::current_exception();
        }
    }
    void run() {
        CodecState st;
        for (;;) {
            Job job;
            {
                std::unique_lock<std::mutex> lock(m_);
                cv_job_.wait(lock, [this] { return stop_ || !jobs_.empty(); });
                if (stop_) return;
                job = std::move(jobs_.front());
                jobs_.pop_front();
                ++running_;
            }
            Done d;
            d.job = std::move(job);
            execute(st, d);
            {
                std::lock_guard<std::mutex> lock(m_);
                --running_;
                done_.push_back(std::move(d));
            }
            cv_done_.notify_all();
        }
    }
    Codec codec_;
    int level_;
    bool sha_;
    CodecState main_state_;
    std::vector<std::thread> workers_;
    std::mutex m_;
    std::condition_variable cv_job_, cv_done_;
    std::deque<Job> jobs_;
    std::deque<Done> done_;
    std::size_t running_ = 0;
    bool stop_ = false;
};

// --- Output helpers -------------------------------------------------------------------------------------

void put8(Bytes& b, std::uint8_t v) {
    b.push_back(v);
}
void put16(Bytes& b, std::uint16_t v) {
    b.push_back(std::uint8_t(v));
    b.push_back(std::uint8_t(v >> 8));
}
void put32(Bytes& b, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) b.push_back(std::uint8_t(v >> (8 * i)));
}
void put64(Bytes& b, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) b.push_back(std::uint8_t(v >> (8 * i)));
}
void put_bytes(Bytes& b, const std::string& s) {
    b.insert(b.end(), s.begin(), s.end());
}

bool is_bsa(ArchiveType t) {
    return t == ArchiveType::TES4 || t == ArchiveType::FO3 || t == ArchiveType::SSE;
}
bool is_dds_archive(ArchiveType t) {
    return t == ArchiveType::FO4DDS || t == ArchiveType::SFDDS;
}
bool is_ba2(ArchiveType t) {
    return t == ArchiveType::FO4 || t == ArchiveType::FO4DDS || t == ArchiveType::SF ||
           t == ArchiveType::SFDDS;
}

// TwbCustomBSArchive.cArchiveCompressionTypes: the first one is the default.
std::vector<Codec> supported_codecs(ArchiveType t) {
    switch (t) {
    case ArchiveType::TES3:
        return {};
    case ArchiveType::TES4:
    case ArchiveType::FO3:
    case ArchiveType::FO4:
    case ArchiveType::FO4DDS:
        return {Codec::Zlib};
    case ArchiveType::SSE:
        return {Codec::LZ4F};
    case ArchiveType::SF:
        return {Codec::Zlib, Codec::LZ4};
    case ArchiveType::SFDDS:
        return {Codec::LZ4, Codec::Zlib};
    }
    return {};
}

} // namespace

ArchiveType parse_archive_type(const std::string& s) {
    const auto n = lower_ascii(s);
    if (n == "tes3") return ArchiveType::TES3;
    if (n == "tes4") return ArchiveType::TES4;
    if (n == "fo3" || n == "fnv" || n == "tes5") return ArchiveType::FO3;
    if (n == "sse") return ArchiveType::SSE;
    if (n == "fo4") return ArchiveType::FO4;
    if (n == "fo4dds") return ArchiveType::FO4DDS;
    if (n == "sf1") return ArchiveType::SF;
    if (n == "sf1dds") return ArchiveType::SFDDS;
    fail("No archive type (game) provided for packing");
}

Codec parse_codec(const std::string& s) {
    const auto n = lower_ascii(s);
    if (n.empty()) return Codec::Default;
    if (n == "zlib") return Codec::Zlib;
    if (n == "lz4") return Codec::LZ4;
    if (n == "lz4f") return Codec::LZ4F;
    fail("Unknown compression type " + s);
}

std::vector<std::size_t> folder_walk_order(const std::vector<std::string>& paths) {
    // Upper-cases one UTF-8 path component to UTF-16 code units the way NTFS compares names:
    // ASCII, Latin-1 and Latin Extended-A letters (other characters compare unchanged).
    auto key = [](const std::string& component) {
        std::vector<std::uint16_t> units;
        for (std::size_t i = 0; i < component.size();) {
            std::uint32_t c = std::uint8_t(component[i]), extra = 0;
            if (c >= 0xF0) {
                c &= 0x07;
                extra = 3;
            } else if (c >= 0xE0) {
                c &= 0x0F;
                extra = 2;
            } else if (c >= 0xC0) {
                c &= 0x1F;
                extra = 1;
            }
            ++i;
            for (std::uint32_t k = 0; k < extra && i < component.size(); ++k, ++i)
                c = (c << 6) | (std::uint8_t(component[i]) & 0x3F);
            if (c >= 'a' && c <= 'z')
                c -= 0x20;
            else if ((c >= 0xE0 && c <= 0xFE && c != 0xF7))
                c -= 0x20;
            else if (c == 0xFF)
                c = 0x178;
            else if ((c >= 0x100 && c <= 0x137) || (c >= 0x14A && c <= 0x177)) {
                if (c & 1) --c;
            } else if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) {
                if (!(c & 1)) --c;
            }
            if (c >= 0x10000) {
                c -= 0x10000;
                units.push_back(std::uint16_t(0xD800 + (c >> 10)));
                units.push_back(std::uint16_t(0xDC00 + (c & 0x3FF)));
            } else {
                units.push_back(std::uint16_t(c));
            }
        }
        return units;
    };
    std::vector<std::vector<std::vector<std::uint16_t>>> keys;
    keys.reserve(paths.size());
    for (const auto& p : paths) {
        std::vector<std::vector<std::uint16_t>> parts;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= p.size(); ++i)
            if (i == p.size() || p[i] == '\\' || p[i] == '/') {
                if (i > start) parts.push_back(key(p.substr(start, i - start)));
                start = i + 1;
            }
        keys.push_back(std::move(parts));
    }
    std::vector<std::size_t> order(paths.size());
    for (std::size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::stable_sort(order.begin(), order.end(), [&](std::size_t a, std::size_t b) {
        if (keys[a] != keys[b]) return keys[a] < keys[b];
        return paths[a] < paths[b];
    });
    return order;
}

PackResult pack(const std::vector<PackSource>& sources, SequentialWriter& out, const PackOptions& opt) {
    const ArchiveType type = opt.type;
    if (sources.empty()) fail("Files list to pack is empty");

    // Compression type (BSArch.dpr DoPack, TwbSplitPacker.CreateArchive, TwbBSArchive.CreateArchive).
    const auto codecs = supported_codecs(type);
    Codec codec = opt.codec;
    if (type == ArchiveType::TES3) {
        codec = Codec::Default; // Morrowind archives are never compressed; BSArch ignores -z there
    } else if (codec == Codec::Default) {
        codec = codecs.front();
    } else if (std::find(codecs.begin(), codecs.end(), codec) == codecs.end()) {
        fail("Archive type doesn't support this compression type");
    }
    const bool compress = opt.compress && type != ArchiveType::TES3;

    std::uint32_t ba2_version = 0;
    if (type == ArchiveType::FO4 || type == ArchiveType::FO4DDS) {
        ba2_version = 1;
        if (opt.ba2_version == 7 || opt.ba2_version == 8)
            ba2_version = opt.ba2_version;
        else if (opt.ba2_version && opt.ba2_version != 1)
            fail("Unsupported BA2 version for Fallout 4");
    } else if (type == ArchiveType::SF || type == ArchiveType::SFDDS) {
        // The official Archive2 tool creates v3 archives for LZ4 only.
        ba2_version = codec == Codec::LZ4 ? 3 : 2;
        if (opt.ba2_version && opt.ba2_version != ba2_version) fail("Unsupported BA2 version for Starfield");
    }

    // Files in BSArch's input order (TwbMultiSourcePacker.Add); duplicates are a caller error.
    std::vector<File> files(sources.size());
    {
        std::map<std::string, std::size_t> seen;
        for (std::size_t i = 0; i < sources.size(); ++i) {
            std::string n = sources[i].name;
            for (char& c : n)
                if (c == '/') c = '\\';
            if (!seen.emplace(lower_ascii(n), i).second) fail("Duplicate file name: " + n);
            files[i].name = std::move(n);
            files[i].compress = compress && !do_not_compress(files[i].name);
        }
    }

    // Load order: input order, except that single-threaded BSArch sorts Morrowind file lists
    // alphabetically (TwbSplitPacker.CreateArchive, CompareStr on the names as given).
    std::vector<std::size_t> load(files.size());
    for (std::size_t i = 0; i < load.size(); ++i) load[i] = i;
    if (type == ArchiveType::TES3)
        std::sort(load.begin(), load.end(),
                  [&](std::size_t a, std::size_t b) { return files[a].name < files[b].name; });

    // Checks BSArch makes while creating the archive, done before any file is read.
    std::vector<std::string> names;
    std::vector<bool> file_compress;
    for (const auto& f : files) {
        names.push_back(f.name);
        file_compress.push_back(f.compress);
    }
    Flags flags;
    if (is_bsa(type)) {
        for (const auto& f : files) {
            std::string dir, file;
            split_dir_name(f.name, dir, file);
            if (dir.empty()) fail("File is missing the folder part: " + f.name);
            if (dir.size() + 1 > 0xFF) fail("Folder name is too long: " + f.name);
        }
        flags = detect_flags(type, names, file_compress);
        if (opt.archive_flags) flags.archive = opt.archive_flags | ARCHIVE_DEFAULT;
        if (opt.file_flags) flags.file = opt.file_flags;
        // Embedded names only in texture-only archives (BSArch: might crash on other files).
        if (!flags.textures_only) flags.archive &= ~ARCHIVE_EMBEDNAME;
        if ((type == ArchiveType::FO3 || type == ArchiveType::SSE) && (flags.archive & ARCHIVE_EMBEDNAME))
            for (const auto& f : files)
                if (f.name.size() > 0xFF) fail("File name is too long to embed: " + lower_ascii(f.name));
    } else if (is_ba2(type)) {
        for (const auto& f : files) {
            std::string dir, file;
            split_dir_name(f.name, dir, file);
            if (dir.empty()) fail("File is missing the folder part: " + f.name);
            if (f.name.size() > 0xFFFF) fail("File name is too long: " + f.name);
        }
    }
    const bool embed_names =
        (type == ArchiveType::FO3 || type == ArchiveType::SSE) && (flags.archive & ARCHIVE_EMBEDNAME) != 0;

    // BA2 header and record sizes are known up front (TwbBSArchive.CreateArchive): with no DDS info
    // callback BSArch reserves room for 4 chunks per texture.
    std::uint64_t ba2_data_start = 0;
    if (is_ba2(type)) {
        ba2_data_start = 24;
        if (ba2_version == 2) ba2_data_start = 32;
        if (ba2_version == 3) ba2_data_start = 36;
        if (!is_dds_archive(type))
            ba2_data_start += 36 * std::uint64_t(files.size());
        else
            ba2_data_start += std::uint64_t(24 + 24 * 4) * files.size();
    }

    // Direct writing: a BA2 archive writes its data in input order, so with a seekable output each
    // block goes straight into the archive as soon as the blocks before it are done, and the header
    // is filled in at the end. Otherwise (BSA and Morrowind data is written in reverse load order, or
    // the output can't seek) the prepared data waits in the spool.
    auto* seekable = dynamic_cast<SeekableWriter*>(&out);
    const bool direct = is_ba2(type) && opt.direct_write && seekable != nullptr;

    struct Placed {
        std::uint64_t offset = 0; // absolute position of the data block in the archive
        std::uint32_t size = 0;   // BSA: block length incl. embedded name and size prefix; else usize
        std::uint32_t packed = 0; // BA2: stored size when compressed, else 0
        bool written = false;     // false: shares an earlier block
    };
    std::vector<std::vector<Placed>> placed(files.size());
    PackResult result;
    result.files = files.size();

    // --- Sharing (TwbBSArchive.FindPackedData / AddPackedData) ------------------------------------
    // Blocks with the same uncompressed size, compression and content are stored once with -share.
    // BSArch compares sizes and content hashes (XXH64); here a candidate is confirmed as well: byte
    // by byte from the spool, or by SHA-256 when its bytes have already been written.
    Spool spool(opt.spool_memory);
    struct BlockRef {
        std::size_t file, block;
    };
    std::map<std::tuple<std::uint32_t, bool, bool, std::uint64_t>, std::vector<BlockRef>> stored_blocks;
    auto same_bytes = [&](const Block& a, const Block& b) {
        if (a.stored != b.stored) return false;
        if (direct) return a.sha == b.sha;
        Bytes x(std::min<std::size_t>(a.stored, 1u << 20)), y(x.size());
        for (std::uint64_t pos = 0; pos < a.stored;) {
            const auto n = std::size_t(std::min<std::uint64_t>(x.size(), a.stored - pos));
            spool.read(a.at + pos, x.data(), n);
            spool.read(b.at + pos, y.data(), n);
            if (std::memcmp(x.data(), y.data(), n) != 0) return false;
            pos += n;
        }
        return true;
    };
    // Finds an earlier stored block with the same content, or records this one.
    auto find_shared = [&](std::size_t fi, std::size_t bi, bool cubemap) -> const BlockRef* {
        const auto& b = files[fi].blocks[bi];
        auto& list = stored_blocks[{b.usize, files[fi].compress, cubemap, b.hash}];
        for (const auto& r : list)
            if (same_bytes(files[r.file].blocks[r.block], b)) return &r;
        list.push_back({fi, bi});
        return nullptr;
    };

    // --- Load and compress every file (TwbSplitPacker.LoadFile / TwbBSArchive.Pack) ----------------
    std::uint64_t loaded_bytes = 0;
    std::uint64_t cursor = ba2_data_start; // direct writing: where the next data block goes
    if (direct) {
        const Bytes zeros(std::size_t(std::min<std::uint64_t>(ba2_data_start, 1u << 20)), 0);
        for (std::uint64_t left = ba2_data_start; left;) { // header room, filled in at the end
            const auto n = std::size_t(std::min<std::uint64_t>(left, zeros.size()));
            out.write(zeros.data(), n);
            left -= n;
        }
    }
    {
        Compressor compressor(codec, std::clamp(opt.level, 1, 9), std::max<std::size_t>(1, opt.threads),
                              direct);
        const std::uint64_t budget = std::max<std::uint64_t>(opt.memory_budget, 64ull << 20);
        std::uint64_t in_flight = 0;
        std::size_t pending = 0;
        std::deque<std::size_t> redo; // files whose stored data failed the check: load them instead
        std::size_t flush_pos = 0, flush_block = 0;

        // Direct writing: writes every block whose predecessors are all written (input order).
        auto flush = [&] {
            while (flush_pos < load.size()) {
                const std::size_t fi = load[flush_pos];
                File& f = files[fi];
                if (!f.planned) return;
                if (flush_block == 0) placed[fi].assign(f.blocks.size(), Placed{});
                if (flush_block >= f.blocks.size()) {
                    ++flush_pos;
                    flush_block = 0;
                    continue;
                }
                Block& b = f.blocks[flush_block];
                if (!b.ready) return;
                auto& p = placed[fi][flush_block];
                if (const auto* r = opt.share ? find_shared(fi, flush_block, false) : nullptr) {
                    p = placed[r->file][r->block];
                    p.written = false;
                    ++result.shared_blocks;
                } else {
                    p.offset = cursor;
                    p.size = b.usize;
                    p.packed = f.compress ? b.stored : 0;
                    p.written = true;
                    if (b.stored) out.write(b.payload->data() + b.payload_offset, b.stored);
                    cursor += b.stored;
                }
                b.payload.reset();
                in_flight -= b.held;
                b.held = 0;
                ++flush_block;
            }
        };
        auto finish = [&](Done& d) {
            --pending;
            if (d.error) std::rethrow_exception(d.error);
            const Job& j = d.job;
            File& f = *j.file;
            switch (j.kind) {
            case JobKind::Compress: {
                in_flight -= j.size;
                if (d.out.size() > 0xFFFFFFFFull) fail("File is too large: " + f.name);
                auto& b = f.blocks[j.block];
                b.stored = std::uint32_t(d.out.size());
                b.hash = d.hash;
                b.sha = d.sha;
                if (direct) {
                    b.held = d.out.size();
                    in_flight += b.held;
                    b.payload = std::make_shared<const Bytes>(std::move(d.out));
                    b.payload_offset = 0;
                } else {
                    b.at = spool.append(d.out.data(), d.out.size());
                }
                b.ready = true;
                break;
            }
            case JobKind::Hash: { // direct writing only; the input stays counted until written
                auto& b = f.blocks[j.block];
                b.stored = std::uint32_t(j.size);
                b.hash = d.hash;
                b.sha = d.sha;
                b.payload = j.data;
                b.payload_offset = j.offset;
                b.held = j.size;
                b.ready = true;
                break;
            }
            case JobKind::Verify: {
                in_flight -= j.verify_cost;
                if (!d.ok) {
                    for (const auto& sb : j.stored->blocks) in_flight -= sb.bytes.size();
                    f.blocks.clear();
                    f.planned = false;
                    redo.push_back(j.file_index);
                    break;
                }
                for (std::size_t i = 0; i < f.blocks.size(); ++i) {
                    auto& b = f.blocks[i];
                    const auto& sb = j.stored->blocks[i];
                    b.stored = std::uint32_t(sb.bytes.size());
                    b.hash = d.hashes[i];
                    if (direct) {
                        b.sha = d.shas[i];
                        b.payload = std::shared_ptr<const Bytes>(j.stored, &sb.bytes);
                        b.payload_offset = 0;
                        b.held = sb.bytes.size();
                    } else {
                        b.at = spool.append(sb.bytes.data(), sb.bytes.size());
                        in_flight -= sb.bytes.size();
                    }
                    b.ready = true;
                }
                ++result.copied_files;
                break;
            }
            }
            if (direct) flush();
        };
        auto drain = [&](bool wait) {
            Done d;
            while (compressor.next(d, wait)) {
                finish(d);
                if (wait) break;
            }
        };
        auto wait_for_room = [&](std::size_t index) {
            // Keep at most the memory budget in flight (one file always proceeds).
            while (pending && in_flight + sources[index].size * 2 > budget) drain(true);
            drain(false);
        };
        auto note_loaded = [&](std::size_t index, std::uint64_t size) {
            if (files[index].counted) return;
            files[index].counted = true;
            loaded_bytes += size;
            if (opt.loaded) opt.loaded(index);
            if (opt.progress) opt.progress(loaded_bytes);
        };
        auto submit = [&](Job job) {
            ++pending;
            compressor.submit(std::move(job));
            drain(false);
        };
        auto store_raw = [&](File& f, std::size_t index, const std::uint8_t* p, std::size_t n) {
            auto& b = f.blocks[index];
            b.stored = std::uint32_t(n);
            b.at = spool.append(p, n);
            b.hash = XXH64(n ? p : nullptr, n, 0);
            b.ready = true;
        };

        // A file from its complete contents.
        auto load_file = [&](std::size_t index) {
            File& f = files[index];
            auto data = std::make_shared<Bytes>(sources[index].load());
            if (data->size() > 0x7FFFFFFFull) fail("File is too large: " + f.name); // BSArch: TBytes
            note_loaded(index, data->size());

            // Ranges of the file to store as blocks.
            std::vector<std::pair<std::size_t, std::size_t>> ranges;
            f.blocks.clear();
            if (!is_dds_archive(type)) {
                f.blocks.resize(1);
                f.blocks[0].usize = std::uint32_t(data->size());
                ranges.emplace_back(0, data->size());
            } else {
                const std::uint8_t* d = data->data();
                if (!dds::is_dds(d, data->size())) fail("Not a valid DDS file: " + f.name);
                if (dds::is_xbox(d)) fail("DDS is in XBox format: " + f.name);
                if (dds::is_r8g8b8(d)) { // convert unsupported uncompressed 24 bit RGB to 32 bit BGRX
                    data = std::make_shared<Bytes>(dds::convert_r8g8b8_to_b8g8r8x8(d, data->size()));
                    d = data->data();
                }
                std::size_t off = plan_texture(f, d, data->size());
                for (const auto& b : f.blocks) {
                    ranges.emplace_back(off, b.usize);
                    off += b.usize;
                }
            }
            f.planned = true;
            for (std::size_t i = 0; i < ranges.size(); ++i) {
                if (!f.compress && !direct) {
                    store_raw(f, i, data->data() + ranges[i].first, ranges[i].second);
                    continue;
                }
                Job job;
                job.kind = f.compress ? JobKind::Compress : JobKind::Hash;
                job.data = data;
                job.offset = ranges[i].first;
                job.size = ranges[i].second;
                job.file = &f;
                job.file_index = index;
                job.block = i;
                in_flight += job.size;
                submit(std::move(job));
            }
            if (direct) flush();
        };

        // A file from the data an existing archive stores for it (PackSource::stored), when that data
        // has exactly the blocks BSArch would store: the same chunks, compressed exactly where BSArch
        // compresses. Returns false to load the file instead.
        auto copy_file = [&](std::size_t index) -> bool {
            if (!sources[index].stored || type == ArchiveType::TES3) return false;
            auto sd = std::make_shared<StoredData>();
            try {
                if (!sources[index].stored(*sd)) return false;
            } catch (const std::exception&) {
                return false; // load() reports the problem, if there is one
            }
            File& f = files[index];
            File plan;
            plan.name = f.name;
            if (!is_dds_archive(type)) {
                if (sd->blocks.size() != 1 || sd->size != sd->blocks[0].usize) return false;
                plan.blocks.resize(1);
                plan.blocks[0].usize = sd->blocks[0].usize;
            } else {
                const auto& h = sd->head;
                if (h.size() < dds::kLegacyHeaderSize || std::memcmp(h.data(), "DDS ", 4) != 0) return false;
                if (h.size() < dds::header_size(h.data()) || sd->size > 0x7FFFFFFFull) return false;
                if (dds::is_xbox(h.data()) || dds::is_r8g8b8(h.data())) return false;
                try {
                    plan_texture(plan, h.data(), std::size_t(sd->size));
                } catch (const std::exception&) {
                    return false;
                }
            }
            if (plan.blocks.size() != sd->blocks.size()) return false;
            std::uint64_t stored_total = 0;
            for (std::size_t i = 0; i < plan.blocks.size(); ++i) {
                const auto& p = plan.blocks[i];
                const auto& s = sd->blocks[i];
                if (s.usize != p.usize || s.compressed != f.compress) return false;
                if (is_dds_archive(type) && (s.start_mip != p.start_mip || s.end_mip != p.end_mip))
                    return false;
                if (!s.compressed && s.bytes.size() != s.usize) return false;
                if (s.compressed && (s.bytes.empty() || s.bytes.size() > 0xFFFFFFFFull || sd->codec != codec))
                    return false;
                stored_total += s.bytes.size();
            }
            f.blocks = std::move(plan.blocks);
            f.width = plan.width;
            f.height = plan.height;
            f.mips = plan.mips;
            f.dxgi = plan.dxgi;
            f.dds_flags = plan.dds_flags;
            f.tile_mode = plan.tile_mode;
            f.planned = true;
            note_loaded(index, sd->size);
            Job job;
            job.kind = JobKind::Verify;
            job.file = &f;
            job.file_index = index;
            job.verify_cost = sd->size;
            job.stored = sd;
            in_flight += stored_total + job.verify_cost;
            submit(std::move(job));
            return true;
        };

        auto handle_redo = [&] {
            while (!redo.empty()) {
                const std::size_t index = redo.front();
                redo.pop_front();
                wait_for_room(index);
                load_file(index);
            }
        };
        for (const std::size_t index : load) {
            wait_for_room(index);
            if (!copy_file(index)) load_file(index);
            handle_redo();
        }
        for (;;) {
            handle_redo();
            if (!pending) break;
            drain(true);
        }
        if (direct) {
            flush();
            if (flush_pos != load.size()) fail("internal error: unwritten data");
        }
    }

    // --- Data placement --------------------------------------------------------------------------------
    // Write order: Morrowind and BSA archives are split packed (BSArch's default split size is the
    // 2 GB BSA limit). The split packer collects the loaded files in a chain that it builds front to
    // back, so their data is written in reverse load order. BA2 archives are not split: data is written
    // in input order.
    std::vector<std::size_t> write_order = load;
    if (!is_ba2(type)) std::reverse(write_order.begin(), write_order.end());
    if (!direct)
        for (std::size_t i = 0; i < files.size(); ++i) placed[i].resize(files[i].blocks.size());

    // A split packer starts a new archive once its rough size estimate passes the split size
    // (TwbSplitPacker.LoadFile). One archive is all 7-Zip can write: refuse instead.
    if (!is_ba2(type)) {
        bool may_embed = false; // TwbSplitPacker.fMayEmbedNames
        if ((type == ArchiveType::FO3 || type == ArchiveType::SSE) &&
            (!opt.archive_flags || (opt.archive_flags & ARCHIVE_EMBEDNAME)))
            for (const auto& f : files)
                if (is_texture_name(f.name)) {
                    may_embed = true;
                    break;
                }
        std::int64_t estimate = 0;
        std::map<std::tuple<std::uint32_t, bool, bool, std::uint64_t>, std::vector<std::size_t>> seen;
        for (const std::size_t fi : load) {
            const auto& f = files[fi];
            const auto& b = f.blocks.front();
            std::int64_t size = b.stored, shared = 0;
            if (opt.share) {
                auto& list = seen[{b.usize, f.compress, may_embed && is_cubemap_name(f.name), b.hash}];
                for (const auto other : list)
                    if (same_bytes(files[other].blocks.front(), b)) {
                        shared = size;
                        break;
                    }
                if (!shared) list.push_back(fi);
            }
            size += 200 + std::int64_t(f.name.size());
            if (type == ArchiveType::FO3 || type == ArchiveType::SSE) size += std::int64_t(f.name.size());
            estimate += size - shared;
            if (estimate > BSA_MAX_OFFSET)
                fail("Archive would exceed the 2 GB BSA size limit; BSArch splits it into several archives");
        }
    }

    // --- Header, records and data ---------------------------------------------------------------------
    Bytes head;
    std::uint64_t data_start = 0;
    if (!direct) cursor = 0;

    if (type == ArchiveType::TES3) {
        // TwbBSArchive.CreateArchive (Morrowind): records sorted by hash.
        std::vector<std::size_t> records(files.size());
        std::vector<std::uint64_t> hash(files.size());
        std::uint64_t names_len = 0;
        for (std::size_t i = 0; i < files.size(); ++i) {
            records[i] = i;
            hash[i] = tes3_hash(lower_ascii(files[i].name));
            names_len += files[i].name.size() + 1;
        }
        auto split = [](std::uint64_t h) { return std::make_pair(std::uint32_t(h), std::uint32_t(h >> 32)); };
        std::sort(records.begin(), records.end(),
                  [&](std::size_t a, std::size_t b) { return split(hash[a]) < split(hash[b]); });
        for (std::size_t i = 1; i < records.size(); ++i)
            if (hash[records[i]] == hash[records[i - 1]])
                fail("Name hash collision: " + files[records[i - 1]].name + " and " + files[records[i]].name);
        const std::uint64_t n = files.size();
        const std::uint64_t hash_offset = 12 + 8 * n + 4 * n + names_len;
        data_start = hash_offset + 8 * n;
        cursor = data_start;
        for (const std::size_t fi : write_order) {
            if (const auto* r = opt.share ? find_shared(fi, 0, false) : nullptr) {
                placed[fi][0] = placed[r->file][r->block];
                placed[fi][0].written = false;
                ++result.shared_blocks;
                continue;
            }
            auto& p = placed[fi][0];
            p.offset = cursor;
            p.size = files[fi].blocks[0].usize;
            p.written = true;
            cursor += files[fi].blocks[0].stored;
        }
        if (cursor - data_start > std::uint64_t(BSA_MAX_OFFSET))
            fail("Archive would exceed the 2 GB BSA size limit; BSArch splits it into several archives");
        // TwbBSArchive.Save (Morrowind)
        put32(head, 0x100);
        put32(head, std::uint32_t(hash_offset - 12));
        put32(head, std::uint32_t(n));
        for (const std::size_t fi : records) {
            put32(head, placed[fi][0].size);
            put32(head, std::uint32_t(placed[fi][0].offset - data_start));
        }
        std::uint32_t name_offset = 0;
        for (const std::size_t fi : records) {
            put32(head, name_offset);
            name_offset += std::uint32_t(files[fi].name.size() + 1);
        }
        for (const std::size_t fi : records) {
            put_bytes(head, lower_ascii(files[fi].name));
            put8(head, 0);
        }
        for (const std::size_t fi : records) put64(head, hash[fi]);
    } else if (is_bsa(type)) {
        // TwbBSArchive.CreateArchive (Oblivion .. Skyrim SE)
        const bool tes4 = type == ArchiveType::TES4, sse = type == ArchiveType::SSE;
        struct Rec {
            std::size_t file;
            std::uint64_t dir_hash, name_hash;
            std::string lower, dir, name;
        };
        std::vector<Rec> recs;
        std::uint32_t file_names_len = 0;
        for (std::size_t i = 0; i < files.size(); ++i) {
            Rec r;
            r.file = i;
            r.lower = lower_ascii(files[i].name);
            std::string dir, name;
            split_dir_name(files[i].name, dir, name);
            r.dir_hash = tes4_hash(dir, false, tes4);
            r.name_hash = tes4_hash(name, true, tes4);
            split_dir_name(r.lower, r.dir, r.name);
            file_names_len += std::uint32_t(name.size() + 1);
            recs.push_back(std::move(r));
        }
        std::sort(recs.begin(), recs.end(), [](const Rec& a, const Rec& b) {
            return std::tie(a.dir_hash, a.name_hash) < std::tie(b.dir_hash, b.name_hash);
        });
        struct Folder {
            std::uint64_t hash;
            std::string name;
            std::vector<std::size_t> recs;
            std::uint32_t offset = 0;
        };
        std::vector<Folder> folders;
        for (std::size_t i = 0; i < recs.size(); ++i) {
            if (folders.empty() || recs[i].dir_hash != folders.back().hash)
                folders.push_back({recs[i].dir_hash, recs[i].dir, {}, 0});
            else if (recs[i].dir != folders.back().name)
                fail("Folder name hash collision: " + folders.back().name + " and " + recs[i].dir);
            if (i && recs[i].dir_hash == recs[i - 1].dir_hash && recs[i].name_hash == recs[i - 1].name_hash)
                fail("Name hash collision: " + recs[i - 1].lower + " and " + recs[i].lower);
            folders.back().recs.push_back(i);
        }
        std::uint32_t folder_names_len = 0;
        for (const auto& d : folders) folder_names_len += std::uint32_t(d.name.size() + 1);
        std::uint64_t offset = 36 + 16 * std::uint64_t(folders.size());
        if (sse) offset += 8 * std::uint64_t(folders.size());
        offset += file_names_len;
        for (auto& d : folders) {
            d.offset = std::uint32_t(offset);
            offset += d.name.size() + 2 + 16 * std::uint64_t(d.recs.size());
        }
        data_start = offset;
        cursor = data_start;
        // TwbBSArchive.PackData
        for (const std::size_t fi : write_order) {
            const auto& f = files[fi];
            const bool cubemap = embed_names && is_cubemap_name(f.name);
            if (const auto* r = opt.share ? find_shared(fi, 0, cubemap) : nullptr) {
                placed[fi][0] = placed[r->file][r->block];
                placed[fi][0].written = false;
                ++result.shared_blocks;
                continue;
            }
            auto& p = placed[fi][0];
            std::uint64_t size = f.blocks[0].stored;
            if (embed_names) size += 1 + f.name.size(); // embedded file name (length byte + name)
            if (f.compress) size += 4;                  // uncompressed size
            if (size >= FILE_SIZE_COMPRESS) fail("File is too large for a BSA: " + f.name);
            p.offset = cursor;
            p.size = std::uint32_t(size);
            if (f.compress != ((flags.archive & ARCHIVE_COMPRESS) != 0)) p.size |= FILE_SIZE_COMPRESS;
            p.written = true;
            cursor += size;
            if (p.offset > std::uint64_t(BSA_MAX_OFFSET))
                fail("Archive would exceed the 2 GB BSA size limit; BSArch splits it into several archives");
        }
        // TwbBSArchive.Save
        put_bytes(head, std::string("BSA\0", 4));
        put32(head, tes4 ? 0x67 : (sse ? 0x69 : 0x68));
        put32(head, 36);
        put32(head, flags.archive);
        put32(head, std::uint32_t(folders.size()));
        put32(head, std::uint32_t(files.size()));
        put32(head, folder_names_len);
        put32(head, file_names_len);
        put32(head, flags.file);
        for (const auto& d : folders) {
            put64(head, d.hash);
            put32(head, std::uint32_t(d.recs.size()));
            if (sse) put32(head, 0);
            put32(head, d.offset);
            if (sse) put32(head, 0);
        }
        for (const auto& d : folders) {
            put8(head, std::uint8_t(d.name.size() + 1));
            put_bytes(head, d.name);
            put8(head, 0);
            for (const auto ri : d.recs) {
                const auto& p = placed[recs[ri].file][0];
                put64(head, recs[ri].name_hash);
                put32(head, p.size);
                put32(head, std::uint32_t(p.offset));
            }
        }
        for (const auto& d : folders)
            for (const auto ri : d.recs) {
                put_bytes(head, recs[ri].name);
                put8(head, 0);
            }
    } else {
        // TwbBSArchive.CreateArchive (Fallout 4, Starfield): records in input order.
        const bool dx10 = is_dds_archive(type);
        data_start = ba2_data_start;
        if (!direct) {
            cursor = data_start;
            for (const std::size_t fi : write_order) {
                const auto& f = files[fi];
                for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                    if (const auto* r = opt.share ? find_shared(fi, bi, false) : nullptr) {
                        placed[fi][bi] = placed[r->file][r->block];
                        placed[fi][bi].written = false;
                        ++result.shared_blocks;
                        continue;
                    }
                    auto& p = placed[fi][bi];
                    p.offset = cursor;
                    p.size = f.blocks[bi].usize;
                    p.packed = f.compress ? f.blocks[bi].stored : 0;
                    p.written = true;
                    cursor += f.blocks[bi].stored;
                }
            }
        }
        const std::uint64_t name_table = cursor;
        // TwbBSArchive.Save
        put_bytes(head, "BTDX");
        put32(head, ba2_version);
        put_bytes(head, dx10 ? "DX10" : "GNRL");
        put32(head, std::uint32_t(files.size()));
        put64(head, name_table);
        if (ba2_version == 2 || ba2_version == 3) put64(head, 1);
        if (ba2_version == 3) put32(head, codec == Codec::LZ4 ? 3 : 0);
        for (std::size_t fi = 0; fi < files.size(); ++fi) {
            const auto& f = files[fi];
            std::string dir, file;
            split_dir_name(f.name, dir, file);
            const auto dot = file.rfind('.');
            const std::string stem = dot == std::string::npos ? file : file.substr(0, dot);
            const std::string ext =
                dot == std::string::npos ? std::string() : lower_ascii(file.substr(dot + 1));
            put32(head, fo4_hash(stem));
            for (std::size_t k = 0; k < 4; ++k) put8(head, k < ext.size() ? std::uint8_t(ext[k]) : 0);
            put32(head, fo4_hash(dir));
            put8(head, 0); // mod index
            if (!dx10) {
                const auto& p = placed[fi][0];
                put8(head, 1);
                put16(head, 16);
                put64(head, p.offset);
                put32(head, p.packed);
                put32(head, p.size);
                put32(head, 0xBAADF00Du);
            } else {
                put8(head, std::uint8_t(f.blocks.size()));
                put16(head, 24);
                put16(head, f.height);
                put16(head, f.width);
                put8(head, f.mips);
                put8(head, f.dxgi);
                put8(head, f.dds_flags);
                put8(head, f.tile_mode);
                for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                    const auto& p = placed[fi][bi];
                    put64(head, p.offset);
                    put32(head, p.packed);
                    put32(head, p.size);
                    put16(head, f.blocks[bi].start_mip);
                    put16(head, f.blocks[bi].end_mip);
                    put32(head, 0xBAADF00Du);
                }
            }
        }
        head.resize(std::size_t(data_start), 0); // unused chunk room stays zero
    }
    if (head.size() != data_start) fail("internal error: header size");

    std::uint64_t written;
    if (direct) {
        written = cursor; // header room and data are already in the archive
    } else {
        // Stream the archive: header, data blocks in write order.
        out.write(head.data(), head.size());
        written = head.size();
        Bytes buffer;
        for (const std::size_t fi : write_order) {
            const auto& f = files[fi];
            for (std::size_t bi = 0; bi < f.blocks.size(); ++bi) {
                const auto& p = placed[fi][bi];
                if (!p.written) continue;
                if (p.offset != written) fail("internal error: data offset");
                const auto& b = f.blocks[bi];
                Bytes prefix;
                if (embed_names) {
                    const auto lowered = lower_ascii(f.name);
                    put8(prefix, std::uint8_t(lowered.size()));
                    put_bytes(prefix, lowered);
                }
                if (is_bsa(type) && f.compress) put32(prefix, b.usize);
                if (!prefix.empty()) out.write(prefix.data(), prefix.size());
                buffer.resize(std::min<std::size_t>(b.stored, 4u << 20));
                for (std::uint64_t pos = 0; pos < b.stored;) {
                    const auto n = std::size_t(std::min<std::uint64_t>(buffer.size(), b.stored - pos));
                    spool.read(b.at + pos, buffer.data(), n);
                    out.write(buffer.data(), n);
                    pos += n;
                }
                written += prefix.size() + b.stored;
            }
        }
        if (written != cursor) fail("internal error: archive size");
    }
    if (is_ba2(type)) { // the name table follows the data
        Bytes table;
        for (const auto& f : files) {
            std::string n = f.name;
            for (char& c : n)
                if (c == '\\') c = '/';
            put16(table, std::uint16_t(n.size()));
            put_bytes(table, n);
        }
        out.write(table.data(), table.size());
        written += table.size();
    }
    if (direct) { // fill in the header room
        seekable->seek(0);
        out.write(head.data(), head.size());
        seekable->seek(written);
    }
    result.archive_size = written;
    return result;
}

} // namespace sevenbsa::bsarch
