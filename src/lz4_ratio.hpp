#pragma once
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <vector>

namespace sevenbsa::detail {
// Conservative lower bound for independent LZ4 blocks. A match needs a
// token and a 16-bit offset; its first 18 bytes need no extension byte,
// and each additional extension byte can describe at most 255 bytes.
// A matched block needs its initial literals and five final literals.
// Increasing total literals or number of matches cannot lower this bound:
// adding one literal/match saves at most one extension byte.
inline std::size_t lz4_literal_extension(std::size_t n) noexcept {
    return n < 15 ? 0 : 1 + (n - 15) / 255;
}
inline std::size_t lz4_literal_size(std::size_t n) noexcept {
    return 1 + n + lz4_literal_extension(n);
}
inline std::size_t lz4_matched_lower_bound(std::size_t n, std::size_t initial) noexcept {
    if (initial > n || n - initial < 12) return lz4_literal_size(n);
    const auto literals = initial + 5;
    const auto remainder = n - literals;
    const auto ext = remainder > 18 ? 1 + (remainder - 19) / 255 : 0;
    return std::min(lz4_literal_size(n), literals + 4 + lz4_literal_extension(initial) + ext);
}
// Look for the first possible match start, using exact four-byte keys, not
// hashes as evidence of equality. If the bounded scan finds none, the lower
// bound on initial literals is just the number of scanned positions. Overlap
// is allowed, as in LZ4. No dictionary is present in our independent blocks.
inline bool lz4_proves_minimal(const void* input, std::size_t n, std::size_t packed, bool may_store) {
    const auto target = may_store ? std::min(n, packed) : packed;
    auto sufficient = [&](std::size_t lower) { return target <= (may_store ? std::min(n, lower) : lower); };
    if (n < 13) return sufficient(lz4_literal_size(n));
    if (sufficient(lz4_matched_lower_bound(n, 1))) return true;
    constexpr std::size_t max_scan = 4096;
    const auto scan = std::min(max_scan, n - 11); // legal starts 0..n-12 inclusive
    if (!sufficient(lz4_matched_lower_bound(n, scan))) return false;
    std::size_t capacity = 8;
    while (capacity < 2 * scan) capacity *= 2;
    std::vector<std::uint64_t> seen(capacity, 0);
    const auto* raw = static_cast<const std::uint8_t*>(input);
    for (std::size_t i = 0; i < scan; ++i) {
        std::uint32_t word;
        std::memcpy(&word, raw + i, sizeof(word));
        const std::uint64_t key = std::uint64_t(word) + 1;
        auto slot =
            static_cast<std::size_t>((std::uint64_t(word) * 0x9E3779B97F4A7C15ull) >> 32) & (capacity - 1);
        while (seen[slot] && seen[slot] != key) slot = (slot + 1) & (capacity - 1);
        if (seen[slot] == key) return sufficient(lz4_matched_lower_bound(n, i));
        seen[slot] = key;
    }
    return sufficient(lz4_matched_lower_bound(n, scan));
}
} // namespace sevenbsa::detail
