#pragma once
// DDS rules of BSArch v1.1 (xEdit Core/wbDDS.pas and the texture parts of Core/wbBSArchive.pas),
// reimplemented so that 7BSA packs and unpacks textures to exactly the bytes BSArch produces:
// - which DXGI format a DDS header maps to, and the size of each mip level;
// - how a texture is checked and split into BA2 DX10 chunks when packing;
// - the DDS header BSArch writes in front of the texture data when unpacking a DX10 BA2.
// The tables below were generated from wbDDS.pas; the DXGI numbers are the Win32 DXGI_FORMAT values.

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

namespace sevenbsa::bsarch_dds {

constexpr std::size_t kLegacyHeaderSize = 128; // "DDS " + DDS_HEADER
constexpr std::size_t kDx10HeaderSize = 20;    // DDS_HEADER_DXT10
constexpr std::size_t kXboxHeaderSize = 16;    // XBOX extension after the DX10 header
constexpr std::size_t kMaxHeaderSize = kLegacyHeaderSize + kDx10HeaderSize + kXboxHeaderSize;
constexpr std::uint32_t kMaxDxgi = 115; // DXGI_FORMAT_B4G4R4A4_UNORM, the last format BSArch knows

// Field offsets inside the 128-byte legacy header (the magic is at 0).
enum : std::size_t {
    kSize = 4,
    kFlags = 8,
    kHeight = 12,
    kWidth = 16,
    kPitchOrLinearSize = 20,
    kDepth = 24,
    kMipMapCount = 28,
    kPfSize = 76,
    kPfFlags = 80,
    kPfFourCC = 84,
    kPfBitCount = 88,
    kPfRMask = 92,
    kPfGMask = 96,
    kPfBMask = 100,
    kPfAMask = 104,
    kCaps = 108,
    kCaps2 = 112,
    // DDS_HEADER_DXT10 at 128 and the XBOX extension at 148
    kDxgiFormat = 128,
    kResourceDimension = 132,
    kMiscFlag = 136,
    kArraySize = 140,
    kTileMode = 148,
    kXdkVer = 160,
};

constexpr std::uint32_t DDSD_CAPS = 0x1, DDSD_HEIGHT = 0x2, DDSD_WIDTH = 0x4, DDSD_PITCH = 0x8,
                        DDSD_PIXELFORMAT = 0x1000, DDSD_MIPMAPCOUNT = 0x20000, DDSD_LINEARSIZE = 0x80000,
                        DDSD_DEPTH = 0x800000;
constexpr std::uint32_t DDSCAPS_COMPLEX = 0x8, DDSCAPS_TEXTURE = 0x1000, DDSCAPS_MIPMAP = 0x400000;
constexpr std::uint32_t DDSCAPS2_CUBEMAP = 0x200, DDSCAPS2_CUBEMAP_ALLFACES = 0xFC00,
                        DDSCAPS2_VOLUME = 0x200000;
constexpr std::uint32_t DDPF_ALPHAPIXELS = 0x1, DDPF_ALPHA = 0x2, DDPF_FOURCC = 0x4, DDPF_RGB = 0x40,
                        DDPF_LUMINANCE = 0x20000, DDPF_BUMPDUDV = 0x80000;
constexpr std::uint32_t DDS_DIMENSION_TEXTURE2D = 3, DDS_RESOURCE_MISC_TEXTURECUBE = 0x4;

constexpr std::uint32_t fourcc(const char (&s)[5]) {
    return std::uint32_t(std::uint8_t(s[0])) | (std::uint32_t(std::uint8_t(s[1])) << 8) |
           (std::uint32_t(std::uint8_t(s[2])) << 16) | (std::uint32_t(std::uint8_t(s[3])) << 24);
}

inline std::uint32_t rd32(const std::uint8_t* p) {
    return std::uint32_t(p[0]) | (std::uint32_t(p[1]) << 8) | (std::uint32_t(p[2]) << 16) |
           (std::uint32_t(p[3]) << 24);
}
inline void wr32(std::uint8_t* p, std::uint32_t v) {
    p[0] = std::uint8_t(v);
    p[1] = std::uint8_t(v >> 8);
    p[2] = std::uint8_t(v >> 16);
    p[3] = std::uint8_t(v >> 24);
}

// TwbDDS.GetBitsPerPixel, indexed by DXGI format 0..115.
inline std::uint32_t bits_per_pixel(std::uint32_t dxgi) {
    static constexpr std::uint8_t table[kMaxDxgi + 1] = {
        0,  128, 128, 128, 128, 96, 96, 96, 96, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 64, 32,
        32, 32,  32,  32,  32,  32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32, 32,
        16, 16,  16,  16,  16,  16, 16, 16, 16, 16, 16, 16, 8,  8,  8,  8,  8,  8,  1,  32, 32, 32, 4,  4,
        4,  8,   8,   8,   8,   8,  8,  4,  4,  4,  8,  8,  8,  16, 16, 32, 32, 32, 32, 32, 32, 32, 8,  8,
        8,  8,   8,   8,   32,  32, 64, 12, 24, 24, 12, 32, 64, 64, 12, 8,  8,  8,  16, 16};
    return dxgi <= kMaxDxgi ? table[dxgi] : 0;
}

// TwbDDS.IsCompressed: the BC1..BC7 block formats.
inline bool is_block_compressed(std::uint32_t dxgi) {
    return (dxgi >= 70 && dxgi <= 84) || (dxgi >= 94 && dxgi <= 99);
}

// TwbDDS.DXGI_DX9: formats that SetUpHeader writes without the DX10 extension.
inline bool is_dx9_format(std::uint32_t dxgi) {
    switch (dxgi) {
    case 28:
    case 49:
    case 61:
    case 65:
    case 71:
    case 74:
    case 77:
    case 80:
    case 81:
    case 83:
    case 84:
    case 85:
    case 86:
    case 87:
    case 88:
        return true;
    default:
        return false;
    }
}

// TwbDDS.GetMipSize(aWidth, aHeight, aDXGI, aMip).
inline std::int64_t mip_size(std::uint32_t width, std::uint32_t height, std::uint32_t dxgi, int mip) {
    if (mip > 31) mip = 31;
    std::int64_t w = std::int64_t(width) >> mip;
    std::int64_t h = std::int64_t(height) >> mip;
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    switch (dxgi) {
    case 68:
    case 69:
    case 107: // R8G8_B8G8, G8R8_G8B8, YUY2
        return ((w + 1) >> 1) * 4 * h;
    case 108:
    case 109: // Y210, Y216
        return ((w + 1) >> 1) * 8 * h;
    case 103:
    case 106: // NV12, 420_OPAQUE
        return ((w + 1) >> 1) * 2 * (h + ((h + 1) >> 1));
    case 104:
    case 105: // P010, P016
        return ((w + 1) >> 1) * 4 * (h + ((h + 1) >> 1));
    case 110: // NV11
        return ((w + 3) >> 2) * 4 * h * 2;
    default:
        if (is_block_compressed(dxgi)) return ((w + 3) / 4) * ((h + 3) / 4) * bits_per_pixel(dxgi) * 2;
        return ((w * bits_per_pixel(dxgi) + 7) / 8) * h;
    }
}

// --- Parsing a DDS file (packing) ---------------------------------------------------------------

inline std::uint32_t pf_fourcc(const std::uint8_t* d) {
    return rd32(d + kPfFourCC);
}
inline bool is_xbox(const std::uint8_t* d) {
    return pf_fourcc(d) == fourcc("XBOX");
}

// TwbDDS.GetHeaderSize: decided by the FourCC field alone, as BSArch does.
inline std::size_t header_size(const std::uint8_t* d) {
    std::size_t n = kLegacyHeaderSize;
    const auto cc = pf_fourcc(d);
    if (cc == fourcc("DX10") || cc == fourcc("XBOX")) n += kDx10HeaderSize;
    if (cc == fourcc("XBOX")) n += kXboxHeaderSize;
    return n;
}

// TwbDDS.IsDDS
inline bool is_dds(const std::uint8_t* d, std::size_t size) {
    return d && size >= kLegacyHeaderSize && std::memcmp(d, "DDS ", 4) == 0 && size >= header_size(d);
}

// TwbDDS.IsCubeMap (the DX10 header is only read when the FourCC announces it).
inline bool is_cubemap(const std::uint8_t* d) {
    if (rd32(d + kCaps2) & DDSCAPS2_CUBEMAP) return true;
    const auto cc = pf_fourcc(d);
    if (cc == fourcc("DX10") || cc == fourcc("XBOX"))
        return (rd32(d + kMiscFlag) & DDS_RESOURCE_MISC_TEXTURECUBE) != 0;
    return false;
}

// TwbDDS.GetDXGI: 0 (DXGI_FORMAT_UNKNOWN) when BSArch does not know the format.
inline std::uint32_t dxgi_format(const std::uint8_t* d) {
    const auto cc = pf_fourcc(d);
    const auto flags = rd32(d + kPfFlags);
    const auto bits = rd32(d + kPfBitCount);
    const auto r = rd32(d + kPfRMask), g = rd32(d + kPfGMask), b = rd32(d + kPfBMask), a = rd32(d + kPfAMask);
    auto mask = [&](std::uint32_t rr, std::uint32_t gg, std::uint32_t bb, std::uint32_t aa) {
        return r == rr && g == gg && b == bb && a == aa;
    };
    auto is_fourcc = [&](std::uint32_t want) { return (flags & DDPF_FOURCC) != 0 && cc == want; };
    // The first FourCCs are compared without checking DDPF_FOURCC, exactly as BSArch does.
    if (cc == fourcc("DXT1")) return 71;
    if (cc == fourcc("DXT3")) return 74;
    if (cc == fourcc("DXT5")) return 77;
    if (cc == fourcc("ATI1")) return 80;
    if (cc == fourcc("BC4U")) return 80;
    if (cc == fourcc("BC4S")) return 81;
    if (cc == fourcc("ATI2")) return 83;
    if (cc == fourcc("BC5U")) return 83;
    if (cc == fourcc("BC5S")) return 84;
    if (is_fourcc(fourcc("RGBG"))) return 68;
    if (is_fourcc(fourcc("GRGB"))) return 69;
    if (is_fourcc(fourcc("YUY2"))) return 107;
    if (is_fourcc(36)) return 11;  // D3DFMT_A16B16G16R16 -> R16G16B16A16_UNORM
    if (is_fourcc(110)) return 13; // D3DFMT_Q16W16V16U16 -> R16G16B16A16_SNORM
    if (is_fourcc(111)) return 54; // D3DFMT_R16F -> R16_FLOAT
    if (is_fourcc(112)) return 34; // D3DFMT_G16R16F -> R16G16_FLOAT
    if (is_fourcc(113)) return 10; // D3DFMT_A16B16G16R16F -> R16G16B16A16_FLOAT
    if (is_fourcc(114)) return 41; // D3DFMT_R32F -> R32_FLOAT
    if (is_fourcc(115)) return 16; // D3DFMT_G32R32F -> R32G32_FLOAT
    if (is_fourcc(116)) return 2;  // D3DFMT_A32B32G32R32F -> R32G32B32A32_FLOAT
    if (cc == fourcc("DX10") || cc == fourcc("XBOX")) {
        const auto f = std::int32_t(rd32(d + kDxgiFormat));
        return (f > 0 && f <= std::int32_t(kMaxDxgi)) ? std::uint32_t(f) : 0;
    }
    if (flags & DDPF_RGB) {
        switch (bits) {
        case 32:
            if (mask(0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)) return 28; // R8G8B8A8_UNORM
            if (mask(0x00FF0000, 0x0000FF00, 0x000000FF, 0xFF000000)) return 87; // B8G8R8A8_UNORM
            if (mask(0x00FF0000, 0x0000FF00, 0x000000FF, 0)) return 88;          // B8G8R8X8_UNORM
            if (mask(0x3FF00000, 0x000FFC00, 0x000003FF, 0xC0000000)) return 24; // R10G10B10A2_UNORM
            if (mask(0x0000FFFF, 0xFFFF0000, 0, 0)) return 35;                   // R16G16_UNORM
            if (mask(0xFFFFFFFF, 0, 0, 0)) return 41;                            // R32_FLOAT
            return 0;
        case 16:
            if (mask(0x7C00, 0x03E0, 0x001F, 0x8000)) return 86;  // B5G5R5A1_UNORM
            if (mask(0xF800, 0x07E0, 0x001F, 0)) return 85;       // B5G6R5_UNORM
            if (mask(0x0F00, 0x00F0, 0x000F, 0xF000)) return 115; // B4G4R4A4_UNORM
            if (mask(0x00FF, 0, 0, 0xFF00)) return 49;            // R8G8_UNORM
            if (mask(0xFFFF, 0, 0, 0)) return 56;                 // R16_UNORM
            return 0;
        case 8:
            if (mask(0xFF, 0, 0, 0)) return 61;                         // R8_UNORM
            if ((flags & DDPF_ALPHA) && mask(0, 0, 0, 0xFF)) return 65; // A8_UNORM
            return 0;
        default:
            return 0;
        }
    }
    if (flags & DDPF_LUMINANCE) {
        switch (bits) {
        case 16:
            if (mask(0xFFFF, 0, 0, 0)) return 56;      // R16_UNORM
            if (mask(0x00FF, 0, 0, 0xFF00)) return 49; // R8G8_UNORM
            return 0;
        case 8:
            if (mask(0xFF, 0, 0, 0)) return 61;        // R8_UNORM
            if (mask(0x00FF, 0, 0, 0xFF00)) return 49; // R8G8_UNORM
            return 0;
        default:
            return 0;
        }
    }
    if (flags & DDPF_ALPHA) return bits == 8 ? 65 : 0; // A8_UNORM
    if (flags & DDPF_BUMPDUDV) {
        switch (bits) {
        case 32:
            if (mask(0x000000FF, 0x0000FF00, 0x00FF0000, 0xFF000000)) return 31; // R8G8B8A8_SNORM
            if (mask(0x0000FFFF, 0xFFFF0000, 0, 0)) return 37;                   // R16G16_SNORM
            return 0;
        case 16:
            if (mask(0x00FF, 0xFF00, 0, 0)) return 51; // R8G8_SNORM
            return 0;
        default:
            return 0;
        }
    }
    return 0;
}

// TwbDDS.GetD3DFMT(...) = D3DFMT_R8G8B8: the only legacy format BSArch converts when packing.
inline bool is_r8g8b8(const std::uint8_t* d) {
    return (rd32(d + kPfFlags) & DDPF_RGB) && rd32(d + kPfBitCount) == 24 && rd32(d + kPfRMask) == 0xFF0000 &&
           rd32(d + kPfGMask) == 0xFF00 && rd32(d + kPfBMask) == 0xFF && rd32(d + kPfAMask) == 0;
}

// TwbDDS.ConvertR8G8B8toB8G8R8X8: 24-bit RGB becomes 32-bit BGRX with an opaque fourth byte.
// The output is one byte per pixel longer; bytes past the last whole pixel come out as zeros.
inline std::vector<std::uint8_t> convert_r8g8b8_to_b8g8r8x8(const std::uint8_t* d, std::size_t size) {
    const std::size_t head = header_size(d);
    const std::size_t pixels = (size - head) / 3;
    std::vector<std::uint8_t> out(size + pixels, 0);
    std::memcpy(out.data(), d, head);
    wr32(out.data() + kPfBitCount, 32);
    wr32(out.data() + kPitchOrLinearSize, rd32(out.data() + kWidth) * 4u);
    const std::uint8_t* src = d + head;
    std::uint8_t* dst = out.data() + head;
    for (std::size_t i = 0; i < pixels; ++i, src += 3, dst += 4) {
        dst[0] = src[0];
        dst[1] = src[1];
        dst[2] = src[2];
        dst[3] = 0xFF;
    }
    return out;
}

// TwbDDS.GetTileMode
inline std::uint32_t tile_mode(const std::uint8_t* d) {
    return is_xbox(d) ? rd32(d + kTileMode) : 8u;
}

// TwbCustomBSArchive.CheckDDSFitsRecord (BSArch's own error texts).
inline void check_fits_record(const std::uint8_t* d, const std::string& name) {
    if (rd32(d + kWidth) > 0xFFFF || rd32(d + kHeight) > 0xFFFF || rd32(d + kMipMapCount) > 0xFF)
        throw std::runtime_error("Texture size or mip count does not fit an archive record: " + name);
    bool not_2d = (rd32(d + kCaps2) & DDSCAPS2_VOLUME) != 0 ||
                  ((rd32(d + kFlags) & DDSD_DEPTH) != 0 && rd32(d + kDepth) > 1);
    const auto cc = pf_fourcc(d);
    if (cc == fourcc("DX10") || cc == fourcc("XBOX"))
        not_2d =
            not_2d || rd32(d + kResourceDimension) != DDS_DIMENSION_TEXTURE2D || rd32(d + kArraySize) > 1;
    if (not_2d) throw std::runtime_error("Only a 2D texture or a cubemap fits an archive record: " + name);
}

// TwbCustomBSArchive.GetDDSMipsSize(header, 0): the bytes all mip levels need (x6 for a cubemap).
inline std::int64_t mips_size(const std::uint8_t* d) {
    const auto dxgi = dxgi_format(d);
    std::uint32_t mips = rd32(d + kMipMapCount);
    if (mips == 0) mips = 1;
    std::int64_t total = 0;
    for (std::uint32_t m = 0; m < mips; ++m)
        total += mip_size(rd32(d + kWidth), rd32(d + kHeight), dxgi, int(m));
    if (is_cubemap(d)) total *= 6;
    return total;
}

// TwbCustomBSArchive.GetDDSMipChunkNum with BSArch's settings: at most 4 chunks, and a new chunk only
// while the current mip is at least 512x512 pixels.
inline std::uint32_t mip_chunk_count(std::int64_t width, std::int64_t height, std::int64_t mips) {
    std::uint32_t n = 1;
    if (mips == 0) ++mips;
    while (std::int64_t(n) < mips && n < 4 && width * height >= 512 * 512) {
        ++n;
        width /= 2;
        height /= 2;
    }
    return n;
}

// --- Rebuilding a DDS file (unpacking a DX10 BA2) ------------------------------------------------

// TwbBSFileEntry.DDSHeaderSize for a PC (or Xbox) texture.
inline std::size_t unpack_header_size(std::uint32_t dxgi, bool xbox) {
    std::size_t n = kLegacyHeaderSize;
    if (xbox || !is_dx9_format(dxgi)) {
        n += kDx10HeaderSize;
        if (xbox) n += kXboxHeaderSize;
    }
    return n;
}

// TwbDDS.SetUpHeader: `out` must hold unpack_header_size(dxgi, xbox) zero bytes.
inline void set_up_header(std::uint8_t* out, std::uint32_t dxgi, std::uint32_t width, std::uint32_t height,
                          std::uint32_t mip_count, bool cubemap, bool xbox,
                          std::uint32_t xbox_tile_mode = 0) {
    std::memcpy(out, "DDS ", 4);
    wr32(out + kSize, 124);
    wr32(out + kPfSize, 32);
    wr32(out + kWidth, width);
    wr32(out + kHeight, height);
    std::uint32_t flags = DDSD_CAPS | DDSD_PIXELFORMAT | DDSD_WIDTH | DDSD_HEIGHT | DDSD_MIPMAPCOUNT;
    std::uint32_t caps = DDSCAPS_TEXTURE;
    wr32(out + kDepth, 1);
    if (mip_count == 0) ++mip_count;
    wr32(out + kMipMapCount, mip_count);
    if (mip_count > 1) caps |= DDSCAPS_MIPMAP | DDSCAPS_COMPLEX;
    if (cubemap) {
        caps |= DDSCAPS_COMPLEX;
        wr32(out + kCaps2, DDSCAPS2_CUBEMAP | DDSCAPS2_CUBEMAP_ALLFACES);
    }
    auto linear_size = [&]() -> std::uint32_t {
        const auto n = mip_size(width, height, dxgi, 0);
        return n > 0xFFFFFFFFll ? 0xFFFFFFFFu : std::uint32_t(n);
    };
    auto row_pitch = [&]() -> std::uint32_t {
        switch (dxgi) {
        case 103:
        case 106:
            return ((width + 1) >> 1) * 2; // NV12, 420_OPAQUE
        case 104:
        case 105:
            return ((width + 1) >> 1) * 4; // P010, P016
        case 110:
            return ((width + 3) >> 2) * 4; // NV11
        default:
            return std::uint32_t(mip_size(width, 1, dxgi, 0));
        }
    };
    std::uint32_t pf_flags = 0, cc = 0, bits = 0, rm = 0, gm = 0, bm = 0, am = 0, pitch = 0;
    auto legacy_cc = [&](std::uint32_t code) {
        flags |= DDSD_LINEARSIZE;
        pf_flags = DDPF_FOURCC;
        cc = code;
        pitch = linear_size();
    };
    switch (dxgi) {
    case 71:
        legacy_cc(fourcc("DXT1"));
        break;
    case 74:
        legacy_cc(fourcc("DXT3"));
        break;
    case 77:
        legacy_cc(fourcc("DXT5"));
        break;
    case 81:
        legacy_cc(fourcc("BC4S"));
        break;
    case 80:
        legacy_cc(fourcc("BC4U"));
        break;
    case 84:
        legacy_cc(fourcc("BC5S"));
        break;
    case 83:
        legacy_cc(fourcc("BC5U"));
        break;
    case 72:
    case 75:
    case 78:
    case 95:
    case 96:
    case 98:
    case 99: // BC1/2/3 sRGB, BC6H, BC7
        legacy_cc(fourcc("DX10"));
        break;
    case 91:
    case 93:
    case 29:
    case 32:
    case 30: // B8G8R8A8/X8 sRGB, R8G8B8A8 sRGB/SINT/UINT
        flags |= DDSD_PITCH;
        pf_flags = DDPF_FOURCC;
        cc = fourcc("DX10");
        pitch = width * 4;
        break;
    case 28: // R8G8B8A8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_RGB | DDPF_ALPHAPIXELS;
        bits = 32, rm = 0x000000FF, gm = 0x0000FF00, bm = 0x00FF0000, am = 0xFF000000;
        pitch = width * 4;
        break;
    case 87: // B8G8R8A8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_RGB | DDPF_ALPHAPIXELS;
        bits = 32, rm = 0x00FF0000, gm = 0x0000FF00, bm = 0x000000FF, am = 0xFF000000;
        pitch = width * 4;
        break;
    case 88: // B8G8R8X8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_RGB;
        bits = 32, rm = 0x00FF0000, gm = 0x0000FF00, bm = 0x000000FF;
        pitch = width * 4;
        break;
    case 85: // B5G6R5_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_RGB;
        bits = 16, rm = 0xF800, gm = 0x07E0, bm = 0x001F;
        pitch = width * 2;
        break;
    case 86: // B5G5R5A1_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_RGB | DDPF_ALPHAPIXELS;
        bits = 16, rm = 0x7C00, gm = 0x03E0, bm = 0x001F, am = 0x8000;
        pitch = width * 2;
        break;
    case 49: // R8G8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_LUMINANCE | DDPF_ALPHAPIXELS;
        bits = 16, rm = 0x00FF, am = 0xFF00;
        pitch = width * 2;
        break;
    case 52:
    case 50: // R8G8_SINT, R8G8_UINT
        flags |= DDSD_PITCH;
        pf_flags = DDPF_FOURCC;
        cc = fourcc("DX10");
        pitch = width * 2;
        break;
    case 64:
    case 63:
    case 62: // R8_SINT, R8_SNORM, R8_UINT
        flags |= DDSD_PITCH;
        pf_flags = DDPF_FOURCC;
        cc = fourcc("DX10");
        pitch = width;
        break;
    case 65: // A8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_ALPHA;
        bits = 8, am = 0xFF;
        pitch = width;
        break;
    case 61: // R8_UNORM
        flags |= DDSD_PITCH;
        pf_flags = DDPF_LUMINANCE;
        bits = 8, rm = 0xFF;
        pitch = width;
        break;
    default:
        pf_flags = DDPF_FOURCC;
        cc = fourcc("DX10");
        if (is_block_compressed(dxgi)) {
            flags |= DDSD_LINEARSIZE;
            pitch = linear_size();
        } else {
            flags |= DDSD_PITCH;
            pitch = row_pitch();
        }
        break;
    }
    if (cc == fourcc("DX10") || xbox) {
        wr32(out + kDxgiFormat, dxgi);
        wr32(out + kResourceDimension, DDS_DIMENSION_TEXTURE2D);
        wr32(out + kArraySize, 1);
        if (cubemap) wr32(out + kMiscFlag, DDS_RESOURCE_MISC_TEXTURECUBE);
    }
    if (xbox) {
        pf_flags = DDPF_FOURCC;
        cc = fourcc("XBOX");
        bits = rm = gm = bm = am = 0;
        wr32(out + kTileMode, xbox_tile_mode);
        wr32(out + kXdkVer, 10705);
    }
    wr32(out + kFlags, flags);
    wr32(out + kPitchOrLinearSize, pitch);
    wr32(out + kCaps, caps);
    wr32(out + kPfFlags, pf_flags);
    wr32(out + kPfFourCC, cc);
    wr32(out + kPfBitCount, bits);
    wr32(out + kPfRMask, rm);
    wr32(out + kPfGMask, gm);
    wr32(out + kPfBMask, bm);
    wr32(out + kPfAMask, am);
}

} // namespace sevenbsa::bsarch_dds
