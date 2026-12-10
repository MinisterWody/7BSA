
// Internal native packing backend for archive_manage.py. The public wrapper
// stages normalized inputs and publishes results only after successful readback.
#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "path_encoding.hpp"
#include "cli_entry.hpp"
#include "process_limit.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <stdexcept>
#include <string>
#include <map>
#include <set>
using namespace sevenbsa;
namespace fs = std::filesystem;
using u64 = std::uint64_t;
struct LimitError : std::runtime_error {
    using std::runtime_error::runtime_error;
};
struct Reader final : SequentialReader {
    std::ifstream f;
    explicit Reader(const fs::path& p) : f(p, std::ios::binary) {
        if (!f) throw std::runtime_error("input open failed");
    }
    size_t read(void* p, size_t n) override {
        f.read(static_cast<char*>(p), static_cast<std::streamsize>(n));
        if (f.bad() || (!f.eof() && f.fail())) throw std::runtime_error("input read failed");
        return static_cast<size_t>(f.gcount());
    }
};
struct Writer final : SequentialWriter {
    std::ofstream f;
    fs::path path;
    u64 n = 0, limit;
    bool completed = false;
    Writer(const fs::path& p, u64 cap) : f(p, std::ios::binary | std::ios::trunc), path(p), limit(cap) {
        if (!f) throw std::runtime_error("output open failed");
    }
    ~Writer() {
        if (!completed) {
            f.close();
            std::error_code ec;
            fs::remove(path, ec);
        }
    }
    void write(const void* p, size_t z) override {
        if (z > limit - n) throw LimitError("archive exceeds requested size limit");
        f.write(static_cast<const char*>(p), static_cast<std::streamsize>(z));
        if (!f) throw std::runtime_error("output write failed");
        n += z;
    }
    void finish() {
        f.close();
        if (!f) throw std::runtime_error("output close failed");
        completed = true;
    }
};
u64 number(const std::string& s) {
    if (s.empty() || s.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("invalid numeric argument");
    return std::stoull(s);
}
bool compress_policy(const std::string& p) {
    auto root = p.substr(0, p.find('/'));
    auto at = p.find_last_of('.');
    auto ext = at == std::string::npos ? std::string{} : p.substr(at);
    return ext == ".fuz" || ext == ".hkx" || (root != "sound" && root != "music" && root != "strings");
}
template <class O>
void options(O& o, u64 version, const std::string& method, bool sharing, u64 threads, u64 budget) {
    o.version = static_cast<uint32_t>(version);
    o.compress = method != "store";
    o.share = sharing;
    o.use_libdeflate = method == "libdeflate";
    o.allow_streaming_fallback = true;
    o.worker_input_safe = true;
    o.threads = static_cast<size_t>(threads);
    o.worker_memory_budget = budget << 20;
}
static int cli_main(int argc, char** argv) {
    try {
        sevenbsa::cli::apply_process_limit();
        if (argc != 12 && argc != 13)
            throw std::runtime_error(
                "internal usage: KIND VERSION METHOD SHARE THREADS MEM_MIB CAP AF FF ROOT OUTPUT [ENCODING]");
        std::string kind = argv[1], method = argv[3], sharing = argv[4], af = argv[8], ff = argv[9];
        const bool force = method.ends_with("-force");
        if (force) method.resize(method.size() - 6);
        u64 ld_level = 12, ld_mib = 32;
        bool ld_auto = false, ld_content = false, ld_best = false, ld_segmented = false, ld_linked = false;
        if (method.starts_with("libdeflate:")) {
            const auto at = method.find(':', 11);
            const auto setting = method.substr(11, at == std::string::npos ? at : at - 11);
            if (setting == "auto" || setting == "content" || setting == "best" || setting == "segmented" ||
                setting == "segmented-linked") {
                ld_auto = true;
                ld_content = setting == "content";
                ld_best = setting == "best";
                ld_linked = setting == "segmented-linked";
                ld_segmented = setting == "segmented" || ld_linked;
                ld_mib = 128;
            } else
                ld_level = number(setting);
            if (at != std::string::npos) ld_mib = number(method.substr(at + 1));
            if (ld_level < 1 || ld_level > 12 || ld_mib < 1 || ld_mib > 256)
                throw std::runtime_error("invalid libdeflate settings");
            method = "libdeflate";
        }
        u64 lz4_level = 12;
        if (method.starts_with("lz4:") || method.starts_with("lz4f:")) {
            const auto at = method.find(':');
            const auto setting = method.substr(at + 1);
            lz4_level = setting == "auto" ? 0 : number(setting);
            method.resize(at);
            if ((!lz4_level && setting != "auto") || lz4_level > 12)
                throw std::runtime_error("invalid LZ4 compression level");
        }
        u64 version = number(argv[2]), threads = number(argv[5]), budget = number(argv[6]),
            cap = number(argv[7]);
        if (threads < 1 || threads > 64 || budget < 1 || budget > 16384 || !cap ||
            (sharing != "yes" && sharing != "no"))
            throw std::runtime_error("invalid settings");
        if (method != "store" && method != "libdeflate" && method != "zlib" && method != "lz4" &&
            method != "lz4f")
            throw std::runtime_error("unsupported method");
        const bool ba2 = kind == "GNRL" || kind == "DX10", bsa = kind == "BSA", tes3 = kind == "TES3";
        if (!ba2 && !bsa && !tes3) throw std::runtime_error("unsupported format");
        if ((ba2 && (version != 1 && version != 2 && version != 3 && version != 7 && version != 8)) ||
            (bsa && (version < 103 || version > 105)) || (tes3 && version != 256))
            throw std::runtime_error("unsupported version");
        if ((ba2 && method != "store" && ((version == 3) != (method == "lz4") || method == "lz4f")) ||
            (bsa && method != "store" && ((version == 105) != (method == "lz4f") || method == "lz4")) ||
            (tes3 && method != "store"))
            throw std::runtime_error("codec/profile mismatch");
        if (!bsa && (af != "-" || ff != "-")) throw std::runtime_error("flags require TES4-family BSA");
        auto flag = [](const std::string& s) {
            auto n = number(s);
            if (n > UINT32_MAX) throw std::runtime_error("flag overflow");
            return static_cast<uint32_t>(n);
        };
        auto encoding = argc == 13 ? member_encoding::parse(argv[12]) : member_encoding::Mode::ascii;
        fs::path root = member_encoding::fs_path(argv[10]), output = member_encoding::fs_path(argv[11]);
        std::vector<fs::path> paths;
        for (const auto& x : fs::recursive_directory_iterator(root)) {
            if (x.is_symlink()) throw std::runtime_error("symlinks not allowed");
            if (x.is_regular_file()) paths.push_back(x.path());
        }
        std::sort(paths.begin(), paths.end());
        std::vector<InputEntry> v;
        std::map<std::string, std::string> folded;
        std::set<std::string> member_names;
        for (const auto& p : paths) {
            InputEntry e;
            auto name = member_encoding::safe(member_encoding::path_utf8(p.lexically_relative(root)));
            auto register_path = [&](const std::string& q) {
                auto [it, ok] = folded.emplace(member_encoding::collision_key(q), q);
                if (!ok && it->second != q) throw std::runtime_error("case-folded path collision");
            };
            register_path(name);
            if (!member_names.insert(name).second) throw std::runtime_error("duplicate normalized path");
            for (auto pos = name.find('/'); pos != std::string::npos; pos = name.find('/', pos + 1))
                register_path(name.substr(0, pos));
            e.path = member_encoding::encode(name, encoding);
            e.declared_size = fs::file_size(p);
            e.compress = kind == "DX10" || compress_policy(e.path);
            e.open = [p] { return std::make_unique<Reader>(p); };
            v.push_back(std::move(e));
        }
        for (const auto& name : member_names)
            for (auto pos = name.find('/'); pos != std::string::npos; pos = name.find('/', pos + 1))
                if (member_names.count(name.substr(0, pos)))
                    throw std::runtime_error("file/directory collision");
        if (v.empty()) throw std::runtime_error("empty input selection");
        if (fs::exists(output)) throw std::runtime_error("output exists");
        Writer w(output, cap);
        if (kind == "GNRL") {
            GnrlWriteOptions o;
            options(o, version, method, sharing == "yes", threads, budget);
            o.store_if_larger = !force;
            o.lz4_level = static_cast<int>(lz4_level);
            o.libdeflate_level = static_cast<int>(ld_level);
            o.libdeflate_adaptive = ld_auto;
            o.libdeflate_content = ld_content;
            o.libdeflate_best = ld_best;
            o.libdeflate_segmented = ld_segmented;
            o.libdeflate_linked = ld_linked;
            o.libdeflate_max_input_bytes = static_cast<size_t>(ld_mib << 20);
            Ba2GnrlWriter::write(v, w, o);
        } else if (kind == "DX10") {
            Dx10WriteOptions o;
            options(o, version, method, sharing == "yes", threads, budget);
            o.store_if_larger = !force;
            o.lz4_level = static_cast<int>(lz4_level);
            o.libdeflate_level = static_cast<int>(ld_level);
            o.libdeflate_adaptive = ld_auto;
            o.libdeflate_content = ld_content;
            o.libdeflate_best = ld_best;
            o.libdeflate_segmented = ld_segmented;
            o.libdeflate_linked = ld_linked;
            o.libdeflate_max_input_bytes = static_cast<size_t>(ld_mib << 20);
            Ba2Dx10Writer::write(v, w, o);
        } else if (bsa) {
            BsaWriteOptions o;
            options(o, version, method, sharing == "yes", threads, budget);
            o.store_if_larger = !force;
            o.lz4_level = static_cast<int>(lz4_level);
            o.libdeflate_level = static_cast<int>(ld_level);
            o.libdeflate_adaptive = ld_auto;
            o.libdeflate_content = ld_content;
            o.libdeflate_best = ld_best;
            o.libdeflate_segmented = ld_segmented;
            o.libdeflate_linked = ld_linked;
            o.libdeflate_max_input_bytes = static_cast<size_t>(ld_mib << 20);
            o.max_archive_bytes = std::min<u64>(cap, 2ull << 30);
            if (af != "-") o.archive_flags = flag(af);
            if (ff != "-") o.file_flags = flag(ff);
            BsaWriter::write(v, w, o);
        } else {
            Tes3WriteOptions o;
            o.worker_input_safe = true;
            o.share = sharing == "yes";
            o.threads = threads;
            o.worker_memory_budget = budget << 20;
            o.max_archive_bytes = std::min<u64>(cap, 2ull << 30);
            Tes3Writer::write(v, w, o);
        }
        w.finish();
        std::cout << w.n << '\n';
        return 0;
    } catch (const LimitError& e) {
        std::cerr << e.what() << '\n';
        return 3;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return std::string(e.what()) ==
                       "legacy archive exceeds configured size limit; split into separate archives"
                   ? 3
                   : 1;
    }
}

SEVENBSA_CLI_MAIN(cli_main)
