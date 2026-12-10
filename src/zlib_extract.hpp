#pragma once

#include "ba2_core.hpp"
#include "scratch_buffer.hpp"
#include <algorithm>
#include <stdexcept>
#ifdef SEVENBSA_HAVE_LIBDEFLATE
#include <libdeflate.h>
#endif

namespace sevenbsa::detail {
// The fast path never uses more payload scratch than two existing I/O
// buffers, capped at 2 MiB. No changes to worker reservations are needed.
// A false return means *no* reads, writes or callbacks have occurred.
inline bool try_extract_libdeflate(RandomAccessReader& reader, std::uint64_t offset,
                                   std::uint64_t packed_size, std::uint64_t unpacked_size,
                                   SequentialWriter& out, std::size_t buffer_size,
                                   const std::function<void(std::uint64_t)>& progress,
                                   std::uint64_t progress_base, const std::string& path) {
#ifdef SEVENBSA_HAVE_LIBDEFLATE
    constexpr std::uint64_t cap = 2ull << 20;
    const auto limit = 2 * std::min<std::uint64_t>(buffer_size, cap / 2);
    // Allocate one byte even for empty output (non-null output pointer).
    const auto output_capacity = std::max<std::uint64_t>(unpacked_size, 1);
    if (!packed_size || !buffer_size || packed_size > limit || output_capacity > limit - packed_size)
        return false;
    using Decoder = std::unique_ptr<libdeflate_decompressor, decltype(&libdeflate_free_decompressor)>;
    Decoder decoder(libdeflate_alloc_decompressor(), &libdeflate_free_decompressor);
    if (!decoder) return false; // Streaming zlib can still succeed.
    ScratchBuffer<std::uint8_t> input(static_cast<std::size_t>(packed_size));
    ScratchBuffer<std::uint8_t> output(static_cast<std::size_t>(output_capacity));
    for (std::size_t pos = 0; pos < input.size();) {
        const auto n = std::min(buffer_size, input.size() - pos);
        reader.read_at(offset + pos, input.data() + pos, n);
        pos += n;
    }
    std::size_t consumed = 0, produced = 0;
    const auto rc =
        libdeflate_zlib_decompress_ex(decoder.get(), input.data(), input.size(), output.data(),
                                      static_cast<std::size_t>(unpacked_size), &consumed, &produced);
    if (rc != LIBDEFLATE_SUCCESS)
        throw std::runtime_error("invalid zlib stream or decompressed size mismatch: " + path);
    if (consumed != input.size()) throw std::runtime_error("compressed member has trailing data: " + path);
    if (produced != unpacked_size) throw std::runtime_error("decompressed size mismatch: " + path);
    // Do not expose unverified bytes; retain bounded writes and cancellation
    // callbacks. The one-shot decode itself is bounded by the cap above.
    for (std::size_t pos = 0; pos < produced;) {
        const auto n = std::min(buffer_size, produced - pos);
        out.write(output.data() + pos, n);
        pos += n;
        if (progress) progress(progress_base + pos);
    }
    if (progress && produced == 0) progress(progress_base);
    return true;
#else
    (void)reader;
    (void)offset;
    (void)packed_size;
    (void)unpacked_size;
    (void)out;
    (void)buffer_size;
    (void)progress;
    (void)progress_base;
    (void)path;
    return false;
#endif
}
} // namespace sevenbsa::detail
