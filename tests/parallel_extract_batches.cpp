#include "parallel_extract.hpp"
#include <iostream>
#include <thread>
#include <chrono>
#include <atomic>
#include <stdexcept>
using namespace sevenbsa;
namespace pe = parallel_extract;
using U64 = std::uint64_t;
static void check(bool b, const char* why) {
    if (!b) throw std::runtime_error(why);
}
struct HostReader : RandomAccessReader {
    std::thread::id owner = std::this_thread::get_id();
    std::vector<std::uint8_t> bytes;
    U64 reads = 0;
    bool fail = false;
    explicit HostReader(std::size_t n) : bytes(n) {
        for (std::size_t i = 0; i < n; ++i) bytes[i] = static_cast<std::uint8_t>(i * 31);
    }
    std::optional<U64> size() const override { return bytes.size(); }
    void read_at(U64 off, void* out, std::size_t n) override {
        check(std::this_thread::get_id() == owner, "off-thread host read");
        ++reads;
        if (fail && off == 1024) throw std::runtime_error("injected stage read failure");
        if (off > bytes.size() || n > bytes.size() - off) throw std::runtime_error("out of range");
        std::memcpy(out, bytes.data() + off, n);
    }
};
int main() {
    try {
        HostReader host(8192);
        pe::Pool pool(4);
        std::vector<pe::Plan> plans;
        for (std::size_t i = 0; i < 8; ++i)
            plans.push_back({i, 1024, 16 * pe::MiB + 2048, true, {{i * 1024, 1024}}});
        auto owner = std::this_thread::get_id();
        auto poll = [&] { check(std::this_thread::get_id() == owner, "off-thread poll"); };
        auto decode = [&](RandomAccessReader& r, std::size_t i, SequentialWriter& w,
                          const std::function<void(U64)>& progress) {
            check(std::this_thread::get_id() != owner, "worker not on background thread");
            std::vector<std::uint8_t> b(1024);
            r.read_at(i * 1024, b.data(), b.size());
            w.write(b.data(), b.size());
            progress(1024);
        };
        for (unsigned j = 0; j < 20; ++j) {
            auto r = pe::run_batch(pool, host, plans, false, 512 * pe::MiB, decode, poll);
            for (std::size_t i = 0; i < r.size(); ++i) {
                check(!r[i].error && r[i].count == 1024, "wrong staged result");
                check(std::equal(r[i].decoded.begin(), r[i].decoded.end(), host.bytes.begin() + i * 1024),
                      "wrong decoded bytes");
            }
        }
        auto test = pe::run_batch(pool, host, plans, true, 512 * pe::MiB, decode, poll);
        for (auto& r : test)
            check(!r.error && r.count == 1024 && r.decoded.empty(), "test mode output allocation");
        host.fail = true;
        auto bad = pe::run_batch(pool, host, plans, false, 512 * pe::MiB, decode, poll);
        check(bool(bad[1].error), "stage failure missing");
        for (std::size_t i = 0; i < bad.size(); ++i)
            if (i != 1) check(!bad[i].error, "stage failure contaminated peer");
        host.fail = false;
        auto previous = host.reads;
        bool rejected = false;
        try {
            pe::run_batch(pool, host, plans, false, 1, decode, poll);
        } catch (const std::invalid_argument&) {
            rejected = true;
        }
        check(rejected && previous == host.reads, "budget rejection occurred after read");
        // Inject cancellation while workers are active; pool must join the
        // assigned work before unwinding and accept another batch afterward.
        std::atomic<bool> started{false};
        auto slow = [&](RandomAccessReader& r, std::size_t i, SequentialWriter& w,
                        const std::function<void(U64)>& progress) {
            started.store(true);
            for (int j = 0; j < 10; ++j) {
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
                progress(0);
            }
            decode(r, i, w, progress);
        };
        bool cancelled = false;
        try {
            pe::run_batch(pool, host, plans, false, 512 * pe::MiB, slow, [&] {
                poll();
                if (started.load()) throw std::runtime_error("cancel");
            });
        } catch (const std::runtime_error&) {
            cancelled = true;
        }
        check(cancelled, "cancellation missing");
        auto again = pe::run_batch(pool, host, plans, false, 512 * pe::MiB, decode, poll);
        for (auto& r : again) check(!r.error && r.count == 1024, "pool not reusable after cancellation");
        // Exact-range sharing: same physical bytes, different member IDs.
        std::vector<pe::Plan> shared;
        for (std::size_t i = 0; i < 8; ++i)
            shared.push_back({i, 1024, 16 * pe::MiB + 2048, true, {{0, 1024}}});
        auto shared_decode = [&](RandomAccessReader& r, std::size_t, SequentialWriter& w,
                                 const std::function<void(U64)>& progress) {
            std::vector<std::uint8_t> b(1024);
            r.read_at(0, b.data(), b.size());
            w.write(b.data(), b.size());
            progress(1024);
        };
        auto reads = host.reads;
        auto sr = pe::run_batch(pool, host, shared, false, 512 * pe::MiB, shared_decode, poll);
        check(host.reads == reads + 1, "shared packed range was read more than once");
        for (auto& r : sr)
            check(!r.error && r.count == 1024 &&
                      std::equal(r.decoded.begin(), r.decoded.end(), host.bytes.begin()),
                  "shared range output mismatch");
        // Identical semantic identity shares decoded bytes as well as input.
        for (auto& p : shared) p.identity = {99};
        std::atomic<unsigned> decodes{0};
        auto counted = [&](RandomAccessReader& r, std::size_t i, SequentialWriter& w,
                           const std::function<void(U64)>& progress) {
            ++decodes;
            shared_decode(r, i, w, progress);
        };
        auto aliases = pe::run_batch(pool, host, shared, false, shared[0].reserve, counted, poll);
        check(decodes == 1, "aliased result was decoded more than once");
        for (auto& x : aliases)
            check(!x.error && x.count == 1024 && x.decoded.data() == aliases[0].decoded.data(),
                  "decoded data not shared");
        // Different semantic metadata must never be treated as an alias.
        shared.back().identity = {100};
        decodes = 0;
        auto mixed = pe::run_batch(pool, host, shared, false, 2 * shared[0].reserve, counted, poll);
        check(decodes == 2 && mixed.back().decoded.data() != mixed[0].decoded.data(),
              "different metadata was aliased");
        // A shared failure is propagated to every alias without output.
        shared.back().identity = {99};
        auto fail_alias = pe::run_batch(
            pool, host, shared, false, shared[0].reserve,
            [](RandomAccessReader&, std::size_t, SequentialWriter&, const std::function<void(U64)>&) {
                throw std::runtime_error("injected alias error");
            },
            poll);
        for (auto& x : fail_alias) check(x.error && x.decoded.empty(), "alias failure exposed output");
        decodes = 0;
        auto test_alias = pe::run_batch(pool, host, shared, true, shared[0].reserve, counted, poll);
        check(decodes == 1, "test alias decoded repeatedly");
        for (auto& x : test_alias)
            check(!x.error && x.decoded.empty() && x.count == 1024, "test alias mismatch");
        // No partial/uninitialized result may escape a failed or short decode.
        auto short_decode = [](RandomAccessReader&, std::size_t, SequentialWriter& w,
                               const std::function<void(U64)>&) {
            const std::uint8_t x = 1;
            w.write(&x, 1);
        };
        auto short_results = pe::run_batch(pool, host, shared, false, 512 * pe::MiB, short_decode, poll);
        for (auto& r : short_results)
            check(r.error && r.decoded.empty(), "short decode exposed partial buffer");
        std::cout << "PASS 20 deterministic batches, test mode, stage failure, memory rejection, worker "
                     "cancellation, reuse, exact-range sharing and short-output rejection\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
