#pragma once
#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "lz4_stream_extract.hpp"
#include "scratch_buffer.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <map>
#include <memory>
#include <limits>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <vector>

namespace sevenbsa::parallel_extract {
using U64 = std::uint64_t;
constexpr U64 MiB = 1ull << 20;
constexpr std::size_t buffer_size = 256u << 10;
struct Range {
    U64 offset, length;
    bool operator==(const Range&) const = default;
};
struct Plan {
    std::size_t index;
    U64 decoded, reserve;
    bool compressed = false;
    std::vector<Range> ranges;
    // Exact semantic decode identity, not a content hash. Empty disables reuse.
    std::vector<U64> identity;
};
inline bool same_decode(const Plan& a, const Plan& b) {
    return !a.identity.empty() && a.identity == b.identity && a.decoded == b.decoded &&
           a.compressed == b.compressed && a.ranges == b.ranges;
}
inline std::size_t decode_leader(const std::vector<Plan>& plans, const Plan& p, std::size_t before) {
    for (std::size_t j = 0; j < before; ++j)
        if (same_decode(plans[j], p)) return j;
    return before;
}
template <class Archive> Plan plan(const Archive& archive, std::size_t i, bool test) {
    const auto& e = archive.entries().at(i);
    Plan p{i, 0, 16 * MiB, false, {}};
    U64 extra = 0;
    using A = std::decay_t<Archive>;
    if constexpr (std::is_same_v<A, Ba2GnrlArchive>) {
        p.decoded = e.unpacked_size;
        p.compressed = e.compressed();
        p.ranges.push_back({e.offset, e.stored_size()});
        p.identity = {1, archive.version(), e.packed_size, e.unpacked_size};
        if (archive.version() == 3 && e.compressed() && !detail::stream_raw_lz4(e.unpacked_size))
            extra = e.stored_size() + p.decoded;
    } else if constexpr (std::is_same_v<A, Ba2Dx10Archive>) {
        p.decoded = e.reconstructed_size();
        p.compressed = e.any_compressed();
        p.identity = {2,          archive.version(), e.width, e.height,
                      e.num_mips, e.dxgi_format,     e.flags, e.tile_mode};
        for (const auto& c : e.chunks) {
            p.ranges.push_back({c.offset, c.stored_size()});
            p.identity.insert(p.identity.end(), {c.packed_size, c.unpacked_size, c.start_mip, c.end_mip});
            if (archive.version() == 3 && c.compressed() && !detail::stream_raw_lz4(c.unpacked_size))
                extra = std::max(extra, c.stored_size() + c.unpacked_size);
        }
    } else if constexpr (std::is_same_v<A, BsaArchive>) {
        p.decoded = e.unpacked_size;
        p.compressed = e.compressed;
        p.ranges.push_back({e.offset, e.stored_size});
        p.identity = {3, archive.version(), archive.embeds_file_names(), e.compressed};
    } else {
        p.decoded = e.size;
        p.ranges.push_back({e.offset, e.size});
        p.identity = {4};
    }
    auto add = [&](U64 n) {
        if (n > std::numeric_limits<U64>::max() - p.reserve)
            throw std::runtime_error("parallel reservation overflow");
        p.reserve += n;
    };
    add(extra);
    if (!test) add(p.decoded);
    for (const auto& r : p.ranges) add(r.length);
    return p;
}
// Exact-sized, uninitialized scratch. No byte is exposed before the checked
// read/decode fills it; failed results are cleared before delivery.
struct ByteBuffer {
    std::shared_ptr<detail::ScratchBuffer<std::uint8_t>> ptr;
    std::size_t length = 0;
    void resize(std::size_t n) {
        ptr = n ? std::make_shared<detail::ScratchBuffer<std::uint8_t>>(n) : nullptr;
        length = n;
    }
    void clear() {
        ptr.reset();
        length = 0;
    }
    std::size_t size() const { return length; }
    bool empty() const { return !length; }
    std::uint8_t* data() { return ptr ? ptr->data() : nullptr; }
    const std::uint8_t* data() const { return ptr ? ptr->data() : nullptr; }
    const std::uint8_t* begin() const { return data(); }
    const std::uint8_t* end() const { return length ? data() + length : data(); }
};
struct StagedReader final : RandomAccessReader {
    struct Segment {
        U64 offset;
        std::shared_ptr<const ByteBuffer> bytes;
    };
    std::optional<U64> source_size;
    std::vector<Segment> segments;
    std::optional<U64> size() const override { return source_size; }
    void read_at(U64 offset, void* out, std::size_t bytes) override {
        if (!bytes) return;
        for (const auto& s : segments) {
            if (offset < s.offset || offset - s.offset > s.bytes->size()) continue;
            const auto start = static_cast<std::size_t>(offset - s.offset);
            if (bytes > s.bytes->size() - start) continue;
            std::memcpy(out, s.bytes->data() + start, bytes);
            return;
        }
        throw std::runtime_error("parallel extraction read outside staged range");
    }
};
struct Result {
    ByteBuffer decoded;
    std::exception_ptr error;
    U64 count = 0;
};
struct Output final : SequentialWriter {
    Result& result;
    U64 expected;
    bool test;
    const std::atomic<bool>& cancel;
    Output(Result& r, U64 n, bool t, const std::atomic<bool>& c)
        : result(r), expected(n), test(t), cancel(c) {
        if (!test) {
            if (n > std::numeric_limits<std::size_t>::max())
                throw std::runtime_error("parallel output too large");
            result.decoded.resize(static_cast<std::size_t>(n));
        }
    }
    void write(const void* data, std::size_t n) override {
        if (cancel.load(std::memory_order_relaxed)) throw std::runtime_error("parallel extraction cancelled");
        if (n > expected - result.count) throw std::runtime_error("parallel output exceeds declared size");
        if (!test && n) std::memcpy(result.decoded.data() + result.count, data, n);
        result.count += n;
    }
};
// Owned by one Extract invocation. No pool thread touches a COM object.
// The work function remains immutable until every assigned job completes.
class Pool {
    std::mutex mutex_;
    std::condition_variable cv_;
    std::vector<std::thread> threads_;
    std::function<void(std::size_t)> work_;
    std::size_t next_ = 0, count_ = 0, remaining_ = 0;
    bool stop_ = false;
    std::exception_ptr failure_;
    void worker() {
        for (;;) {
            std::size_t i;
            {
                std::unique_lock lock(mutex_);
                cv_.wait(lock, [&] { return stop_ || next_ < count_; });
                if (stop_) return;
                i = next_++;
            }
            try {
                work_(i);
            } catch (...) {
                std::lock_guard lock(mutex_);
                if (!failure_) failure_ = std::current_exception();
            }
            {
                std::lock_guard lock(mutex_);
                --remaining_;
            }
            cv_.notify_all();
        }
    }
    void stop() noexcept {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        cv_.notify_all();
        for (auto& t : threads_)
            if (t.joinable()) t.join();
    }

public:
    explicit Pool(std::size_t count) {
        if (count < 1 || count > 64) throw std::invalid_argument("invalid extraction worker count");
        threads_.reserve(count);
        try {
            for (std::size_t i = 0; i < count; ++i) threads_.emplace_back([this] { worker(); });
        } catch (...) {
            stop();
            throw;
        }
    }
    ~Pool() { stop(); }
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;
    template <class Work, class Poll>
    void run(std::size_t n, Work work, Poll poll, std::atomic<bool>& cancel) {
        if (!n) return;
        {
            std::lock_guard lock(mutex_);
            work_ = std::move(work);
            failure_ = nullptr;
            next_ = 0;
            count_ = remaining_ = n;
        }
        cv_.notify_all();
        std::exception_ptr interrupted;
        {
            std::unique_lock lock(mutex_);
            while (remaining_) {
                if (cv_.wait_for(lock, std::chrono::milliseconds(25), [&] { return remaining_ == 0; })) break;
                if (interrupted) continue;
                lock.unlock();
                try {
                    poll();
                } catch (...) {
                    interrupted = std::current_exception();
                    cancel.store(true, std::memory_order_relaxed);
                }
                lock.lock();
            }
            work_ = {};
            next_ = count_ = 0;
        }
        if (interrupted) std::rethrow_exception(interrupted);
        if (failure_) std::rethrow_exception(failure_);
    }
};
// Runs only a pre-budgeted batch. All reads from source, polling, and later
// result delivery run on the calling thread. Workers touch only private
// staged ranges and results. A failed stage read becomes a per-item error;
// cancellation from poll always propagates after joining all workers.
template <class Decode, class Poll>
std::vector<Result> run_batch(Pool& pool, RandomAccessReader& source, const std::vector<Plan>& plans,
                              bool test, U64 budget, Decode decode, Poll poll) {
    U64 reserved = 0;
    std::vector<std::size_t> leaders(plans.size());
    for (std::size_t i = 0; i < plans.size(); ++i) {
        const auto& p = plans[i];
        leaders[i] = decode_leader(plans, p, i);
        if (leaders[i] != i) continue;
        if (p.reserve > budget - reserved) throw std::invalid_argument("parallel batch exceeds budget");
        reserved += p.reserve;
    }
    std::vector<Result> results(plans.size());
    std::vector<StagedReader> readers(plans.size());
    // Identical physical archive ranges can be staged once per batch.
    // Reservations stay conservative; shared bytes are immutable to workers.
    std::map<std::pair<U64, U64>, std::shared_ptr<const ByteBuffer>> staged_ranges;
    for (std::size_t i = 0; i < plans.size(); ++i) {
        if (leaders[i] != i) continue;
        auto& r = readers[i];
        r.source_size = source.size();
        try {
            for (auto range : plans[i].ranges) {
                if (range.length > std::numeric_limits<std::size_t>::max())
                    throw std::runtime_error("staging range too large");
                if (r.source_size &&
                    (range.offset > *r.source_size || range.length > *r.source_size - range.offset))
                    throw std::runtime_error("staging range outside archive");
                const auto key = std::make_pair(range.offset, range.length);
                auto hit = staged_ranges.find(key);
                if (hit != staged_ranges.end()) {
                    r.segments.push_back({range.offset, hit->second});
                    continue;
                }
                auto bytes = std::make_shared<ByteBuffer>();
                bytes->resize(static_cast<std::size_t>(range.length));
                for (U64 pos = 0; pos < range.length;) {
                    auto n = static_cast<std::size_t>(std::min<U64>(MiB, range.length - pos));
                    source.read_at(range.offset + pos, bytes->data() + pos, n);
                    pos += n;
                }
                // Publish only after every byte has been read successfully.
                staged_ranges.emplace(key, bytes);
                r.segments.push_back({range.offset, std::move(bytes)});
            }
        } catch (...) {
            results[i].error = std::current_exception();
        }
        poll();
    }
    staged_ranges.clear(); // Only active readers retain staged bytes.
    std::atomic<bool> cancel{false};
    pool.run(
        plans.size(),
        [&](std::size_t i) {
            if (leaders[i] != i) return;
            struct Release {
                StagedReader& r;
                ~Release() { r.segments.clear(); }
            } release{readers[i]};
            if (results[i].error) return;
            try {
                if (cancel.load(std::memory_order_relaxed))
                    throw std::runtime_error("parallel extraction cancelled");
                Output out(results[i], plans[i].decoded, test, cancel);
                decode(readers[i], plans[i].index, out, [&](U64) {
                    if (cancel.load(std::memory_order_relaxed))
                        throw std::runtime_error("parallel extraction cancelled");
                });
                if (results[i].count != plans[i].decoded)
                    throw std::runtime_error("parallel decoded size mismatch");
            } catch (...) {
                results[i].error = std::current_exception();
                results[i].decoded.clear();
            }
        },
        poll, cancel);
    // Publish immutable successful output (or the same validation failure)
    // to aliases only after all workers have completed. The host still gets
    // independent GetStream / PrepareOperation / SetOperationResult calls.
    for (std::size_t i = 0; i < plans.size(); ++i)
        if (leaders[i] != i) results[i] = results[leaders[i]];
    return results;
}
} // namespace sevenbsa::parallel_extract
