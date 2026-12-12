// sevenbsa_bsarch: packs and unpacks the way BSArch does, for the differential tests against BSArch.
//
//   sevenbsa_bsarch pack <folder> <archive> -tes3|-tes4|-fo3|-fnv|-tes5|-sse|-fo4|-fo4dds|-sf1|-sf1dds
//                   [-z[:zlib|lz4|lz4f]] [-share:yes|no] [-af:0xNN] [-ff:0xNN] [-mt:N] [-v:7|8]
//   sevenbsa_bsarch unpack <archive> <folder>
//   sevenbsa_bsarch order <folder>        (prints the files in BSArch's folder reading order)
//   sevenbsa_bsarch repack <archive> <new archive> -<game> [pack switches] [-copy]
//
// <folder> is the Data folder: the paths below it are the archive paths. Like a BSArch folder source,
// pack skips the extensions BSArch never packs from a folder (TwbAsset.cSkippedExtensions).
//
// repack packs every file of an archive again, as an update of that archive through 7-Zip does:
// what BSArch packs from the folder the archive unpacks to. -copy keeps the stored data of every file
// whose blocks are already BSArch's (PackSource::stored), as 7BSA.ini [Update] CopyUnchanged=1 does.
// -spool (pack and repack) writes through the spool instead of straight into the archive.
// -level:1..9 (pack and repack) packs as that Add to Archive level does (PackOptions::level; 5 = BSArch).

#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "bsarch_names.hpp"
#include "bsarch_pack.hpp"
#include "bsarch_stored.hpp"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;
using namespace sevenbsa;

namespace {

std::string lower(std::string s) {
    for (char& c : s)
        if (c >= 'A' && c <= 'Z') c = char(c - 'A' + 'a');
    return s;
}

std::vector<std::uint8_t> read_file(const fs::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) throw std::runtime_error("cannot read " + p.string());
    return std::vector<std::uint8_t>(std::istreambuf_iterator<char>(f), {});
}

struct FileWriter final : bsarch::SeekableWriter {
    std::ofstream f;
    explicit FileWriter(const fs::path& p) : f(p, std::ios::binary | std::ios::trunc) {
        if (!f) throw std::runtime_error("cannot create " + p.string());
    }
    void write(const void* src, std::size_t n) override {
        f.write(static_cast<const char*>(src), std::streamsize(n));
        if (!f) throw std::runtime_error("write failed");
    }
    void seek(std::uint64_t position) override {
        f.seekp(std::streamoff(position));
        if (!f) throw std::runtime_error("seek failed");
    }
};

struct VectorWriter final : SequentialWriter {
    std::vector<std::uint8_t>& v;
    explicit VectorWriter(std::vector<std::uint8_t>& out) : v(out) {}
    void write(const void* src, std::size_t n) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        v.insert(v.end(), p, p + n);
    }
};

struct FileReader final : RandomAccessReader {
    std::ifstream f;
    std::uint64_t length;
    explicit FileReader(const fs::path& p) : f(p, std::ios::binary), length(fs::file_size(p)) {
        if (!f) throw std::runtime_error("cannot open " + p.string());
    }
    std::optional<std::uint64_t> size() const override { return length; }
    void read_at(std::uint64_t offset, void* dst, std::size_t n) override {
        if (offset > length || n > length - offset) throw std::runtime_error("read outside archive");
        f.seekg(std::streamoff(offset));
        f.read(static_cast<char*>(dst), std::streamsize(n));
        if (!f) throw std::runtime_error("archive read failed");
    }
};

// Files under `root` (relative, '\' separated) in BSArch's folder reading order.
std::vector<std::string> folder_files(const fs::path& root) {
    std::vector<std::string> names;
    for (const auto& e : fs::recursive_directory_iterator(root)) {
        if (!e.is_regular_file()) continue;
        auto rel = fs::relative(e.path(), root).generic_string();
        std::replace(rel.begin(), rel.end(), '/', '\\');
        if (bsarch::skipped_extension(rel)) continue;
        names.push_back(rel);
    }
    std::vector<std::string> ordered;
    for (auto i : bsarch::folder_walk_order(names)) ordered.push_back(names[i]);
    return ordered;
}

bool switch_value(const std::string& arg, const std::string& name, std::string& value) {
    if (arg.rfind("-" + name + ":", 0) == 0) {
        value = arg.substr(name.size() + 2);
        return true;
    }
    return false;
}

