// BSArch's rules for the files a folder source packs and the names it gives them (xEdit's
// TwbAsset.DoNotPack and TwbAsset.GetAssetName), applied to the relative names 7-Zip passes.
#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

namespace sevenbsa::bsarch {

namespace names_detail {

inline char ascii_lower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

// Path components, '\' or '/' separated, ASCII lower-cased (BSArch's LowerCase).
inline std::vector<std::string> components(std::string_view path) {
    std::vector<std::string> out(1);
    for (char c : path) {
        if (c == '\\' || c == '/')
            out.emplace_back();
        else
            out.back().push_back(ascii_lower(c));
    }
    return out;
}

// TwbAsset.cBSAssets roots, in BSArch's table order.
constexpr std::string_view kRoots[] = {
    "meshes",    "textures",      "materials",       "geometries",      "sound\\voice",
    "sound",     "music",         "scripts\\source", "source\\scripts", "scripts",
    "strings",   "trees",         "video",           "lodsettings",     "distantlod",
    "interface", "programs",      "menus",           "fonts",           "facegen",
    "lsdata",    "shaders",       "shadersfx",       "grass",           "vis",
    "seq",       "dialogueviews", "bookart",         "icons",           "splash"};

// True when the components of `c` starting at `at` are one of BSArch's game folders (a root
// of one or two folders) with something below it.
inline bool game_folder_at(const std::vector<std::string>& c, std::size_t at) {
    for (const auto root : kRoots) {
        const auto parts = components(root);
        if (at + parts.size() >= c.size()) continue;
        bool same = true;
        for (std::size_t k = 0; k < parts.size() && same; ++k) same = c[at + k] == parts[k];
        if (same) return true;
    }
    return false;
}

// True when component `at` of `c` is a folder named like BSArch's cDataFolders.
inline bool data_folder_at(const std::vector<std::string>& c, std::size_t at) {
    return at + 1 < c.size() && (c[at] == "data" || c[at] == "data files");
}

} // namespace names_detail

// TwbAsset.cSkippedExtensions: BSArch never packs these from a folder (TwbAsset.DoNotPack).
constexpr std::string_view kSkippedExtensions[] = {
    ".bsa",   ".ba2",   ".esm", ".esp",  ".esl",  ".nam", ".sdp", ".cdx", ".csg",  ".override",
    ".ghost", ".exe",   ".dll", ".pdb",  ".bak",  ".db",  ".psd", ".jpg", ".jpeg", ".3ds",
    ".max",   ".blend", ".obj", ".xlsx", ".docx", ".7z",  ".zip", ".rar", ".tmp"};

// The extension as Delphi's ExtractFileExt finds it (from the last '.' after the last '\', '/'
// or ':'), lower-cased, is in BSArch's skip list.
inline bool skipped_extension(std::string_view path) {
    const auto at = path.find_last_of(".\\/:");
    if (at == std::string_view::npos || path[at] != '.') return false;
    std::string ext;
    for (char c : path.substr(at)) ext.push_back(names_detail::ascii_lower(c));
    for (const auto s : kSkippedExtensions)
        if (ext == s) return true;
    return false;
}

// How many leading folders to drop from every name of a set of files added together, so the names
// start where BSArch's names start when it packs the folder that was picked:
// - everything is inside a folder named Data or Data Files: drop up to and including it (BSArch
//   cuts its names right after \data\);
// - everything is inside the same other folders, and a game folder (meshes, textures, ...) sits
//   right below them in some name: drop those folders (BSArch cuts its names at the game folder).
// Returns 0 when the names already start with a game folder, when they don't share a top folder,
// or when no game folder or Data folder follows the folders they share.
inline std::size_t shared_folders_to_drop(const std::vector<std::string>& names) {
    using namespace names_detail;
    if (names.empty()) return 0;
    std::vector<std::vector<std::string>> cs;
    cs.reserve(names.size());
    for (const auto& n : names) cs.push_back(components(n));
    for (std::size_t d = 0;; ++d) {
        bool all_data = true, any_folder = false;
        for (const auto& c : cs) {
            const bool data = data_folder_at(c, d);
            if (!data) all_data = false;
            if (data || game_folder_at(c, d)) any_folder = true;
        }
        if (all_data) return d + 1;
        if (any_folder) return d;
        // Go one level deeper only through a folder that every name shares.
        for (const auto& c : cs)
            if (c.size() < d + 2 || c[d] != cs.front()[d]) return 0;
    }
}

// `path` without its first `count` folders ('\' or '/' separated); the separators are kept.
inline std::string drop_folders(std::string_view path, std::size_t count) {
    std::size_t at = 0;
    for (std::size_t k = 0; k < count; ++k) {
        const auto sep = path.find_first_of("\\/", at);
        if (sep == std::string_view::npos) return std::string(path);
        at = sep + 1;
    }
    return std::string(path.substr(at));
}

} // namespace sevenbsa::bsarch
