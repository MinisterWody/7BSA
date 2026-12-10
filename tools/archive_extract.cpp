#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "lz4_stream_extract.hpp"
#include "path_encoding.hpp"
#include "cli_entry.hpp"
#include "process_limit.hpp"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <exception>
#include <iostream>
#include <limits>
#include <set>
#include <map>
#include <stdexcept>
#include <string>
#include <type_traits>
#include <vector>

namespace fs = std::filesystem;
using namespace sevenbsa;
using u64 = std::uint64_t;
constexpr u64 MiB = 1ull << 20;
constexpr std::size_t buffer_size = 256u << 10;

struct FileReader final : RandomAccessReader {
    std::ifstream f;
    u64 length;
    std::optional<u64> cursor;
    explicit FileReader(const fs::path& p) : f(p, std::ios::binary), length(fs::file_size(p)) {
        if (!f) throw std::runtime_error("cannot open archive");
    }
    std::optional<u64> size() const override { return length; }
    void read_at(u64 offset, void* dst, std::size_t n) override {
        if (offset > length || n > length - offset) throw std::runtime_error("read outside archive");
        if (!n) return;
        if (offset > static_cast<u64>(std::numeric_limits<std::streamoff>::max()) ||
            n > static_cast<std::size_t>(std::numeric_limits<std::streamsize>::max()))
            throw std::runtime_error("read exceeds stream limits");
        if (!cursor || *cursor != offset) f.seekg(static_cast<std::streamoff>(offset));
        cursor.reset();
        f.read(static_cast<char*>(dst), static_cast<std::streamsize>(n));
        if (!f) throw std::runtime_error("archive read failed");
        cursor = offset + n;
    }
};
struct Output final : SequentialWriter {
    std::ofstream f;
    u64 bytes = 0;
    bool discard;
    const std::atomic<bool>& cancel;
    Output(const fs::path& p, bool test, const std::atomic<bool>& c) : discard(test), cancel(c) {
        if (!discard) {
            f.open(p, std::ios::binary | std::ios::trunc);
            if (!f) throw std::runtime_error("cannot create staged member");
        }
    }
    void write(const void* src, std::size_t n) override {
        if (cancel.load(std::memory_order_relaxed))
            throw std::runtime_error("cancelled after worker failure");
        if (!discard) {
            f.write(static_cast<const char*>(src), static_cast<std::streamsize>(n));
            if (!f) throw std::runtime_error("member write failed");
        }
        bytes += n;
    }
    void finish() {
        if (!discard) {
            f.close();
            if (!f) throw std::runtime_error("member close failed");
        }
    }
};
struct Job {
    std::string path;
    u64 size;
    u64 reserve;
    std::size_t index = 0;
};
struct Stats {
    u64 bytes = 0, peak_reservation = 0;
    std::size_t peak_workers = 0;
};
constexpr u64 streaming_reservation = 2 * MiB;
constexpr u64 frame_reservation = 12 * MiB;
template <class A, class E> Job job(const A& a, const E& e, member_encoding::Mode encoding) {
    Job j{member_encoding::safe(member_encoding::decode(e.path, encoding)), 0, streaming_reservation};
    if constexpr (std::is_same_v<E, GnrlEntry>) {
        j.size = e.unpacked_size;
        if (a.version() == 3 && e.compressed() && !detail::stream_raw_lz4(e.unpacked_size))
            j.reserve += u64(e.packed_size) + e.unpacked_size;
    } else if constexpr (std::is_same_v<E, Dx10Entry>) {
        j.size = e.reconstructed_size();
        if (a.version() == 3)
            for (const auto& c : e.chunks)
                if (c.compressed() && !detail::stream_raw_lz4(c.unpacked_size))
                    j.reserve =
                        std::max(j.reserve, streaming_reservation + u64(c.packed_size) + c.unpacked_size);
    } else if constexpr (std::is_same_v<E, BsaEntry>) {
        j.size = e.unpacked_size;
        if (a.version() == 105 && e.compressed) j.reserve = frame_reservation;
    } else
        j.size = e.size;
    return j;
}
// Diagnostic JSON preserves the byte values of parsed path strings. Bytes
// outside printable ASCII are represented as U+00XX, not interpreted as UTF-8.
void json_string(const std::string& value) {
    const char* hex = "0123456789abcdef";
    std::cout << '"';
    for (unsigned char c : value) {
        if (c == '"' || c == '\\')
            std::cout << '\\' << static_cast<char>(c);
        else if (c < 32 || c >= 127)
            std::cout << "\\u00" << hex[c >> 4] << hex[c & 15];
        else
            std::cout << static_cast<char>(c);
    }
    std::cout << '"';
}
template <class A> void inspect(const A& a, const fs::path& archive, bool dump) {
    constexpr bool tes3 = std::is_same_v<A, Tes3Archive>;
    constexpr bool bsa = std::is_same_v<A, BsaArchive>;
    constexpr bool gnrl = std::is_same_v<A, Ba2GnrlArchive>;
    constexpr bool dx10 = std::is_same_v<A, Ba2Dx10Archive>;
    u64 total_decoded = 0, total_stored = 0, compressed = 0;
    for (const auto& e : a.entries()) {
        if constexpr (tes3) {
            total_decoded += e.size;
            total_stored += e.size;
        } else if constexpr (bsa) {
            total_decoded += e.unpacked_size;
            total_stored += e.stored_size;
            compressed += e.compressed;
        } else if constexpr (gnrl) {
            total_decoded += e.unpacked_size;
            total_stored += e.stored_size();
            compressed += e.compressed();
        } else if constexpr (dx10) {
            total_decoded += e.reconstructed_size();
            total_stored += e.stored_size();
            compressed += e.any_compressed();
        }
    }
    std::cout << "{\"type\":\""
              << (tes3   ? "TES3"
                  : bsa  ? "BSA"
                  : gnrl ? "GNRL"
                         : "DX10")
              << "\",\"version\":";
    if constexpr (tes3)
        std::cout << 256;
    else
        std::cout << a.version();
    std::cout << ",\"archive_bytes\":" << fs::file_size(archive) << ",\"members\":" << a.entries().size()
              << ",\"compressed_members\":" << compressed << ",\"logical_stored_bytes\":" << total_stored
              << ",\"decoded_file_bytes\":" << total_decoded;
    if constexpr (bsa) {
        std::cout << ",\"archive_flags\":" << a.archive_flags() << ",\"file_flags\":" << a.file_flags()
                  << ",\"folder_count\":" << a.folder_count()
                  << ",\"compressed_by_default\":" << (a.compressed_by_default() ? "true" : "false")
                  << ",\"embedded_names\":" << (a.embeds_file_names() ? "true" : "false")
                  << ",\"directory_names_present\":" << (a.directory_names_present() ? "true" : "false")
                  << ",\"file_names_present\":" << (a.file_names_present() ? "true" : "false");
    } else if constexpr (gnrl || dx10)
        std::cout << ",\"name_table_offset\":" << a.name_table_offset();
    if (dump) {
        std::cout << ",\"entries\":[";
        bool first = true;
        for (const auto& e : a.entries()) {
            if (!first) std::cout << ',';
            first = false;
            std::cout << "{\"path\":";
            json_string(e.path);
            if constexpr (tes3) {
                std::cout << ",\"hash\":" << e.hash << ",\"offset\":" << e.offset
                          << ",\"stored_size\":" << e.size << ",\"decoded_size\":" << e.size;
            } else if constexpr (bsa) {
                std::cout << ",\"folder_hash\":" << e.folder_hash << ",\"file_hash\":" << e.file_hash
                          << ",\"offset\":" << e.offset << ",\"stored_size\":" << e.stored_size
                          << ",\"decoded_size\":" << e.unpacked_size
                          << ",\"compressed\":" << (e.compressed ? "true" : "false")
                          << ",\"compression_toggle\":" << (e.compression_toggle ? "true" : "false")
                          << ",\"unknown_size_flag\":" << (e.unknown_size_flag ? "true" : "false")
                          << ",\"synthetic_path\":" << (e.synthetic_path ? "true" : "false")
                          << ",\"embedded_name_recovered\":"
                          << (e.embedded_name_recovered ? "true" : "false");
            } else {
                std::cout << ",\"name_hash\":" << e.name_hash << ",\"dir_hash\":" << e.dir_hash
                          << ",\"extension\":";
                json_string(e.extension);
                std::cout << ",\"mod_index\":" << unsigned(e.mod_index)
                          << ",\"chunk_count\":" << unsigned(e.chunk_count)
                          << ",\"chunk_header_size\":" << e.chunk_header_size;
                if constexpr (gnrl) {
                    std::cout << ",\"offset\":" << e.offset << ",\"packed_size_field\":" << e.packed_size
                              << ",\"stored_size\":" << e.stored_size()
                              << ",\"decoded_size\":" << e.unpacked_size << ",\"tail\":" << e.tail;
                } else {
                    std::cout << ",\"width\":" << e.width << ",\"height\":" << e.height
                              << ",\"mips\":" << unsigned(e.num_mips)
                              << ",\"dxgi\":" << unsigned(e.dxgi_format) << ",\"flags\":" << unsigned(e.flags)
                              << ",\"tile_mode\":" << unsigned(e.tile_mode)
                              << ",\"stored_size\":" << e.stored_size()
                              << ",\"decoded_size\":" << e.reconstructed_size() << ",\"chunks\":[";
                    bool first_chunk = true;
                    for (const auto& c : e.chunks) {
                        if (!first_chunk) std::cout << ',';
                        first_chunk = false;
                        std::cout << "{\"offset\":" << c.offset << ",\"packed_size_field\":" << c.packed_size
                                  << ",\"decoded_size\":" << c.unpacked_size
                                  << ",\"start_mip\":" << c.start_mip << ",\"end_mip\":" << c.end_mip
                                  << ",\"tail\":" << c.tail << '}';
                    }
                    std::cout << ']';
                }
            }
            std::cout << '}';
        }
        std::cout << ']';
    }
    std::cout << "}\n";
}
struct Stage {
    fs::path dir;
    explicit Stage(const fs::path& output) {
        auto parent = output.parent_path();
        if (parent.empty()) parent = ".";
        if (!fs::is_directory(parent)) throw std::runtime_error("output parent must exist");
        auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        for (unsigned i = 0; i < 1000; ++i) {
            auto candidate = parent / (".sevenbsa-stage-" + std::to_string(stamp) + "-" + std::to_string(i));
            if (fs::create_directory(candidate)) {
                dir = candidate;
                return;
            }
        }
        throw std::runtime_error("cannot reserve staging directory");
    }
    ~Stage() {
        if (!dir.empty()) {
            std::error_code ec;
            fs::remove_all(dir, ec);
        }
    }
};
template <class A>
void run(const A& a, const fs::path& archive, const fs::path& output, std::size_t threads, u64 budget,
         const std::string& mode, member_encoding::Mode encoding,
         const std::optional<std::set<std::string>>& selection) {
    std::vector<Job> jobs;
    std::set<std::string> files, dirs;
    std::map<std::string, std::string> folded;
    for (const auto& e : a.entries()) {
        Job j = job(a, e, encoding);
        auto register_path = [&](const std::string& p) {
            auto [it, ok] = folded.emplace(member_encoding::collision_key(p), p);
            if (!ok && it->second != p) throw std::runtime_error("case-folded path collision: " + p);
        };
        register_path(j.path);
        if (!files.insert(j.path).second) throw std::runtime_error("duplicate normalized path: " + j.path);
        for (auto pos = j.path.find('/'); pos != std::string::npos; pos = j.path.find('/', pos + 1)) {
            auto d = j.path.substr(0, pos);
            register_path(d);
            dirs.insert(d);
        }
        j.index = jobs.size();
        jobs.push_back(std::move(j));
    }
    for (const auto& d : dirs)
        if (files.count(d)) throw std::runtime_error("file/directory collision: " + d);
    if (mode == "list") {
        for (const auto& j : jobs) std::cout << j.size << '\t' << j.path << '\n';
        return;
    }
    if (selection) {
        for (const auto& name : *selection)
            if (!files.count(name)) throw std::runtime_error("selected member not found: " + name);
        jobs.erase(
            std::remove_if(jobs.begin(), jobs.end(), [&](const Job& j) { return !selection->count(j.path); }),
            jobs.end());
        dirs.clear();
        for (const auto& j : jobs)
            for (auto pos = j.path.find('/'); pos != std::string::npos; pos = j.path.find('/', pos + 1))
                dirs.insert(j.path.substr(0, pos));
    }
    bool test = mode == "test";
    // The limit is a conservative codec-buffer reservation, not process RSS.
    for (const auto& j : jobs)
        if (j.reserve > budget) throw std::runtime_error("member exceeds worker memory budget: " + j.path);
    std::unique_ptr<Stage> stage;
    if (!test) {
        if (fs::symlink_status(output).type() != fs::file_type::not_found)
            throw std::runtime_error("output already exists");
        stage = std::make_unique<Stage>(output);
        for (const auto& d : dirs) fs::create_directories(stage->dir / member_encoding::fs_path(d));
    }
    Stats stats;
    std::atomic<bool> cancel{false};
    // One immutable parsed archive; each worker owns its own file handle.
    // A persistent pool dynamically reserves scratch before accepting a job,
    // releases that reservation on completion, and stops on the first failure.
    const auto source_length = fs::file_size(archive);
    const auto source_stamp = fs::last_write_time(archive);
    std::mutex lock;
    std::condition_variable cv;
    std::exception_ptr failure;
    std::size_t next = 0, active = 0;
    u64 reserved = 0;
    auto worker = [&] {
        try {
            FileReader r(archive);
            if (r.length != source_length) throw std::runtime_error("archive size changed");
            for (;;) {
                std::size_t i;
                {
                    std::unique_lock<std::mutex> guard(lock);
                    cv.wait(guard, [&] {
                        return cancel.load() || next == jobs.size() ||
                               jobs[next].reserve <= budget - reserved;
                    });
                    if (cancel.load() || next == jobs.size()) return;
                    i = next++;
                    reserved += jobs[i].reserve;
                    ++active;
                    stats.peak_reservation = std::max(stats.peak_reservation, reserved);
                    stats.peak_workers = std::max(stats.peak_workers, active);
                }
                Output w(test ? fs::path{} : stage->dir / member_encoding::fs_path(jobs[i].path), test,
                         cancel);
                a.extract(r, jobs[i].index, w, buffer_size, [&](u64) {
                    if (cancel.load()) throw std::runtime_error("cancelled");
                });
                w.finish();
                if (w.bytes != jobs[i].size)
                    throw std::runtime_error("decoded size mismatch: " + jobs[i].path);
                {
                    std::lock_guard<std::mutex> guard(lock);
                    stats.bytes += w.bytes;
                    reserved -= jobs[i].reserve;
                    --active;
                }
                cv.notify_all();
            }
        } catch (...) {
            {
                std::lock_guard<std::mutex> guard(lock);
                if (!failure) failure = std::current_exception();
                cancel.store(true);
            }
            cv.notify_all();
        }
    };
    const auto count = std::min<std::size_t>(
        {threads, jobs.size(), static_cast<std::size_t>(budget / streaming_reservation)});
    if (count == 1)
        worker();
    else if (count) {
        std::vector<std::thread> pool;
        pool.reserve(count);
        try {
            for (std::size_t i = 0; i < count; ++i) pool.emplace_back(worker);
        } catch (...) {
            {
                std::lock_guard<std::mutex> guard(lock);
                cancel.store(true);
                if (!failure) failure = std::current_exception();
            }
            cv.notify_all();
        }
        for (auto& thread : pool) thread.join();
    }
    if (failure) std::rethrow_exception(failure);
    if (fs::file_size(archive) != source_length || fs::last_write_time(archive) != source_stamp)
        throw std::runtime_error("archive changed during extraction");
    if (!test) {
        // No overwriting existing output. Caller must control the destination
        // parent; concurrent external rename/symlink attacks are out of scope.
        if (fs::symlink_status(output).type() != fs::file_type::not_found)
            throw std::runtime_error("output appeared during extraction");
        fs::rename(stage->dir, output);
        stage->dir.clear();
    }
    std::cout << "members=" << jobs.size() << " bytes=" << stats.bytes
              << " peak_workers=" << stats.peak_workers << " peak_reservation=" << stats.peak_reservation
              << '\n';
}
u64 number(const std::string& s) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("invalid numeric option");
    return std::stoull(s);
}
static int cli_main(int argc, char** argv) {
    try {
        sevenbsa::cli::apply_process_limit();
        if (argc < 3)
            throw std::runtime_error(
                "usage: sevenbsa_extract info|dump|list|test|extract ARCHIVE [DEST for extract] [THREADS] "
                "[MEMORY_MiB] [ascii|cp1252|cp1250|utf8] [--selection-file PATH for extract]");
        std::string mode = argv[1];
        fs::path archive = member_encoding::fs_path(argv[2]), out;
        if (mode != "info" && mode != "dump" && mode != "list" && mode != "test" && mode != "extract")
            throw std::runtime_error("invalid operation");
        int at = 3;
        if (mode == "extract") {
            if (argc <= at) throw std::runtime_error("missing output");
            out = member_encoding::fs_path(argv[at++]);
        }
        u64 threads = argc > at ? number(argv[at++]) : 1, budget = argc > at ? number(argv[at++]) : 512;
        auto encoding = argc > at ? member_encoding::parse(argv[at++]) : member_encoding::Mode::ascii;
        std::optional<std::set<std::string>> selection;
        if (mode == "extract" && argc - at == 2 && std::string(argv[at]) == "--selection-file") {
            std::ifstream input(member_encoding::fs_path(argv[at + 1]), std::ios::binary);
            if (!input) throw std::runtime_error("cannot open selection file");
            selection.emplace();
            std::string line;
            while (std::getline(input, line)) {
                if (!line.empty() && line.back() == '\r') line.pop_back();
                auto name = member_encoding::safe(line);
                if (!selection->insert(name).second) throw std::runtime_error("duplicate selected path");
            }
            if (!input.eof()) throw std::runtime_error("selection read failed");
            at += 2;
        }
        if (argc != at || threads < 1 || threads > 64 || budget < 1 || budget > 16384)
            throw std::runtime_error("invalid thread count or budget");
        FileReader r(archive);
        unsigned char h[12];
        r.read_at(0, h, sizeof h);
        std::string magic(reinterpret_cast<char*>(h), 4);
        auto dispatch = [&](const auto& a) {
            if (mode == "info" || mode == "dump")
                inspect(a, archive, mode == "dump");
            else
                run(a, archive, out, static_cast<std::size_t>(threads), budget * MiB, mode, encoding,
                    selection);
        };
        if (magic == "BTDX") {
            std::string kind(reinterpret_cast<char*>(h + 8), 4);
            if (kind == "GNRL")
                dispatch(Ba2GnrlArchive::open(r));
            else if (kind == "DX10")
                dispatch(Ba2Dx10Archive::open(r));
            else
                throw std::runtime_error("unsupported BA2 type");
        } else if (magic == std::string("BSA\0", 4))
            dispatch(BsaArchive::open(r));
        else if (h[0] == 0 && h[1] == 1 && h[2] == 0 && h[3] == 0)
            dispatch(Tes3Archive::open(r));
        else
            throw std::runtime_error("unsupported archive magic");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}

SEVENBSA_CLI_MAIN(cli_main)
