#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <stdexcept>
#include <thread>
#include <vector>
#include <string>
#include <fstream>
#include <filesystem>
using namespace sevenbsa;
using Bytes = std::vector<std::uint8_t>;
void require(bool b, const char* s) {
    if (!b) throw std::runtime_error(s);
}
struct Reader : SequentialReader {
    const Bytes& v;
    std::size_t pos = 0;
    std::thread::id owner;
    Reader(const Bytes& data, std::thread::id t) : v(data), owner(t) {}
    std::size_t read(void* p, std::size_t n) override {
        require(std::this_thread::get_id() == owner, "host reader called on worker");
        n = std::min(n, v.size() - pos);
        if (n) std::memcpy(p, v.data() + pos, n);
        pos += n;
        return n;
    }
};
struct Writer : SequentialWriter {
    Bytes v;
    std::thread::id owner = std::this_thread::get_id();
    void write(const void* p, std::size_t n) override {
        require(std::this_thread::get_id() == owner, "host writer called on worker");
        auto b = static_cast<const std::uint8_t*>(p);
        if (n) v.insert(v.end(), b, b + n);
    }
};
struct Random : RandomAccessReader {
    const Bytes& v;
    explicit Random(const Bytes& x) : v(x) {}
    std::optional<std::uint64_t> size() const override { return v.size(); }
    void read_at(std::uint64_t pos, void* p, std::size_t n) override {
        require(pos <= v.size() && n <= v.size() - pos, "random read out of range");
        if (n) std::memcpy(p, v.data() + pos, n);
    }
};
std::vector<InputEntry> make_inputs(const std::vector<Bytes>& data, std::vector<int>& opens,
                                    bool texture = false) {
    std::vector<InputEntry> v;
    auto owner = std::this_thread::get_id();
    for (std::size_t i = 0; i < data.size(); ++i) {
        InputEntry e;
        e.path = (texture ? "textures/" : "meshes/") + std::to_string(i) + (texture ? ".dds" : ".bin");
        e.declared_size = data[i].size();
        e.open = [&, i, owner]() {
            require(std::this_thread::get_id() == owner, "factory called on worker");
            require(++opens[i] == 1, "factory called more than once");
            return std::make_unique<Reader>(data[i], owner);
        };
        v.push_back(std::move(e));
    }
    return v;
}
template <class O>
void set_callbacks(O& o, std::vector<std::size_t>& staged, std::vector<std::size_t>& done,
                   std::uint64_t& prev) {
    auto owner = std::this_thread::get_id();
    o.progress = [&, owner](auto n) {
        require(std::this_thread::get_id() == owner, "progress called on worker");
        require(n >= prev, "nonmonotonic progress");
        prev = n;
    };
    o.input_consumed = [&, owner](auto i) {
        require(std::this_thread::get_id() == owner, "input consumed on worker");
        staged.push_back(i);
    };
    o.entry_complete = [&, owner](auto i) {
        require(std::this_thread::get_id() == owner, "entry complete on worker");
        done.push_back(i);
    };
}
template <class O, class W>
void roundtrip(O opt, W write, const std::vector<Bytes>& data, bool texture = false) {
    std::vector<int> opens(data.size());
    auto inputs = make_inputs(data, opens, texture);
    std::vector<std::size_t> staged, done;
    std::uint64_t prev = 0;
    set_callbacks(opt, staged, done, prev);
    Writer serial, parallel;
    opt.threads = 1;
    auto st = write(inputs, serial, opt);
    require(st.max_parallel_workers == 1, "serial scheduled unexpected workers");
    require(staged == done && done.size() == data.size(), "serial callbacks");
    std::fill(opens.begin(), opens.end(), 0);
    staged.clear();
    done.clear();
    prev = 0;
    opt.threads = 4;
    opt.worker_memory_budget = 512ull << 20;
    auto pt = write(inputs, parallel, opt);
    require(pt.max_parallel_workers >= 2 && pt.max_parallel_workers <= 4, "parallel scheduling missing");
    require(pt.peak_worker_reservation > 0 && pt.peak_worker_reservation <= opt.worker_memory_budget,
            "reservation exceeded budget");
    require(parallel.v == serial.v, "serial and parallel archive bytes differ");
    require(staged == done && done.size() == data.size(), "callback order or count");
    for (std::size_t i = 0; i < data.size(); ++i) {
        require(done[i] == i, "callback order");
        require(opens[i] == 1, "factory count");
    }
    require(prev == st.logical_input_bytes && prev == pt.logical_input_bytes, "logical progress mismatch");
    // With a budget too small for two workers, fall back to the original path.
    std::fill(opens.begin(), opens.end(), 0);
    staged.clear();
    done.clear();
    prev = 0;
    Writer limited;
    opt.worker_memory_budget = 1;
    auto lt = write(inputs, limited, opt);
    require(lt.max_parallel_workers == 1 && lt.peak_worker_reservation == 0, "budget did not force serial");
    require(limited.v == serial.v, "fallback output differs");
}
int main(int argc, char** argv) {
    try {
        std::vector<Bytes> data(8, Bytes(2 << 20));
        for (std::size_t j = 0; j < data.size(); ++j)
            for (std::size_t i = 0; i < data[j].size(); ++i)
                data[j][i] = std::uint8_t((i * 31 + j * 19) ^ (i >> 8));
        data[3] = data[0];
        GnrlWriteOptions g;
        roundtrip(g, Ba2GnrlWriter::write, data);
        g.share = false;
        roundtrip(g, Ba2GnrlWriter::write, data);
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        g.use_libdeflate = true;
        roundtrip(g, Ba2GnrlWriter::write, data);
        g.libdeflate_max_input_bytes = 1 << 20;
        g.allow_streaming_fallback = true;
        roundtrip(g, Ba2GnrlWriter::write, data);
#endif
#ifdef SEVENBSA_HAVE_LZ4
        g.version = 3;
        g.use_libdeflate = false;
        roundtrip(g, Ba2GnrlWriter::write, data);
#endif
        BsaWriteOptions b;
        b.version = 103;
        roundtrip(b, BsaWriter::write, data);
        b.version = 104;
        roundtrip(b, BsaWriter::write, data);
#ifdef SEVENBSA_HAVE_LZ4
        b.version = 105;
        roundtrip(b, BsaWriter::write, data);
#endif
        Tes3WriteOptions t;
        roundtrip(t, Tes3Writer::write, data);
        // Packaged tests can use an adjacent fixture or an explicit path;
        // source-tree CTest runs retain the compile-time source fallback.
        auto path = argc > 1 ? std::filesystem::path(argv[1])
                             : std::filesystem::absolute(std::filesystem::path(argv[0])).parent_path() /
                                   "parallel-writer-fixture.dds";
        if (argc <= 1 && !std::filesystem::exists(path))
            path = std::filesystem::path(SEVENBSA_SOURCE_DIR) /
                   "tests/fixtures/bsarch_all_formats/texture/textures/a.dds";
        std::ifstream f(path, std::ios::binary);
        Bytes dds((std::istreambuf_iterator<char>(f)), {});
        require(dds.size() > 128, "missing DDS fixture");
        std::vector<Bytes> textures(5, dds);
        Dx10WriteOptions d;
        d.version = 1;
        roundtrip(d, Ba2Dx10Writer::write, textures, true);
#ifdef SEVENBSA_HAVE_LZ4
        d.version = 3;
        roundtrip(d, Ba2Dx10Writer::write, textures, true);
#endif
        // Grouped small-file lanes must still preserve bytes, callback order,
        // factory affinity and memory reservations. Include many groups and a
        // partial final group, with changing sizes and identical payloads.
        std::vector<Bytes> tiny;
        for (std::size_t i = 0; i < 137; ++i) {
            tiny.emplace_back(32 + (i % 17) * 1024);
            for (std::size_t j = 0; j < tiny.back().size(); ++j)
                tiny.back()[j] = std::uint8_t(i % 7 + j % 43);
        }
        g = GnrlWriteOptions{};
        roundtrip(g, Ba2GnrlWriter::write, tiny);
        g.compress = false;
        roundtrip(g, Ba2GnrlWriter::write, tiny);
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        g = GnrlWriteOptions{};
        g.use_libdeflate = true;
        roundtrip(g, Ba2GnrlWriter::write, tiny);
#endif
#ifdef SEVENBSA_HAVE_LZ4
        g = GnrlWriteOptions{};
        g.version = 3;
        roundtrip(g, Ba2GnrlWriter::write, tiny);
        b = BsaWriteOptions{};
        b.version = 105;
        roundtrip(b, BsaWriter::write, tiny);
#endif
        roundtrip(Tes3WriteOptions{}, Tes3Writer::write, tiny);
        // Alternate stored and compressed members across grouped lanes.
        std::vector<int> tiny_opens(tiny.size());
        auto ti2 = make_inputs(tiny, tiny_opens);
        for (std::size_t i = 0; i < ti2.size(); ++i) ti2[i].compress = (i % 3 != 0);
        GnrlWriteOptions tg;
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        tg.use_libdeflate = true;
#endif
        Writer ts, tp;
        Ba2GnrlWriter::write(ti2, ts, tg);
        std::fill(tiny_opens.begin(), tiny_opens.end(), 0);
        tg.threads = 4;
        tg.worker_memory_budget = 256ull << 20;
        auto tstats = Ba2GnrlWriter::write(ti2, tp, tg);
        require(tp.v == ts.v, "mixed grouped lane bytes differ");
        require(tstats.max_parallel_workers >= 2 && tstats.peak_worker_reservation <= tg.worker_memory_budget,
                "mixed grouped lane budget");
        std::fill(tiny_opens.begin(), tiny_opens.end(), 0);
        tg.entry_complete = [](auto i) {
            if (i == 2) throw std::runtime_error("group cancel");
        };
        Writer tc;
        bool groupcancel = false;
        try {
            Ba2GnrlWriter::write(ti2, tc, tg);
        } catch (const std::exception&) {
            groupcancel = true;
        }
        require(groupcancel && tc.v.empty(), "grouped cancellation emitted output");
        // Large forward-only streams exercise raw fallback in both serial and
        // staged parallel writers. No host stream is reopened or read by a worker.
        std::vector<Bytes> mixed(4, Bytes((4 << 20) + 1));
        std::uint32_t randstate = 0x18beef01u;
        for (std::size_t i = 0; i < mixed.size(); ++i)
            for (auto& x : mixed[i]) {
                randstate ^= randstate << 13;
                randstate ^= randstate >> 17;
                randstate ^= randstate << 5;
                x = i % 2 ? std::uint8_t(0x5a) : std::uint8_t(randstate);
            }
        g = GnrlWriteOptions{};
        roundtrip(g, Ba2GnrlWriter::write, mixed);
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        g.use_libdeflate = true;
        g.libdeflate_max_input_bytes = 1 << 20;
        g.allow_streaming_fallback = true;
        roundtrip(g, Ba2GnrlWriter::write, mixed);
#endif
#ifdef SEVENBSA_HAVE_LZ4
        b = BsaWriteOptions{};
        b.version = 105;
        roundtrip(b, BsaWriter::write, mixed);
#endif
        // A nested writer invoked from a caller-thread callback must restore the
        // original codec scope. After cancellation the next writer must be clean.
        std::vector<int> mixed_opens(mixed.size());
        auto mi = make_inputs(mixed, mixed_opens);
        g = GnrlWriteOptions{};
        g.threads = 1;
        bool nested = false;
        g.progress = [&](auto n) {
            if (n && !nested) {
                nested = true;
                std::vector<int> no(data.size());
                auto ni = make_inputs(data, no);
                Writer nw;
                GnrlWriteOptions ng;
                Ba2GnrlWriter::write(ni, nw, ng);
                require(!nw.v.empty(), "nested writer empty");
            }
        };
        Writer mw;
        Ba2GnrlWriter::write(mi, mw, g);
        require(nested, "nested writer did not execute");
        std::fill(mixed_opens.begin(), mixed_opens.end(), 0);
        mi = make_inputs(mixed, mixed_opens);
        g.progress = {};
        Writer clean;
        Ba2GnrlWriter::write(mi, clean, g);
        require(mw.v == clean.v, "nested writer altered result");
        std::fill(mixed_opens.begin(), mixed_opens.end(), 0);
        mi = make_inputs(mixed, mixed_opens);
        g.progress = [](auto n) {
            if (n > 5ull << 20) throw std::runtime_error("cancel");
        };
        Writer aborted;
        bool stopped = false;
        try {
            Ba2GnrlWriter::write(mi, aborted, g);
        } catch (const std::exception&) {
            stopped = true;
        }
        require(stopped && aborted.v.empty(), "streaming cancellation emitted output");
        std::fill(mixed_opens.begin(), mixed_opens.end(), 0);
        mi = make_inputs(mixed, mixed_opens);
        g.progress = {};
        Writer retried;
        Ba2GnrlWriter::write(mi, retried, g);
        require(retried.v == clean.v, "cancelled writer polluted new context");
#ifdef SEVENBSA_HAVE_LIBDEFLATE
        // Cancel specifically between best-of-level trials after the input has
        // already been consumed. New operation must not inherit codec state.
        for (bool random_small : {false, true}) {
            std::vector<Bytes> payload(1, Bytes(random_small ? 4096u : 256u << 10));
            std::uint32_t state = 0x251019u;
            for (std::size_t i = 0; i < payload[0].size(); ++i) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                payload[0][i] = random_small ? std::uint8_t(state) : std::uint8_t(i ^ (i >> 8));
            }
            std::vector<int> count(1);
            auto in = make_inputs(payload, count);
            GnrlWriteOptions o;
            o.use_libdeflate = true;
            o.libdeflate_adaptive = true;
            o.libdeflate_best = true;
            unsigned at_end = 0;
            auto owner = std::this_thread::get_id();
            o.progress = [&](auto n) {
                require(std::this_thread::get_id() == owner, "best progress wrong thread");
                if (n == payload[0].size() && ++at_end == 2)
                    throw std::runtime_error("best trial cancellation");
            };
            Writer cancelled;
            bool stopped = false;
            try {
                Ba2GnrlWriter::write(in, cancelled, o);
            } catch (const std::exception&) {
                stopped = true;
            }
            require(stopped && at_end == 2 && cancelled.v.empty(), "best trial cancellation emitted output");
            o.progress = {};
            count[0] = 0;
            Writer first;
            Ba2GnrlWriter::write(in, first, o);
            count[0] = 0;
            Writer second;
            Ba2GnrlWriter::write(in, second, o);
            require(first.v == second.v, "best cancellation altered later archive");
            Random rr(first.v);
            auto ar = Ba2GnrlArchive::open(rr);
            Writer item;
            ar.extract(rr, 0, item);
            require(item.v == payload[0], "best retry payload mismatch");
        }
#endif
#ifdef SEVENBSA_STATIC_LIBDEFLATE
        // One oversized member: parallel fragments use only caller-thread input,
        // checksums, callbacks and delivery. A cancellation drains running jobs.
        for (bool linked : {false, true}) {
            std::vector<Bytes> payload(1, Bytes((9u << 20) + 37));
            std::uint32_t state = 0x24172e12;
            for (std::size_t i = 0; i < payload[0].size(); ++i) {
                state ^= state << 13;
                state ^= state >> 17;
                state ^= state << 5;
                payload[0][i] = (i % 2048 < 1024) ? std::uint8_t(state) : std::uint8_t(i % 31);
            }
            std::vector<int> count(1);
            auto in = make_inputs(payload, count);
            GnrlWriteOptions o;
            o.version = 2;
            o.use_libdeflate = true;
            o.libdeflate_adaptive = true;
            o.libdeflate_segmented = true;
            o.libdeflate_linked = linked;
            o.libdeflate_max_input_bytes = 1u << 20;
            o.allow_streaming_fallback = true;
            o.worker_memory_budget = 512ull << 20;
            Writer serial;
            Ba2GnrlWriter::write(in, serial, o);
            o.threads = 4;
            count[0] = 0;
            std::vector<std::size_t> staged, done;
            std::uint64_t prev = 0;
            set_callbacks(o, staged, done, prev);
            Writer parallel;
            Ba2GnrlWriter::write(in, parallel, o);
            require(serial.v == parallel.v, "parallel segmented bytes differ");
            require(prev == payload[0].size() && staged == done && done.size() == 1 && count[0] == 1,
                    "segmented callbacks");
            // Throw while one or more async jobs may still be encoding.
            o.progress = [&](auto n) {
                if (n >= 2u << 20) throw std::runtime_error("segment cancellation");
            };
            o.entry_complete = {};
            o.input_consumed = {};
            count[0] = 0;
            Writer cancelled;
            bool stopped = false;
            try {
                Ba2GnrlWriter::write(in, cancelled, o);
            } catch (const std::exception&) {
                stopped = true;
            }
            require(stopped && cancelled.v.empty(), "segmented cancellation emitted output");
            o.progress = {};
            count[0] = 0;
            Writer retry;
            Ba2GnrlWriter::write(in, retry, o);
            require(retry.v == serial.v, "segmented retry differs");
            // A reduced budget limits lanes without changing the configured boundary.
            o.worker_memory_budget = 128ull << 20;
            count[0] = 0;
            Writer limited;
            Ba2GnrlWriter::write(in, limited, o);
            require(limited.v == serial.v, "segmented limited-budget output differs");
            Random rr(retry.v);
            auto ar = Ba2GnrlArchive::open(rr);
            Writer item;
            ar.extract(rr, 0, item);
            require(item.v == payload[0], "segmented retry payload mismatch");
        }
#endif
        // Unknown-size entries remain serial and do not break deterministic output.
        std::vector<int> opens(data.size());
        auto inputs = make_inputs(data, opens);
        inputs[2].declared_size = 0;
        g = GnrlWriteOptions{};
        g.threads = 4;
        Writer unknown;
        auto ust = Ba2GnrlWriter::write(inputs, unknown, g);
        require(ust.max_parallel_workers >= 2, "unknown size disabled other workers");
        Random ur(unknown.v);
        auto ua = Ba2GnrlArchive::open(ur);
        require(ua.entries().size() == data.size(), "unknown size member count");
        for (std::size_t i = 0; i < data.size(); ++i) {
            Writer item;
            ua.extract(ur, i, item);
            require(item.v == data[i], "unknown size content");
        }
        // A size-changing input must fail before archive headers are emitted.
        std::fill(opens.begin(), opens.end(), 0);
        inputs[2].declared_size = data[2].size() + 1;
        Writer badsize;
        bool failed = false;
        try {
            Ba2GnrlWriter::write(inputs, badsize, g);
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed && badsize.v.empty(), "staging mismatch emitted output");
        // Cancellation during staging, then cancellation after a prepared worker
        // result. Both must unwind/join outstanding futures without output.
        std::fill(opens.begin(), opens.end(), 0);
        inputs[2].declared_size = data[2].size();
        g.progress = [](auto n) {
            if (n > 3ull << 20) throw std::runtime_error("cancel");
        };
        Writer cancel;
        failed = false;
        try {
            Ba2GnrlWriter::write(inputs, cancel, g);
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed && cancel.v.empty(), "staging cancellation emitted output");
        std::fill(opens.begin(), opens.end(), 0);
        g.progress = {};
        g.entry_complete = [](auto) { throw std::runtime_error("cancel"); };
        Writer cancel2;
        failed = false;
        try {
            Ba2GnrlWriter::write(inputs, cancel2, g);
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed && cancel2.v.empty(), "completion cancellation emitted output");
        // A worker-side DDS validation failure must propagate, even when other
        // jobs have succeeded and the raw source staging was valid.
        textures[2][0] = 0;
        std::vector<int> texopens(textures.size());
        auto ti = make_inputs(textures, texopens, true);
        d = Dx10WriteOptions{};
        d.threads = 4;
        Writer badtex;
        failed = false;
        try {
            Ba2Dx10Writer::write(ti, badtex, d);
        } catch (const std::exception&) {
            failed = true;
        }
        require(failed && badtex.v.empty(), "worker failure emitted output");
        // The worker pool follows the actual two-lane reservation,
        // not the 32 requested threads. Repeated batches reuse the same thread
        // for each lane and never call a worker-safe source on the host thread.
        {
            std::vector<std::thread::id> ids(data.size());
            std::vector<InputEntry> jobs;
            for (std::size_t i = 0; i < data.size(); ++i) {
                InputEntry e;
                e.path = "meshes/lane-" + std::to_string(i) + ".bin";
                e.declared_size = data[i].size();
                e.open = [&, i] {
                    ids[i] = std::this_thread::get_id();
                    return std::make_unique<Reader>(data[i], ids[i]);
                };
                jobs.push_back(std::move(e));
            }
            GnrlWriteOptions o;
            o.compress = false;
            o.share = false;
            o.worker_input_safe = true;
            o.worker_memory_budget = 48ull << 20;
            Writer serial;
            Ba2GnrlWriter::write(jobs, serial, o);
            o.threads = 32;
            Writer parallel;
            auto stats = Ba2GnrlWriter::write(jobs, parallel, o);
            require(stats.max_parallel_workers == 2 &&
                        stats.peak_worker_reservation <= o.worker_memory_budget,
                    "actual lane reservation");
            require(ids[0] != ids[1] && ids[0] != std::this_thread::get_id() &&
                        ids[1] != std::this_thread::get_id(),
                    "actual lane ownership");
            for (std::size_t i = 0; i < ids.size(); ++i)
                require(ids[i] == ids[i % 2], "codec slot migrated between worker threads");
            require(serial.v == parallel.v, "lane-pinned archive differs");
            std::cout << "PINNED_LANE_PASS 32 requested, 2 stable lanes\n";
        }
        std::cout << "PARALLEL_SAFETY_PASS\n";
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
