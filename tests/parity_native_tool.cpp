
#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include <fstream>
#include <filesystem>
#include <iostream>
#include <string>
#include <algorithm>
#include <stdexcept>
#include <cstdlib>
using namespace sevenbsa;
namespace fs = std::filesystem;
struct R : SequentialReader {
    std::ifstream f;
    explicit R(const fs::path& p) : f(p, std::ios::binary) {
        if (!f) throw std::runtime_error("open input");
    }
    size_t read(void* p, size_t n) override {
        f.read((char*)p, n);
        if (f.bad()) throw std::runtime_error("read");
        return f.gcount();
    }
};
struct RA : RandomAccessReader {
    std::ifstream f;
    uint64_t n;
    explicit RA(const fs::path& p) : f(p, std::ios::binary), n(fs::file_size(p)) {
        if (!f) throw std::runtime_error("open input");
    }
    std::optional<uint64_t> size() const override { return n; }
    void read_at(uint64_t o, void* p, size_t z) override {
        if (o > n || z > n - o) throw std::runtime_error("range");
        f.seekg(o);
        f.read((char*)p, z);
        if (!f) throw std::runtime_error("read");
    }
};
struct W : SequentialWriter {
    std::ofstream f;
    explicit W(const fs::path& p) : f(p, std::ios::binary) {
        if (!f) throw std::runtime_error("open output");
    }
    void write(const void* p, size_t n) override {
        f.write((const char*)p, n);
        if (!f) throw std::runtime_error("write");
    }
};
std::string norm(std::string p) {
    std::replace(p.begin(), p.end(), '\\', '/');
    for (char& c : p)
        if (c >= 'A' && c <= 'Z') c += 32;
    return p;
}
bool policy(std::string p) {
    p = norm(p);
    auto root = p.substr(0, p.find('/'));
    auto d = p.find_last_of('.');
    auto ext = d == std::string::npos ? std::string{} : p.substr(d);
    return ext == ".fuz" || ext == ".hkx" || (root != "sound" && root != "music" && root != "strings");
}
template <class A> void extract(RA& in, const fs::path& out) {
    auto a = A::open(in);
    for (size_t i = 0; i < a.entries().size(); i++) {
        fs::path q(norm(a.entries()[i].path));
        if (q.is_absolute() || q.empty()) throw std::runtime_error("unsafe test path");
        for (auto& c : q)
            if (c == ".." || c == ".") throw std::runtime_error("unsafe test path");
        auto f = out / q;
        fs::create_directories(f.parent_path());
        W writer(f);
        a.extract(in, i, writer);
    }
}
template <class O> void threading(O& o) {
    if (auto s = std::getenv("SEVENBSA_TEST_THREADS")) o.threads = std::stoull(s);
    if (auto s = std::getenv("SEVENBSA_TEST_WORKMEM")) o.worker_memory_budget = std::stoull(s);
}
template <class S> void show(S s) {
    std::cout << s.archive_bytes << ' ' << s.max_parallel_workers << ' ' << s.peak_worker_reservation << '\n';
}
template <class O> void setopt(O& o, int version, std::string m, bool sharing, size_t cap) {
    threading(o);
    o.version = version;
    o.compress = m != "store";
    o.share = sharing;
    if (m == "libdeflate") {
        o.use_libdeflate = true;
        o.libdeflate_level = 12;
    }
    if (m == "libdeflate-fallback") {
        o.use_libdeflate = true;
        o.allow_streaming_fallback = true;
    }
    if (m == "zlib9") o.zlib_level = 9;
    o.libdeflate_max_input_bytes = cap;
}
int main(int argc, char** argv) {
    try {
        if (argc == 5 && std::string(argv[1]) == "extract") {
            RA in(argv[3]);
            std::string kind = argv[2];
            fs::path out(argv[4]);
            fs::create_directories(out);
            if (kind == "GNRL")
                extract<Ba2GnrlArchive>(in, out);
            else if (kind == "DX10")
                extract<Ba2Dx10Archive>(in, out);
            else if (kind == "BSA")
                extract<BsaArchive>(in, out);
            else if (kind == "TES3")
                extract<Tes3Archive>(in, out);
            else
                throw std::runtime_error("unknown type");
            return 0;
        }
        if (argc != 9 && argc != 11)
            throw std::runtime_error(
                "usage: native_tool pack GNRL|DX10 root output "
                "store|libdeflate|libdeflate-fallback|zlib9|lz4 version shareyes|shareno ceiling");
        if (std::string(argv[1]) != "pack") throw std::runtime_error("bad mode");
        std::string kind = argv[2], method = argv[5];
        int version = std::stoi(argv[6]);
        bool sharing = std::string(argv[7]) == "shareyes";
        size_t ceiling = std::stoull(argv[8]);
        if (method == "lz4" && version != 3) throw std::runtime_error("raw LZ4 requires v3");
        if (version == 3 && method != "lz4" && method != "store")
            throw std::runtime_error("v3 requires raw LZ4");
        if (method != "store" && method != "libdeflate" && method != "libdeflate-fallback" &&
            method != "zlib9" && method != "lz4" && method != "lz4f")
            throw std::runtime_error("unsupported method");
        fs::path root(argv[3]);
        std::vector<InputEntry> v;
        std::vector<fs::path> paths;
        for (auto& x : fs::recursive_directory_iterator(root))
            if (x.is_regular_file()) paths.push_back(x.path());
        std::sort(paths.begin(), paths.end());
        for (auto& f : paths) {
            InputEntry e;
            e.path = fs::relative(f, root).generic_string();
            e.declared_size = fs::file_size(f);
            e.compress = kind == "DX10" || policy(e.path);
            e.open = [f]() { return std::make_unique<R>(f); };
            v.push_back(std::move(e));
        }
        W w(argv[4]);
        if (kind == "GNRL") {
            GnrlWriteOptions o;
            setopt(o, version, method, sharing, ceiling);
            auto s = Ba2GnrlWriter::write(v, w, o);
            show(s);
        } else if (kind == "DX10") {
            Dx10WriteOptions o;
            setopt(o, version, method, sharing, ceiling);
            auto s = Ba2Dx10Writer::write(v, w, o);
            show(s);
        } else if (kind == "BSA") {
            BsaWriteOptions o;
            setopt(o, version, method, sharing, ceiling);
            if (version == 105 && method != "lz4f" && method != "store")
                throw std::runtime_error("SSE codec");
            if (version != 105 && method == "lz4f") throw std::runtime_error("BSA codec");
            if (argc == 11) {
                o.archive_flags = std::stoul(argv[9], nullptr, 0);
                o.file_flags = std::stoul(argv[10], nullptr, 0);
            }
            auto s = BsaWriter::write(v, w, o);
            show(s);
        } else if (kind == "TES3") {
            Tes3WriteOptions o;
            threading(o);
            o.share = sharing;
            auto s = Tes3Writer::write(v, w, o);
            show(s);
        } else
            throw std::runtime_error("unknown type");
        return 0;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
