#pragma once
#include "ba2_core.hpp"
#include "scratch_buffer.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <stdexcept>
namespace sevenbsa::detail {
inline constexpr std::uint64_t raw_lz4_stream_threshold = 16ull << 20;
inline bool stream_raw_lz4(std::uint64_t decoded) noexcept {
    return decoded >= raw_lz4_stream_threshold;
}
// Raw LZ4 blocks need only 65535 bytes of prior output. The caller checks
// format-specific size limits. Use bounded windows and exact input/output checks.
inline void extract_raw_lz4_stream(RandomAccessReader& reader, std::uint64_t offset,
                                   std::uint32_t packed_size, std::uint32_t unpacked_size,
                                   SequentialWriter& out, const std::function<void(std::uint64_t)>& progress,
                                   std::uint64_t base) {
    constexpr std::size_t chunk = 256u << 10, history = 64u << 10;
    auto bad = []() {
        throw std::runtime_error("invalid streaming raw LZ4 block or decompressed size mismatch");
    };
    if (!packed_size || offset > UINT64_MAX - packed_size) bad();
    ScratchBuffer<std::uint8_t> in(std::min<std::size_t>(chunk, packed_size)), window(history + chunk);
    std::size_t ip = 0, avail = 0, pos = 0, kept = 0;
    std::uint64_t loaded = 0, consumed = 0, produced = 0;
    auto fill = [&]() {
        if (loaded == packed_size) bad();
        avail = static_cast<std::size_t>(std::min<std::uint64_t>(in.size(), packed_size - loaded));
        reader.read_at(offset + loaded, in.data(), avail);
        loaded += avail;
        ip = 0;
    };
    auto byte = [&]() {
        if (ip == avail) fill();
        ++consumed;
        return in.data()[ip++];
    };
    auto length = [&](std::uint64_t n) {
        if (n == 15) {
            std::uint8_t b;
            do {
                b = byte();
                n += b;
                if (n > unpacked_size) bad();
            } while (b == 255);
        }
        return n;
    };
    auto flush = [&]() {
        const auto n = pos - kept;
        if (n) {
            out.write(window.data() + kept, n);
            if (progress) progress(base + produced);
        }
        const auto retain = std::min(history, pos);
        std::memmove(window.data(), window.data() + pos - retain, retain);
        pos = kept = retain;
    };
    bool matched = false;
    for (;;) {
        const auto token = byte();
        auto literals = length(token >> 4);
        const auto final_literals = literals;
        if (literals > packed_size - consumed || literals > unpacked_size - produced) bad();
        while (literals) {
            if (pos == window.size()) flush();
            if (ip == avail) fill();
            const auto n = static_cast<std::size_t>(
                std::min<std::uint64_t>({literals, avail - ip, window.size() - pos}));
            std::memcpy(window.data() + pos, in.data() + ip, n);
            ip += n;
            consumed += n;
            pos += n;
            produced += n;
            literals -= n;
        }
        if (consumed == packed_size) {
            if (produced != unpacked_size || (matched && final_literals < 5) ||
                (!unpacked_size && token != 0))
                bad();
            break;
        }
        if (unpacked_size - produced < 12 || packed_size - consumed < 2) bad();
        const auto lo = byte();
        const auto hi = byte();
        const auto distance = static_cast<std::size_t>(lo | (unsigned(hi) << 8));
        if (!distance || distance > produced || distance > pos) bad();
        auto match = length(token & 15) + 4;
        if (match > unpacked_size - produced - 5) bad();
        matched = true;
        while (match) {
            if (pos == window.size()) flush();
            const auto n = static_cast<std::size_t>(std::min<std::uint64_t>(match, window.size() - pos));
            auto written = std::min(n, distance);
            std::memcpy(window.data() + pos, window.data() + pos - distance, written);
            while (written < n) {
                const auto step = std::min(written, n - written);
                std::memcpy(window.data() + pos + written, window.data() + pos, step);
                written += step;
            }
            pos += n;
            produced += n;
            match -= n;
        }
    }
    if (pos != kept) out.write(window.data() + kept, pos - kept);
    if (progress) progress(base + produced);
}
} // namespace sevenbsa::detail
