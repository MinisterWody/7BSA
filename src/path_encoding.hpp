#pragma once
#include <cstdint>
#include <string>
#include <stdexcept>
#include <filesystem>
#include <vector>
#include <algorithm>
#include "path_casefold.hpp"
namespace member_encoding {
enum class Mode { ascii, cp1252, cp1250, utf8 };
inline Mode parse(const std::string& s) {
    if (s == "ascii") return Mode::ascii;
    if (s == "cp1252") return Mode::cp1252;
    if (s == "cp1250") return Mode::cp1250;
    if (s == "utf8") return Mode::utf8;
    throw std::runtime_error("unknown member encoding");
}
inline constexpr uint32_t cp1252[128] = {
    0x20ac, 0x0,    0x201a, 0x192, 0x201e, 0x2026, 0x2020, 0x2021, 0x2c6,  0x2030, 0x160,  0x2039, 0x152,
    0x0,    0x17d,  0x0,    0x0,   0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x2dc,  0x2122,
    0x161,  0x203a, 0x153,  0x0,   0x17e,  0x178,  0xa0,   0xa1,   0xa2,   0xa3,   0xa4,   0xa5,   0xa6,
    0xa7,   0xa8,   0xa9,   0xaa,  0xab,   0xac,   0xad,   0xae,   0xaf,   0xb0,   0xb1,   0xb2,   0xb3,
    0xb4,   0xb5,   0xb6,   0xb7,  0xb8,   0xb9,   0xba,   0xbb,   0xbc,   0xbd,   0xbe,   0xbf,   0xc0,
    0xc1,   0xc2,   0xc3,   0xc4,  0xc5,   0xc6,   0xc7,   0xc8,   0xc9,   0xca,   0xcb,   0xcc,   0xcd,
    0xce,   0xcf,   0xd0,   0xd1,  0xd2,   0xd3,   0xd4,   0xd5,   0xd6,   0xd7,   0xd8,   0xd9,   0xda,
    0xdb,   0xdc,   0xdd,   0xde,  0xdf,   0xe0,   0xe1,   0xe2,   0xe3,   0xe4,   0xe5,   0xe6,   0xe7,
    0xe8,   0xe9,   0xea,   0xeb,  0xec,   0xed,   0xee,   0xef,   0xf0,   0xf1,   0xf2,   0xf3,   0xf4,
    0xf5,   0xf6,   0xf7,   0xf8,  0xf9,   0xfa,   0xfb,   0xfc,   0xfd,   0xfe,   0xff};
inline constexpr uint32_t cp1250[128] = {
    0x20ac, 0x0,    0x201a, 0x0,   0x201e, 0x2026, 0x2020, 0x2021, 0x0,    0x2030, 0x160,  0x2039, 0x15a,
    0x164,  0x17d,  0x179,  0x0,   0x2018, 0x2019, 0x201c, 0x201d, 0x2022, 0x2013, 0x2014, 0x0,    0x2122,
    0x161,  0x203a, 0x15b,  0x165, 0x17e,  0x17a,  0xa0,   0x2c7,  0x2d8,  0x141,  0xa4,   0x104,  0xa6,
    0xa7,   0xa8,   0xa9,   0x15e, 0xab,   0xac,   0xad,   0xae,   0x17b,  0xb0,   0xb1,   0x2db,  0x142,
    0xb4,   0xb5,   0xb6,   0xb7,  0xb8,   0x105,  0x15f,  0xbb,   0x13d,  0x2dd,  0x13e,  0x17c,  0x154,
    0xc1,   0xc2,   0x102,  0xc4,  0x139,  0x106,  0xc7,   0x10c,  0xc9,   0x118,  0xcb,   0x11a,  0xcd,
    0xce,   0x10e,  0x110,  0x143, 0x147,  0xd3,   0xd4,   0x150,  0xd6,   0xd7,   0x158,  0x16e,  0xda,
    0x170,  0xdc,   0xdd,   0x162, 0xdf,   0x155,  0xe1,   0xe2,   0x103,  0xe4,   0x13a,  0x107,  0xe7,
    0x10d,  0xe9,   0x119,  0xeb,  0x11b,  0xed,   0xee,   0x10f,  0x111,  0x144,  0x148,  0xf3,   0xf4,
    0x151,  0xf6,   0xf7,   0x159, 0x16f,  0xfa,   0x171,  0xfc,   0xfd,   0x163,  0x2d9};

inline std::vector<uint32_t> utf8_decode(const std::string& s) {
    std::vector<uint32_t> out;
    for (size_t i = 0; i < s.size();) {
        uint32_t a = static_cast<unsigned char>(s[i++]), c = a;
        unsigned n = 0;
        if (a < 0x80) {
        } else if (a >= 0xc2 && a <= 0xdf) {
            c = a & 31;
            n = 1;
        } else if (a >= 0xe0 && a <= 0xef) {
            c = a & 15;
            n = 2;
        } else if (a >= 0xf0 && a <= 0xf4) {
            c = a & 7;
            n = 3;
        } else
            throw std::runtime_error("invalid UTF-8 lead byte");
        for (unsigned j = 0; j < n; ++j) {
            if (i == s.size()) throw std::runtime_error("truncated UTF-8");
            auto b = static_cast<unsigned char>(s[i++]);
            if ((b & 0xc0) != 0x80) throw std::runtime_error("invalid UTF-8 continuation");
            c = (c << 6) | (b & 63);
        }
        if ((n == 1 && c < 0x80) || (n == 2 && c < 0x800) || (n == 3 && c < 0x10000) || c > 0x10ffff ||
            (c >= 0xd800 && c <= 0xdfff))
            throw std::runtime_error("invalid UTF-8 scalar");
        out.push_back(c);
    }
    return out;
}
inline void append_utf8(std::string& out, uint32_t c) {
    if (c < 0x80)
        out += static_cast<char>(c);
    else if (c < 0x800) {
        out += static_cast<char>(0xc0 | (c >> 6));
        out += static_cast<char>(0x80 | (c & 63));
    } else if (c < 0x10000) {
        out += static_cast<char>(0xe0 | (c >> 12));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    } else {
        out += static_cast<char>(0xf0 | (c >> 18));
        out += static_cast<char>(0x80 | ((c >> 12) & 63));
        out += static_cast<char>(0x80 | ((c >> 6) & 63));
        out += static_cast<char>(0x80 | (c & 63));
    }
}
inline std::string decode(const std::string& raw, Mode m) {
    if (m == Mode::utf8) {
        utf8_decode(raw);
        return raw;
    }
    std::string s;
    for (unsigned char c : raw) {
        uint32_t v = c;
        if (c >= 128) {
            if (m == Mode::ascii) throw std::runtime_error("non-ASCII member name; choose explicit encoding");
            v = (m == Mode::cp1252 ? cp1252 : cp1250)[c - 128];
            if (!v) throw std::runtime_error("undefined code page byte");
        }
        append_utf8(s, v);
    }
    return s;
}
inline std::string encode(const std::string& s, Mode m) {
    auto codes = utf8_decode(s);
    if (m == Mode::utf8) return s;
    std::string raw;
    for (auto c : codes) {
        if (c < 128) {
            raw += static_cast<char>(c);
            continue;
        }
        if (m == Mode::ascii) throw std::runtime_error("non-ASCII member name; choose explicit encoding");
        const auto* t = m == Mode::cp1252 ? cp1252 : cp1250;
        auto it = std::find(t, t + 128, c);
        if (it == t + 128) throw std::runtime_error("member name not representable in selected code page");
        raw += static_cast<char>(128 + (it - t));
    }
    return raw;
}
inline std::string safe(std::string p) {
    for (auto c : utf8_decode(p))
        if (c < 32 || (c >= 127 && c <= 159) || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|')
            throw std::runtime_error("unsafe member path");
    for (char& c : p) {
        if (c == '\\')
            c = '/';
        else if (c >= 'A' && c <= 'Z')
            c = static_cast<char>(c + 32);
    }
    if (p.empty() || p.front() == '/' || p.back() == '/') throw std::runtime_error("absolute or empty path");
    size_t at = 0;
    while (at < p.size()) {
        auto end = p.find('/', at);
        if (end == std::string::npos) end = p.size();
        auto c = p.substr(at, end - at);
        if (c.empty() || c == "." || c == ".." || c.back() == '.' || c.back() == ' ')
            throw std::runtime_error("unsafe path component");
        auto base = c.substr(0, c.find('.'));
        if (base == "con" || base == "prn" || base == "aux" || base == "nul" || base == "conin$" ||
            base == "conout$" ||
            ((base.starts_with("com") || base.starts_with("lpt")) &&
             (base.substr(3) == "\xc2\xb9" || base.substr(3) == "\xc2\xb2" || base.substr(3) == "\xc2\xb3" ||
              (base.size() == 4 && base[3] >= '0' && base[3] <= '9'))))
            throw std::runtime_error("reserved device name");
        at = end + 1;
    }
    return p;
}
inline std::string collision_key(const std::string& path) {
    std::string out;
    for (auto c : utf8_decode(path)) {
        auto it = std::lower_bound(std::begin(folds), std::end(folds), c,
                                   [](const FoldRow& x, uint32_t y) { return x.src < y; });
        if (it == std::end(folds) || it->src != c)
            append_utf8(out, c);
        else
            for (auto v : it->dst)
                if (v) append_utf8(out, v);
    }
    return out;
}
inline std::filesystem::path fs_path(const std::string& s) {
    return std::filesystem::path(std::u8string(s.begin(), s.end()));
}
inline std::string path_utf8(const std::filesystem::path& p) {
    auto s = p.generic_u8string();
    return std::string(s.begin(), s.end());
}
} // namespace member_encoding
