#pragma once
#include <cstdint>
#include <stdexcept>
#include <string_view>

namespace sevenbsa::detail {
// TES4-family lookup hash; shared by writing and embedded-name recovery.
inline std::uint64_t tes4_hash(std::string_view stem, std::string_view ext = {},
                               bool signed_recurrence = false) {
    if (stem.empty()) {
        if (!ext.empty()) throw std::runtime_error("empty file stem cannot be hashed");
        return 0;
    }
    if (stem.size() > 255) throw std::runtime_error("TES4 hash stem exceeds byte length");
    auto b = [&](std::size_t i) { return std::uint32_t(static_cast<unsigned char>(stem[i])); };
    std::uint32_t lo = b(stem.size() - 1) | (std::uint32_t(stem.size()) << 16) | (b(0) << 24);
    if (stem.size() > 2) lo |= b(stem.size() - 2) << 8;
    if (ext == ".kf") lo |= 0x80;
    if (ext == ".nif") lo |= 0x8000;
    if (ext == ".dds") lo |= 0x8080;
    if (ext == ".wav") lo |= 0x80000000u;
    // Oblivion v103 rolls signed bytes; v104/v105 use unsigned bytes.
    // The packed low word still uses unsigned byte values in all versions.
    auto roll = [signed_recurrence](std::string_view s) {
        std::uint32_t r = 0;
        for (unsigned char c : s) {
            const auto v =
                (signed_recurrence && c >= 128) ? std::uint32_t(std::int32_t(c) - 256) : std::uint32_t(c);
            r = r * 0x1003fu + v;
        }
        return r;
    };
    const auto middle = stem.size() > 3 ? stem.substr(1, stem.size() - 3) : std::string_view{};
    return (std::uint64_t(roll(middle) + roll(ext)) << 32) | lo;
}
} // namespace sevenbsa::detail