// Parses BSArch's pack switches (plus -spool, and -copy where `copy` is given).
bsarch::PackOptions parse_switches(int argc, char** argv, int first, bool* copy = nullptr) {
    bsarch::PackOptions opt;
    opt.spool_memory = 1ull << 30;
    bool have_type = false;
    for (int i = first; i < argc; ++i) {
        const std::string a = argv[i];
        std::string v;
        if (a == "-spool") {
            opt.direct_write = false;
        } else if (a == "-copy" && copy) {
            *copy = true;
        } else if (a == "-z") {
            opt.compress = true;
        } else if (switch_value(a, "z", v)) {
            opt.compress = true;
            opt.codec = bsarch::parse_codec(v);
        } else if (switch_value(a, "share", v)) {
            opt.share = lower(v) != "no";
        } else if (switch_value(a, "af", v)) {
            opt.archive_flags = std::uint32_t(std::stoul(v, nullptr, 16));
        } else if (switch_value(a, "ff", v)) {
            opt.file_flags = std::uint32_t(std::stoul(v, nullptr, 16));
        } else if (switch_value(a, "mt", v)) {
            opt.threads = lower(v) == "no" ? 1 : (lower(v) == "yes" ? 8 : std::stoul(v));
        } else if (switch_value(a, "v", v)) {
            opt.ba2_version = std::uint32_t(std::stoul(v));
        } else if (switch_value(a, "level", v)) {
            opt.level = std::stoi(v);
        } else if (a.size() > 1 && a[0] == '-') {
            opt.type = bsarch::parse_archive_type(a.substr(1));
            have_type = true;
        } else {
            throw std::runtime_error("unknown argument " + a);
        }
    }
    if (!have_type) throw std::runtime_error("No archive type (game) provided for packing");
    return opt;
}

void report(const fs::path& archive, const bsarch::PackResult& r) {
    std::cout << archive.string() << " " << r.archive_size << " bytes, " << r.files << " files, "
              << r.shared_blocks << " shared, " << r.copied_files << " copied\n";
}

int pack(int argc, char** argv) {
    if (argc < 4) throw std::runtime_error("usage: pack <folder> <archive> -<game> [switches]");
    const fs::path root = argv[2], archive = argv[3];
    const auto opt = parse_switches(argc, argv, 4);
    std::vector<bsarch::PackSource> sources;
    for (const auto& n : folder_files(root)) {
        bsarch::PackSource s;
        s.name = n;
        auto path = n;
        std::replace(path.begin(), path.end(), '\\', '/');
        const fs::path full = root / path;
        s.size = fs::file_size(full);
        s.load = [full] { return read_file(full); };
        sources.push_back(std::move(s));
    }
    if (sources.empty()) throw std::runtime_error("No valid source file(s) found.");
    FileWriter out(archive);
    report(archive, bsarch::pack(sources, out, opt));
    return 0;
}

// Packs the files of `archive` again (see the top of this file).
int repack(int argc, char** argv) {
    if (argc < 4)
        throw std::runtime_error("usage: repack <archive> <new archive> -<game> [switches] [-copy]");
    const fs::path archive = argv[2], target = argv[3];
    bool copy = false;
    auto opt = parse_switches(argc, argv, 4, &copy);
    FileReader reader(archive);
    char magic[12] = {};
    reader.read_at(0, magic, std::min<std::uint64_t>(12, reader.length));
    std::optional<Ba2GnrlArchive> gnrl;
    std::optional<Ba2Dx10Archive> dx10;
    std::optional<BsaArchive> bsa;
    std::optional<Tes3Archive> tes3;
    std::vector<std::string> names;
    std::vector<std::uint64_t> sizes;
    if (std::memcmp(magic, "BTDX", 4) == 0 && std::memcmp(magic + 8, "GNRL", 4) == 0) {
        gnrl = Ba2GnrlArchive::open(reader);
        if (!opt.ba2_version && (gnrl->version() == 7 || gnrl->version() == 8))
            opt.ba2_version = gnrl->version();
        for (const auto& e : gnrl->entries()) {
            names.push_back(e.path);
            sizes.push_back(e.unpacked_size);
        }
    } else if (std::memcmp(magic, "BTDX", 4) == 0 && std::memcmp(magic + 8, "DX10", 4) == 0) {
        dx10 = Ba2Dx10Archive::open(reader);
        dx10->set_xbox(lower(archive.filename().string()).find("_xbox.") != std::string::npos);
        if (!opt.ba2_version && (dx10->version() == 7 || dx10->version() == 8))
            opt.ba2_version = dx10->version();
        for (const auto& e : dx10->entries()) {
            names.push_back(e.path);
            sizes.push_back(e.reconstructed_size());
        }
    } else if (std::memcmp(magic, "BSA\0", 4) == 0) {
        bsa = BsaArchive::open(reader);
        for (const auto& e : bsa->entries()) {
            names.push_back(e.path);
            sizes.push_back(e.unpacked_size);
        }
    } else if (std::memcmp(magic, "\0\1\0\0", 4) == 0) {
        tes3 = Tes3Archive::open(reader);
        for (const auto& e : tes3->entries()) {
            names.push_back(e.path);
            sizes.push_back(e.size);
        }
    } else {
        throw std::runtime_error("Unknown archive format");
    }
    std::vector<bsarch::PackSource> sources;
    for (const auto i : bsarch::folder_walk_order(names)) {
        bsarch::PackSource s;
        s.name = names[i];
        s.size = sizes[i];
        s.load = [&, i] {
            std::vector<std::uint8_t> data;
            data.reserve(std::size_t(sizes[i]));
            VectorWriter w(data);
            if (gnrl) gnrl->extract(reader, i, w);
            if (dx10) dx10->extract(reader, i, w);
            if (bsa) bsa->extract(reader, i, w);
            if (tes3) tes3->extract(reader, i, w);
            return data;
        };
        if (copy) {
            if (gnrl)
                s.stored = [&, i](bsarch::StoredData& d) { return bsarch::stored_data(*gnrl, reader, i, d); };
            if (dx10)
                s.stored = [&, i](bsarch::StoredData& d) { return bsarch::stored_data(*dx10, reader, i, d); };
            if (bsa)
                s.stored = [&, i](bsarch::StoredData& d) { return bsarch::stored_data(*bsa, reader, i, d); };
        }
        sources.push_back(std::move(s));
    }
    if (sources.empty()) throw std::runtime_error("Files list to pack is empty");
    FileWriter out(target);
    report(target, bsarch::pack(sources, out, opt));
    return 0;
}

