#pragma once
// Windows CRT narrow argv is locale-dependent. Convert UTF-16 argv to UTF-8
// losslessly, then use member_encoding::fs_path for external filesystem paths.
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>
inline int run_utf8_main(int argc, wchar_t** argv, int (*entry)(int, char**)) {
    try {
        std::vector<std::string> strings;
        strings.reserve(argc);
        for (int i = 0; i < argc; ++i) {
            const int n =
                WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, nullptr, 0, nullptr, nullptr);
            if (n <= 0) throw std::runtime_error("invalid UTF-16 argument");
            std::string s(static_cast<std::size_t>(n), '\0');
            if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, argv[i], -1, s.data(), n, nullptr,
                                    nullptr) != n)
                throw std::runtime_error("argument conversion failed");
            s.pop_back();
            strings.push_back(std::move(s));
        }
        std::vector<char*> raw;
        raw.reserve(argc + 1);
        for (auto& s : strings) raw.push_back(s.data());
        raw.push_back(nullptr);
        return entry(argc, raw.data());
    } catch (const std::exception& e) {
        std::cerr << "error: " << e.what() << '\n';
        return 1;
    }
}
#define SEVENBSA_CLI_MAIN(entry)                                                                             \
    int wmain(int argc, wchar_t** argv) {                                                                    \
        return run_utf8_main(argc, argv, entry);                                                             \
    }
#else
#define SEVENBSA_CLI_MAIN(entry)                                                                             \
    int main(int argc, char** argv) {                                                                        \
        return entry(argc, argv);                                                                            \
    }
#endif