int unpack(int argc, char** argv) {
    if (argc < 4) throw std::runtime_error("usage: unpack <archive> <folder>");
    const fs::path archive = argv[2], folder = argv[3];
    FileReader reader(archive);
    char magic[12] = {};
    reader.read_at(0, magic, std::min<std::uint64_t>(12, reader.length));
    auto save = [&](const std::string& name, auto&& extract) {
        auto rel = name;
        std::replace(rel.begin(), rel.end(), '\\', '/');
        const fs::path p = folder / rel;
        fs::create_directories(p.parent_path());
        FileWriter w(p);
        extract(w);
    };
    if (std::memcmp(magic, "BTDX", 4) == 0 && std::memcmp(magic + 8, "GNRL", 4) == 0) {
        const auto a = Ba2GnrlArchive::open(reader);
        for (std::size_t i = 0; i < a.entries().size(); ++i)
            save(a.entries()[i].path, [&](SequentialWriter& w) { a.extract(reader, i, w); });
    } else if (std::memcmp(magic, "BTDX", 4) == 0 && std::memcmp(magic + 8, "DX10", 4) == 0) {
        auto a = Ba2Dx10Archive::open(reader);
        a.set_xbox(lower(archive.filename().string()).find("_xbox.") != std::string::npos);
        for (std::size_t i = 0; i < a.entries().size(); ++i)
            save(a.entries()[i].path, [&](SequentialWriter& w) { a.extract(reader, i, w); });
    } else if (std::memcmp(magic, "BSA\0", 4) == 0) {
        const auto a = BsaArchive::open(reader);
        for (std::size_t i = 0; i < a.entries().size(); ++i)
            save(a.entries()[i].path, [&](SequentialWriter& w) { a.extract(reader, i, w); });
    } else if (std::memcmp(magic, "\0\1\0\0", 4) == 0) {
        const auto a = Tes3Archive::open(reader);
        for (std::size_t i = 0; i < a.entries().size(); ++i)
            save(a.entries()[i].path, [&](SequentialWriter& w) { a.extract(reader, i, w); });
    } else {
        throw std::runtime_error("Unknown archive format");
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    try {
        if (argc < 2) throw std::runtime_error("usage: sevenbsa_bsarch pack|unpack|order|repack ...");
        const std::string cmd = argv[1];
        if (cmd == "pack") return pack(argc, argv);
        if (cmd == "unpack") return unpack(argc, argv);
        if (cmd == "repack") return repack(argc, argv);
        if (cmd == "order" && argc >= 3) {
            for (const auto& n : folder_files(argv[2])) std::cout << n << "\n";
            return 0;
        }
        throw std::runtime_error("unknown command " + cmd);
    } catch (const std::exception& e) {
        std::cerr << "Error: " << e.what() << "\n";
        return 1;
    }
}
