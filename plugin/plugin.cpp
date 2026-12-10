// 7BSA: external 7-Zip Bethesda archive handler.
// This file is intentionally self-contained apart from the official 7-Zip SDK
// headers and the tested cross-platform ba2_core library.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <thread>
#include <atomic>
#include <windows.h>
#include "sevenzip_abi.hpp"

#include "ba2_core.hpp"
#include "bsa_core.hpp"
#include "parallel_extract.hpp"
#include "path_encoding.hpp"
#include <map>
#include <set>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <new>
#include <oleauto.h>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

using namespace sevenbsa;

// One 7-Zip format per game (and per archive kind for BA2 games). 7-Zip sorts formats by
// name, so the "BA2 "/"BSA " prefixes keep these entries together in the Add to Archive list.
// Each handler opens every version its game uses; new archives get the game's default version.
enum class HandlerProfile {
    Fo4Main,
    Fo4Textures,
    StarfieldMain,
    StarfieldTextures,
    Fo3NvSkyrimLe,
    Morrowind,
    Oblivion,
    SkyrimSe
};
// Main/Textures pairs split a mod folder between two archives when a new archive is created.
enum class SplitRole { None, Main, Textures };
struct ProfileInfo {
    HandlerProfile profile;
    GUID id;
    const wchar_t* name;
    const wchar_t* ini_key; // key in 7BSA.ini [Add to Archive]
    bool texture;
    bool bsa;
    bool tes3;
    SplitRole split;
    std::uint32_t write_version;
    std::uint32_t read_versions[3]; // 0 = unused slot
};
#define PROFILE(p, id, name, key, tex, bsa, tes3, split, ver, r0, r1, r2)                                    \
    {                                                                                                        \
        HandlerProfile::p, {id, 0x82aa, 0x4ab7, {0xa8, 0x51, 0x3e, 0x8c, 0x77, 0x52, 0xb7, 0x19}}, L##name,  \
            L##key, tex, bsa, tes3, SplitRole::split, ver, {                                                 \
            r0, r1, r2                                                                                       \
        }                                                                                                    \
    }
static constexpr ProfileInfo kProfiles[] = {
    // Fallout 4 / 76: new archives use v1, which both the original and next-gen Fallout 4 read.
    // Next-gen v7/v8 archives open here too and keep their version when updated.
    PROFILE(Fo4Main, 0x7d423fb1, "BA2 FO4/76 - Main", "Fallout4Main", false, false, false, Main, 1, 1, 7, 8),
    PROFILE(Fo4Textures, 0x7d423fb2, "BA2 FO4/76 - Textures", "Fallout4Textures", true, false, false,
            Textures, 1, 1, 7, 8),
    // Starfield: Main defaults to v2 (zlib, m=lz4 selects v3); Textures to v3 (LZ4, m=zlib selects v2).
    PROFILE(StarfieldMain, 0x7d423fb3, "BA2 Starfield - Main", "StarfieldMain", false, false, false, Main, 2,
            2, 3, 0),
    PROFILE(StarfieldTextures, 0x7d423fb4, "BA2 Starfield - Textures", "StarfieldTextures", true, false,
            false, Textures, 3, 2, 3, 0),
    // BSArch writes byte-identical v104 archives for Fallout 3, New Vegas and Skyrim LE.
    PROFILE(Fo3NvSkyrimLe, 0x7d423fb5, "BSA FO3/NV, Skyrim LE", "Fallout3NV_SkyrimLE", false, true, false,
            None, 104, 104, 0, 0),
    PROFILE(Morrowind, 0x7d423fb6, "BSA Morrowind", "Morrowind", false, false, true, None, 256, 256, 0, 0),
    PROFILE(Oblivion, 0x7d423fb7, "BSA Oblivion", "Oblivion", false, true, false, None, 103, 103, 0, 0),
    PROFILE(SkyrimSe, 0x7d423fb8, "BSA Skyrim SE/AE", "SkyrimSE", false, true, false, None, 105, 105, 0, 0),
};
#undef PROFILE
static constexpr UInt32 kProfileCount = sizeof(kProfiles) / sizeof(kProfiles[0]);
const ProfileInfo& Info(HandlerProfile p) {
    for (const auto& info : kProfiles)
        if (info.profile == p) return info;
    throw std::invalid_argument("unregistered handler profile");
}
const GUID& ProfileClassId(HandlerProfile p) {
    return Info(p).id;
}
bool ProfileIsTexture(HandlerProfile p) {
    return Info(p).texture;
}
bool ProfileIsBsa(HandlerProfile p) {
    return Info(p).bsa;
}
bool ProfileIsTes3(HandlerProfile p) {
    return Info(p).tes3;
}
SplitRole ProfileSplit(HandlerProfile p) {
    return Info(p).split;
}
bool ProfileAcceptsVersion(HandlerProfile p, std::uint32_t v) {
    for (auto r : Info(p).read_versions)
        if (r && r == v) return true;
    return false;
}
std::uint32_t ProfileWriteVersion(HandlerProfile p) {
    return Info(p).write_version;
}

// ---------------------------------------------------------------------------------------------
// 7BSA.ini, next to the DLL:
//   [Add to Archive]
//   Fallout4Main=1      ; 1 = show in 7-Zip's Add to Archive list, 0 = hide
// A hidden game can still be opened and extracted, but 7-Zip will not write archives with it
// (7-Zip uses the same "can update" flag for the list and for adding files to an open archive).
// Missing file or missing key = shown. Read once per process; 7-Zip loads the DLL at startup.
namespace {
HMODULE ThisModule() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ThisModule), &m);
    return m;
}
std::wstring IniPath() {
    std::wstring path(32768, L'\0');
    const DWORD n = GetModuleFileNameW(ThisModule(), path.data(), static_cast<DWORD>(path.size()));
    if (n == 0 || n >= path.size()) return {};
    path.resize(n);
    const auto slash = path.find_last_of(L"\\/");
    path.resize(slash == std::wstring::npos ? 0 : slash + 1);
    return path + L"7BSA.ini";
}
struct IniSettings {
    bool add_to_archive[kProfileCount];
    IniSettings() {
        const auto path = IniPath();
        const bool exists = !path.empty() && GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
        for (UInt32 i = 0; i < kProfileCount; ++i)
            add_to_archive[i] = !exists || GetPrivateProfileIntW(L"Add to Archive", kProfiles[i].ini_key, 1,
                                                                 path.c_str()) != 0;
    }
};
const IniSettings& Ini() {
    static const IniSettings settings; // thread-safe initialization
    return settings;
}
} // namespace
bool ProfileWritable(HandlerProfile p) {
    for (UInt32 i = 0; i < kProfileCount; ++i)
        if (kProfiles[i].profile == p) return Ini().add_to_archive[i];
    return false;
}

namespace {

struct CallbackError final : std::exception {
    explicit CallbackError(HRESULT value) : hr(value) {}
    const char* what() const noexcept override { return "7-Zip callback aborted"; }
    HRESULT hr;
};

void CheckCallback(HRESULT hr) {
    if (FAILED(hr)) throw CallbackError(hr);
}

template <class T> class ComPtr {
public:
    ComPtr() = default;
    explicit ComPtr(T* p, bool addRef = true) : p_(p) {
        if (p_ && addRef) p_->AddRef();
    }
    ~ComPtr() { reset(); }
    ComPtr(const ComPtr&) = delete;
    ComPtr& operator=(const ComPtr&) = delete;
    ComPtr(ComPtr&& o) noexcept : p_(o.p_) { o.p_ = nullptr; }
    ComPtr& operator=(ComPtr&& o) noexcept {
        if (this != &o) {
            reset();
            p_ = o.p_;
            o.p_ = nullptr;
        }
        return *this;
    }
    void reset(T* p = nullptr, bool addRef = true) {
        if (p_) p_->Release();
        p_ = p;
        if (p_ && addRef) p_->AddRef();
    }
    T* get() const { return p_; }
    T* operator->() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }

private:
    T* p_ = nullptr;
};

void PropBool(PROPVARIANT* p, bool v) {
    p->vt = VT_BOOL;
    p->boolVal = v ? VARIANT_TRUE : VARIANT_FALSE;
}
void PropU64(PROPVARIANT* p, std::uint64_t v) {
    p->vt = VT_UI8;
    p->uhVal.QuadPart = v;
}
void PropBstr(PROPVARIANT* p, const std::wstring& s) {
    p->vt = VT_BSTR;
    p->bstrVal = SysAllocStringLen(s.data(), static_cast<UINT>(s.size()));
}
void PropBin(PROPVARIANT* p, const void* data, UINT size) {
    p->vt = VT_BSTR;
    p->bstrVal = SysAllocStringByteLen(static_cast<const char*>(data), size);
}

std::wstring Utf8ToWide(const std::string& s) {
    if (s.empty()) return {};
    auto convert = [&](UINT cp, DWORD flags) -> std::wstring {
        const int n = MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (n <= 0) return {};
        std::wstring out(static_cast<std::size_t>(n), L'\0');
        if (MultiByteToWideChar(cp, flags, s.data(), static_cast<int>(s.size()), out.data(), n) != n)
            return {};
        return out;
    };
    auto w = convert(CP_UTF8, MB_ERR_INVALID_CHARS);
    if (w.empty()) throw std::runtime_error("invalid Unicode path");
    return w;
}

std::string WideToUtf8(const wchar_t* s, UINT len) {
    if (!s || len == 0) return {};
    const int n = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, static_cast<int>(len), nullptr, 0,
                                      nullptr, nullptr);
    if (n <= 0) throw std::runtime_error("archive path is not representable as UTF-8");
    std::string out(static_cast<std::size_t>(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, s, static_cast<int>(len), out.data(), n, nullptr,
                            nullptr) != n)
        throw std::runtime_error("UTF-8 conversion failed");
    return out;
}

class SevenZipRandomReader final : public RandomAccessReader {
public:
    explicit SevenZipRandomReader(IInStream* s) : stream_(s) {
        IStreamGetSize* gs = nullptr;
        if (s && s->QueryInterface(IID_IStreamGetSize, reinterpret_cast<void**>(&gs)) == S_OK && gs) {
            UInt64 z = 0;
            if (gs->GetSize(&z) == S_OK) size_ = z;
            gs->Release();
        }
    }
    std::optional<std::uint64_t> size() const override { return size_; }
    void read_at(std::uint64_t offset, void* dst, std::size_t bytes) override {
        if (!stream_) throw std::runtime_error("7-Zip input stream is null");
        UInt64 newPos = 0;
        if (stream_->Seek(static_cast<Int64>(offset), STREAM_SEEK_SET, &newPos) != S_OK || newPos != offset)
            throw std::runtime_error("7-Zip input seek failed");
        auto* p = static_cast<std::uint8_t*>(dst);
        std::size_t done = 0;
        while (done < bytes) {
            const UInt32 want = static_cast<UInt32>(std::min<std::size_t>(bytes - done, 1u << 30));
            UInt32 got = 0;
            const HRESULT hr = stream_->Read(p + done, want, &got);
            if (FAILED(hr)) throw std::runtime_error("7-Zip input read failed");
            if (got == 0) throw std::runtime_error("unexpected EOF");
            done += got;
        }
    }

private:
    IInStream* stream_ = nullptr; // owned by handler
    std::optional<std::uint64_t> size_;
};

class SevenZipSeqReader final : public SequentialReader {
public:
    explicit SevenZipSeqReader(ISequentialInStream* s) : stream_(s, false) {}
    std::size_t read(void* dst, std::size_t cap) override {
        const UInt32 want = static_cast<UInt32>(std::min<std::size_t>(cap, 1u << 30));
        UInt32 got = 0;
        const HRESULT hr = stream_->Read(dst, want, &got);
        if (FAILED(hr)) throw std::runtime_error("7-Zip update input read failed");
        return got;
    }

private:
    ComPtr<ISequentialInStream> stream_;
};

// Disk-backed source for retained old entries. The old archive's COM stream
// stays on the calling thread: the existing writer stages every input before
// dispatching compression workers. Do not retain whole members in RAM.
class UpdateSpool final : public SequentialReader, public SequentialWriter {
    HANDLE file_ = INVALID_HANDLE_VALUE;

public:
    UpdateSpool() {
        std::wstring dir(32768, L'\0');
        const auto n = GetTempPathW(static_cast<DWORD>(dir.size()), dir.data());
        if (!n || n >= dir.size()) throw std::runtime_error("cannot locate update temp directory");
        dir.resize(n);
        static std::atomic<std::uint64_t> next{0};
        for (unsigned tries = 0; tries < 128; ++tries) {
            auto path = dir + L"7BSA-update-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                        std::to_wstring(GetTickCount64()) + L"-" + std::to_wstring(next.fetch_add(1)) +
                        L".tmp";
            file_ = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                                FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
            if (file_ != INVALID_HANDLE_VALUE) return;
            const auto err = GetLastError();
            if (err != ERROR_FILE_EXISTS && err != ERROR_ALREADY_EXISTS) break;
        }
        throw std::runtime_error("cannot create update spool");
    }
    ~UpdateSpool() {
        if (file_ != INVALID_HANDLE_VALUE) CloseHandle(file_);
    }
    UpdateSpool(const UpdateSpool&) = delete;
    UpdateSpool& operator=(const UpdateSpool&) = delete;
    void rewind() {
        LARGE_INTEGER zero{};
        if (!SetFilePointerEx(file_, zero, nullptr, FILE_BEGIN))
            throw std::runtime_error("update spool seek failed");
    }
    std::size_t read(void* dst, std::size_t capacity) override {
        DWORD got = 0;
        const DWORD want = static_cast<DWORD>(std::min<std::size_t>(capacity, 1u << 30));
        if (!ReadFile(file_, dst, want, &got, nullptr)) throw std::runtime_error("update spool read failed");
        return got;
    }
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        while (bytes) {
            DWORD done = 0;
            const DWORD want = static_cast<DWORD>(std::min<std::size_t>(bytes, 1u << 30));
            if (!WriteFile(file_, p, want, &done, nullptr) || !done)
                throw std::runtime_error("update spool write failed");
            bytes -= done;
            p += done;
        }
    }
};

class SevenZipSeqWriter final : public SequentialWriter {
public:
    explicit SevenZipSeqWriter(ISequentialOutStream* s) : stream_(s) {}
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        std::size_t done = 0;
        while (done < bytes) {
            const UInt32 want = static_cast<UInt32>(std::min<std::size_t>(bytes - done, 1u << 30));
            UInt32 written = 0;
            const HRESULT hr = stream_->Write(p + done, want, &written);
            if (FAILED(hr) || written == 0) throw std::runtime_error("7-Zip output write failed");
            done += written;
        }
    }

private:
    ISequentialOutStream* stream_ = nullptr; // caller-owned during operation
};

class DiscardWriter final : public SequentialWriter {
public:
    void write(const void*, std::size_t) override {}
};
class CallbackWriter final : public SequentialWriter {
public:
    explicit CallbackWriter(ISequentialOutStream* s) : s_(s) {}
    void write(const void* src, std::size_t bytes) override {
        const auto* p = static_cast<const std::uint8_t*>(src);
        std::size_t done = 0;
        while (done < bytes) {
            UInt32 w = 0;
            const UInt32 n = static_cast<UInt32>(std::min<std::size_t>(bytes - done, 1u << 30));
            HRESULT hr = s_->Write(p + done, n, &w);
            if (FAILED(hr) || w == 0) throw std::runtime_error("extract output failed");
            done += w;
        }
    }

private:
    ISequentialOutStream* s_;
};

bool GetBoolProp(IArchiveUpdateCallback* cb, UInt32 index, PROPID id, bool fallback = false) {
    PROPVARIANT v;
    PropVariantInit(&v);
    bool out = fallback;
    if (cb->GetProperty(index, id, &v) == S_OK && v.vt == VT_BOOL) out = (v.boolVal != VARIANT_FALSE);
    PropVariantClear(&v);
    return out;
}
std::uint64_t GetSizeProp(IArchiveUpdateCallback* cb, UInt32 index) {
    PROPVARIANT v;
    PropVariantInit(&v);
    std::uint64_t out = 0;
    if (cb->GetProperty(index, kpidSize, &v) == S_OK) {
        if (v.vt == VT_UI8)
            out = v.uhVal.QuadPart;
        else if (v.vt == VT_UI4)
            out = v.ulVal;
    }
    PropVariantClear(&v);
    return out;
}

bool Fo4ShouldCompressPath(std::string path) {
    for (char& c : path) {
        if (c == '/') c = '\\';
        if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
    }
    while (path.rfind(".\\", 0) == 0) path.erase(0, 2);
    while (!path.empty() && path.front() == '\\') path.erase(path.begin());

    const auto slash = path.find('\\');
    const std::string root = path.substr(0, slash);
    const auto dot = path.find_last_of('.');
    const std::string ext = dot == std::string::npos ? std::string{} : path.substr(dot);

    // Conservative xEdit/BSArch/CAO-compatible default: sound/voice/music/strings
    // are stored raw, except .fuz and dialogue animation .hkx files. Bethesda's
    // Archive2 can also emit compressed sound/string GNRL members, so this is a
    // compatibility-oriented writer policy, not a proven engine requirement.
    if (ext == ".fuz" || ext == ".hkx") return true;
    return root != "sound" && root != "music" && root != "strings";
}

std::string GetPathProp(IArchiveUpdateCallback* cb, UInt32 index) {
    PROPVARIANT v;
    PropVariantInit(&v);
    if (cb->GetProperty(index, kpidPath, &v) != S_OK || v.vt != VT_BSTR || !v.bstrVal) {
        PropVariantClear(&v);
        throw std::runtime_error("missing archive path");
    }
    std::string out = WideToUtf8(v.bstrVal, SysStringLen(v.bstrVal));
    PropVariantClear(&v);
    return out;
}

} // namespace

class CHandler final : public IInArchive, public IOutArchive, public ISetProperties {
public:
    explicit CHandler(HandlerProfile profile) : profile_(profile) {
        if (ProfileIsTes3(profile)) settings_.compress = false;
    }
    STDMETHOD(QueryInterface)(REFIID iid, void** out) override {
        if (!out) return E_POINTER;
        *out = nullptr;
        if (iid == IID_IUnknown || iid == IID_IInArchive)
            *out = static_cast<IInArchive*>(this);
        else if (iid == IID_IOutArchive && ProfileWritable(profile_))
            *out = static_cast<IOutArchive*>(this);
        else if (iid == IID_ISetProperties)
            *out = static_cast<ISetProperties*>(this);
        else
            return E_NOINTERFACE;
        AddRef();
        return S_OK;
    }
    STDMETHOD_(ULONG, AddRef)() override { return InterlockedIncrement(&refs_); }
    STDMETHOD_(ULONG, Release)() override {
        const ULONG n = InterlockedDecrement(&refs_);
        if (!n) delete this;
        return n;
    }
    Z7_IFACE_COM7_IMP_NONFINAL(IInArchive)
    Z7_IFACE_COM7_IMP_NONFINAL(IOutArchive)
    HRESULT STDMETHODCALLTYPE SetProperties(const wchar_t* const* names, const PROPVARIANT* values,
                                            UInt32 numProps) noexcept override;

private:
    struct WriteSettings {
        std::optional<member_encoding::Mode> encoding; // absent: ASCII write, auto read
        bool compress = true;
        bool share = true;
        bool store_if_larger = true;
        int zlib_level = 6;
        bool libdeflate = false;
        bool zlib_requested = false, lz4f_requested = false, lz4_requested = false;
        int libdeflate_level = 12;
        bool libdeflate_adaptive = false;
        bool libdeflate_content = false;
        bool libdeflate_best = false;
        bool libdeflate_segmented = false;
        bool libdeflate_linked = false;
        int lz4_level = 12;
        uint8_t chunks = 4;
        uint16_t mip_x = 512, mip_y = 512;
        std::size_t libdeflate_cap = 32u << 20;
        bool fallback = false;
        std::size_t threads = 1;
        std::uint64_t worker_memory_budget = 512ull << 20;
        std::optional<std::uint32_t> archive_flags, file_flags;
        bool split_filter = true; // Main/Textures pairs: route DDS files when creating a new archive
    } settings_;
    std::size_t extract_threads_ = std::clamp<std::size_t>(std::thread::hardware_concurrency(), 1, 4);
    std::uint64_t extract_budget_ = 512ull << 20;
    std::vector<std::wstring> decoded_paths_;
    std::vector<std::wstring> DecodePaths(std::optional<member_encoding::Mode> mode) const;
    std::uint32_t WriteVersion() const {
        if (gnrl_) return gnrl_->version();
        if (dx10_) return dx10_->version();
        if (bsa_) return bsa_->version();
        return NewArchiveVersion(profile_, settings_.zlib_requested, settings_.lz4_requested);
    }
    static std::uint32_t NewArchiveVersion(HandlerProfile p, bool zlib, bool lz4) {
        // Starfield has a zlib (v2) and an LZ4 (v3) layout for both archive kinds.
        if (p == HandlerProfile::StarfieldMain && lz4) return 3;
        if (p == HandlerProfile::StarfieldTextures && zlib) return 2;
        return ProfileWriteVersion(p);
    }
    LONG refs_ = 1;
    HandlerProfile profile_;
    ComPtr<IInStream> stream_;
    std::optional<Ba2GnrlArchive> gnrl_;
    std::optional<Ba2Dx10Archive> dx10_;
    std::optional<BsaArchive> bsa_;
    std::optional<Tes3Archive> tes3_;
};

namespace {
std::wstring LowerProp(std::wstring v) {
    for (auto& c : v)
        if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
    return v;
}
std::wstring StringProp(const PROPVARIANT& v) {
    if (v.vt == VT_EMPTY) return L"";
    if (v.vt != VT_BSTR) throw std::invalid_argument("not a string property");
    return LowerProp(v.bstrVal ? std::wstring(v.bstrVal, SysStringLen(v.bstrVal)) : L"");
}
UInt64 NumberProp(const PROPVARIANT& v) {
    if (v.vt == VT_UI4) return v.ulVal;
    if (v.vt == VT_UI8) return v.uhVal.QuadPart;
    const auto s = StringProp(v);
    if (s.empty()) throw std::invalid_argument("empty integer");
    UInt64 result = 0;
    for (auto c : s) {
        if (c < L'0' || c > L'9' || result > (std::numeric_limits<UInt64>::max() - UInt64(c - L'0')) / 10)
            throw std::invalid_argument("invalid integer");
        result = result * 10 + UInt64(c - L'0');
    }
    return result;
}
std::optional<std::uint64_t> ParseMemUse(const PROPVARIANT& v) {
    if (v.vt == VT_UI4 || v.vt == VT_UI8) return NumberProp(v);
    if (v.vt != VT_BSTR) return std::nullopt;
    const auto s = StringProp(v); // lower-cased
    std::size_t i = 0;
    const bool p_prefix = !s.empty() && s[0] == L'p';
    if (p_prefix) i = 1;
    std::uint64_t n = 0;
    const std::size_t digits = i;
    for (; i < s.size() && s[i] >= L'0' && s[i] <= L'9'; ++i) {
        if (n > (std::numeric_limits<std::uint64_t>::max() - 9) / 10) return std::nullopt;
        n = n * 10 + std::uint64_t(s[i] - L'0');
    }
    if (i == digits) return std::nullopt;
    const std::wstring rest = s.substr(i);
    auto percent = [&]() -> std::optional<std::uint64_t> {
        if (n < 1 || n > 100) return std::nullopt;
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (!GlobalMemoryStatusEx(&ms)) return std::nullopt;
        return ms.ullTotalPhys / 100 * n;
    };
    if (p_prefix) return rest.empty() ? percent() : std::nullopt;
    if (rest.empty() || rest == L"b") return n;
    if (rest == L"%") return percent();
    unsigned bits = 0;
    switch (rest[0]) {
    case L'k':
        bits = 10;
        break;
    case L'm':
        bits = 20;
        break;
    case L'g':
        bits = 30;
        break;
    case L't':
        bits = 40;
        break;
    default:
        return std::nullopt;
    }
    if (rest.size() > 2 || (rest.size() == 2 && rest[1] != L'b')) return std::nullopt;
    if (n >= (std::uint64_t(1) << (64 - bits))) return std::nullopt;
    return n << bits;
}
bool SwitchProp(const PROPVARIANT& v) {
    if (v.vt == VT_EMPTY) return true;
    if (v.vt == VT_BOOL) return v.boolVal != VARIANT_FALSE;
    if (v.vt == VT_UI4 || v.vt == VT_UI8) {
        const auto n = NumberProp(v);
        if (n <= 1) return n != 0;
    } else {
        const auto s = StringProp(v);
        if (s == L"on" || s == L"yes" || s == L"1" || s.empty()) return true;
        if (s == L"off" || s == L"no" || s == L"0") return false;
    }
    throw std::invalid_argument("invalid switch");
}
} // namespace
// Validate the full decoded inventory before making names visible to the host.
std::vector<std::wstring> CHandler::DecodePaths(std::optional<member_encoding::Mode> mode) const {
    namespace me = member_encoding;
    std::vector<std::wstring> paths;
    std::map<std::string, std::string> components;
    std::set<std::string> files;
    auto add = [&](const std::string& raw) {
        std::string u;
        if (mode)
            u = me::decode(raw, *mode);
        else {
            try {
                u = me::decode(raw, me::Mode::utf8);
            } catch (const std::runtime_error&) {
                u = me::decode(raw, me::Mode::cp1252);
            }
        }
        auto normalized = me::safe(u);
        auto reg = [&](const std::string& q) {
            auto [it, ok] = components.emplace(me::collision_key(q), q);
            if (!ok && it->second != q) throw std::runtime_error("case-folded path collision");
        };
        reg(normalized);
        if (!files.insert(normalized).second) throw std::runtime_error("duplicate member path");
        for (auto i = normalized.find('/'); i != std::string::npos; i = normalized.find('/', i + 1))
            reg(normalized.substr(0, i));
        paths.push_back(Utf8ToWide(u));
    };
    if (gnrl_)
        for (const auto& e : gnrl_->entries()) add(e.path);
    if (dx10_)
        for (const auto& e : dx10_->entries()) add(e.path);
    if (bsa_)
        for (const auto& e : bsa_->entries()) add(e.path);
    if (tes3_)
        for (const auto& e : tes3_->entries()) add(e.path);
    for (const auto& f : files)
        for (auto i = f.find('/'); i != std::string::npos; i = f.find('/', i + 1))
            if (files.count(f.substr(0, i))) throw std::runtime_error("file/directory collision");
    return paths;
}
Z7_COM7F_IMF(CHandler::SetProperties(const wchar_t* const* names, const PROPVARIANT* values, UInt32 n)) {
    if (n && (!names || !values)) return E_POINTER;
    try {
        WriteSettings next;
        if (ProfileIsTes3(profile_)) next.compress = false;
        auto version = bsa_ || gnrl_ || dx10_ ? WriteVersion() : ProfileWriteVersion(profile_);
        std::optional<UInt64> level;
        std::optional<std::wstring> method;
        bool explicit_ld_level = false, explicit_ld_options = false, explicit_lz4_level = false,
             explicit_ld_cap = false, explicit_ld_fallback = false;
        for (UInt32 i = 0; i < n; ++i) {
            if (!names[i]) return E_INVALIDARG;
            const auto key = LowerProp(names[i]);
            const auto& v = values[i];
            if (!ProfileWritable(profile_) && key != L"mt" && key != L"workmem" && key != L"encoding" &&
                key != L"memuse")
                return E_INVALIDARG;
            if (key == L"encoding") {
                const auto enc = StringProp(v);
                if (enc == L"auto")
                    next.encoding.reset();
                else
                    next.encoding = member_encoding::parse(std::string(enc.begin(), enc.end()));
            } else if (key == L"x") {
                level = NumberProp(v);
                if (*level > 9) return E_INVALIDARG;
            } else if (key == L"0" || key == L"m" || key == L"method") {
                method = StringProp(v);
                if (*method != L"store" && *method != L"copy" && *method != L"zlib" &&
                    *method != L"deflate" && *method != L"libdeflate" && *method != L"lz4" &&
                    *method != L"lz4f")
                    return E_INVALIDARG;
            } else if (key == L"share")
                next.share = SwitchProp(v);
            else if (key == L"storelarger")
                next.store_if_larger = SwitchProp(v);
            else if (key == L"ld") {
                const auto k = NumberProp(v);
                if (k < 1 || k > 12) return E_INVALIDARG;
                next.libdeflate_level = static_cast<int>(k);
                explicit_ld_level = true;
            } else if (key == L"ldlinked") {
                next.libdeflate_linked = SwitchProp(v);
                explicit_ld_options = true;
            } else if (key == L"ldsegmented") {
                next.libdeflate_segmented = SwitchProp(v);
                explicit_ld_options = true;
            } else if (key == L"ldbest") {
                next.libdeflate_best = SwitchProp(v);
                explicit_ld_options = true;
            } else if (key == L"ldcontent") {
                next.libdeflate_content = SwitchProp(v);
                explicit_ld_options = true;
            } else if (key == L"ldauto") {
                next.libdeflate_adaptive = SwitchProp(v);
                explicit_ld_options = true;
            } else if (key == L"ldcap") {
                const auto k = NumberProp(v);
                if (k < 1 || k > (256u << 20)) return E_INVALIDARG;
                next.libdeflate_cap = static_cast<std::size_t>(k);
                explicit_ld_options = true;
                explicit_ld_cap = true;
            } else if (key == L"ldfallback") {
                next.fallback = SwitchProp(v);
                explicit_ld_options = true;
                explicit_ld_fallback = true;
            } else if (key == L"lz4level") {
                if (v.vt == VT_BSTR && StringProp(v) == L"auto")
                    next.lz4_level = 0;
                else {
                    const auto k = NumberProp(v);
                    if (k < 1 || k > 12) return E_INVALIDARG;
                    next.lz4_level = static_cast<int>(k);
                }
                explicit_lz4_level = true;
            } else if (key == L"chunks" || key == L"mipx" || key == L"mipy") {
                if (!ProfileIsTexture(profile_)) return E_INVALIDARG;
                auto k = NumberProp(v);
                if (k < 1 || k > (key == L"chunks" ? 4 : 65535)) return E_INVALIDARG;
                if (key == L"chunks")
                    next.chunks = static_cast<uint8_t>(k);
                else if (key == L"mipx")
                    next.mip_x = static_cast<uint16_t>(k);
                else
                    next.mip_y = static_cast<uint16_t>(k);
            } else if (key == L"af" || key == L"ff") {
                if (!ProfileIsBsa(profile_)) return E_INVALIDARG;
                const auto k = NumberProp(v);
                if (k > std::numeric_limits<std::uint32_t>::max()) return E_INVALIDARG;
                if (key == L"af")
                    next.archive_flags = static_cast<std::uint32_t>(k);
                else
                    next.file_flags = static_cast<std::uint32_t>(k);
            } else if (key == L"mt") {
                auto auto_threads = []() {
                    return std::clamp<std::size_t>(std::thread::hardware_concurrency(), 2, 32);
                };
                if (v.vt == VT_EMPTY || v.vt == VT_BOOL)
                    next.threads = SwitchProp(v) ? auto_threads() : 1;
                else if (v.vt == VT_BSTR) {
                    const auto value = StringProp(v);
                    if (value == L"on" || value == L"yes" || value.empty())
                        next.threads = auto_threads();
                    else if (value == L"off" || value == L"no")
                        next.threads = 1;
                    else {
                        auto n = NumberProp(v);
                        if (n > 64) return E_INVALIDARG;
                        next.threads = static_cast<std::size_t>(std::max<UInt64>(1, n));
                    }
                } else {
                    auto n = NumberProp(v);
                    if (n > 64) return E_INVALIDARG;
                    next.threads = static_cast<std::size_t>(std::max<UInt64>(1, n));
                }
            } else if (key == L"memuse") {
                // Stock dialog "Memory usage for Compressing", same syntax as 7-Zip's own formats:
                // pNN / NN% (of RAM), NN[b|k|m|g|t][b], or a plain byte count. Used as the worker
                // memory budget, kept within the workmem range (64 MiB .. 16 GiB).
                const auto parsed = ParseMemUse(v);
                if (!parsed) return E_INVALIDARG;
                next.worker_memory_budget = std::clamp<std::uint64_t>(*parsed, 64ull << 20, 16384ull << 20);
            } else if (key == L"tm" || key == L"tc" || key == L"ta" || key == L"tp" || key == L"tr") {
                // Stock dialog timestamp options: Bethesda archives store no timestamps.
            } else if (key == L"filter") {
                if (ProfileSplit(profile_) == SplitRole::None) return E_INVALIDARG;
                next.split_filter = SwitchProp(v);
            } else if (key == L"workmem") {
                auto n = NumberProp(v);
                if (n < 1 || n > 16384) return E_INVALIDARG;
                next.worker_memory_budget = n << 20; // MiB
            } else
                return E_INVALIDARG;
        }
        if (!bsa_ && !gnrl_ && !dx10_ && method)
            version = NewArchiveVersion(
                profile_, *method == L"zlib" || *method == L"deflate" || *method == L"libdeflate",
                *method == L"lz4");
        if (level) {
            next.compress = *level != 0;
            next.zlib_level = static_cast<int>(*level);
        }
        if (method) {
            if (*method == L"store" || *method == L"copy")
                next.compress = false;
            else if (!ProfileIsTes3(profile_)) {
                // An explicit codec with -mx=0 is contradictory, not a silent fallback.
                if (level && !*level) return E_INVALIDARG;
                if (version == 3 && *method != L"lz4") return E_INVALIDARG;
                if (version == 105 && *method != L"lz4f") return E_INVALIDARG;
                if (version != 3 && *method == L"lz4") return E_INVALIDARG;
                if (version != 105 && *method == L"lz4f") return E_INVALIDARG;
                next.lz4f_requested = *method == L"lz4f";
                next.lz4_requested = *method == L"lz4";
                next.zlib_requested = *method == L"zlib" || *method == L"deflate" || *method == L"libdeflate";
                if (*method == L"libdeflate") {
#ifndef SEVENBSA_HAVE_LIBDEFLATE
                    return E_NOTIMPL;
#else
                    next.libdeflate = true;
#endif
                }
            }
        }
        // Morrowind accepts codec requests but always stores, as BSArch does.
        if (ProfileIsTes3(profile_)) next.compress = false;
        if ((explicit_ld_level || explicit_ld_options) && !next.libdeflate) return E_INVALIDARG;
        if (next.libdeflate_linked) next.libdeflate_segmented = true;
        if ((next.libdeflate_best && next.libdeflate_content) ||
            (next.libdeflate_segmented && (next.libdeflate_best || next.libdeflate_content)))
            return E_INVALIDARG;
#ifndef SEVENBSA_STATIC_LIBDEFLATE
        if (next.libdeflate_segmented) return E_NOTIMPL;
#endif
        if (next.libdeflate_content || next.libdeflate_best || next.libdeflate_segmented)
            next.libdeflate_adaptive = true;
        if (next.libdeflate_adaptive) {
            if (explicit_ld_level) return E_INVALIDARG;
            if (!explicit_ld_cap) next.libdeflate_cap = 128u << 20;
            if (!explicit_ld_fallback) next.fallback = true;
        }
        if (explicit_lz4_level && (!(version == 3 || version == 105) || !next.compress)) return E_INVALIDARG;
#ifndef SEVENBSA_HAVE_LZ4
        if (next.compress && (version == 3 || version == 105)) return E_NOTIMPL;
#endif
        auto names_checked = DecodePaths(next.encoding);
        settings_ = next;
        decoded_paths_ = std::move(names_checked);
        extract_threads_ = next.threads;
        extract_budget_ = next.worker_memory_budget;
        return S_OK;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_INVALIDARG;
    }
}

Z7_COM7F_IMF(CHandler::Open(IInStream* stream, const UInt64*, IArchiveOpenCallback* cb)) {
    try {
        Close();
        if (!stream) return E_INVALIDARG;
        stream_.reset(stream);
        SevenZipRandomReader r(stream_.get());
        std::array<std::uint8_t, 12> h{};
        r.read_at(0, h.data(), h.size());
        const std::uint32_t version = std::uint32_t(h[4]) | (std::uint32_t(h[5]) << 8) |
                                      (std::uint32_t(h[6]) << 16) | (std::uint32_t(h[7]) << 24);
        if (ProfileIsTes3(profile_)) {
            static const unsigned char magic[] = {0, 1, 0, 0};
            if (std::memcmp(h.data(), magic, 4) != 0) {
                Close();
                return S_FALSE;
            }
            tes3_ = Tes3Archive::open(r);
        } else if (!ProfileAcceptsVersion(profile_, version)) {
            Close();
            return S_FALSE;
        } else if (ProfileIsBsa(profile_)) {
            if (std::memcmp(h.data(), "BSA\0", 4) != 0) {
                Close();
                return S_FALSE;
            }
            bsa_ = BsaArchive::open(r);
        } else {
            if (std::memcmp(h.data(), "BTDX", 4) != 0) {
                Close();
                return S_FALSE;
            }
            if (!ProfileIsTexture(profile_) && std::memcmp(h.data() + 8, "GNRL", 4) == 0)
                gnrl_ = Ba2GnrlArchive::open(r);
            else if (ProfileIsTexture(profile_) && std::memcmp(h.data() + 8, "DX10", 4) == 0)
                dx10_ = Ba2Dx10Archive::open(r);
            else {
                Close();
                return S_FALSE;
            }
        }
        decoded_paths_ = DecodePaths(settings_.encoding);
        if (cb) {
            UInt64 f = gnrl_ ? gnrl_->entries().size()
                             : (dx10_ ? dx10_->entries().size()
                                      : (bsa_ ? bsa_->entries().size() : tes3_->entries().size()));
            CheckCallback(cb->SetTotal(&f, nullptr));
            CheckCallback(cb->SetCompleted(&f, nullptr));
        }
        return S_OK;
    } catch (const CallbackError& e) {
        Close();
        return e.hr;
    } catch (...) {
        Close();
        return S_FALSE;
    }
}
Z7_COM7F_IMF(CHandler::Close()) {
    decoded_paths_.clear();
    gnrl_.reset();
    dx10_.reset();
    bsa_.reset();
    tes3_.reset();
    stream_.reset();
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetNumberOfItems(UInt32* n)) {
    if (!n) return E_POINTER;
    *n = gnrl_ ? static_cast<UInt32>(gnrl_->entries().size())
               : (dx10_ ? static_cast<UInt32>(dx10_->entries().size())
                        : (bsa_ ? static_cast<UInt32>(bsa_->entries().size())
                                : (tes3_ ? static_cast<UInt32>(tes3_->entries().size()) : 0)));
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetProperty(UInt32 i, PROPID id, PROPVARIANT* v)) {
    if (gnrl_) {
        if (i >= gnrl_->entries().size()) return E_INVALIDARG;
        const auto& e = gnrl_->entries()[i];
        switch (id) {
        case kpidPath:
            PropBstr(v, decoded_paths_.at(i));
            break;
        case kpidIsDir:
            PropBool(v, false);
            break;
        case kpidSize:
            PropU64(v, e.unpacked_size);
            break;
        case kpidPackSize:
            PropU64(v, e.stored_size());
            break;
        case kpidMethod:
            PropBstr(v, e.compressed() ? (gnrl_->version() == 3 ? L"LZ4" : L"zlib") : L"Store");
            break;
        }
        return S_OK;
    }
    if (dx10_) {
        if (i >= dx10_->entries().size()) return E_INVALIDARG;
        const auto& e = dx10_->entries()[i];
        switch (id) {
        case kpidPath:
            PropBstr(v, decoded_paths_.at(i));
            break;
        case kpidIsDir:
            PropBool(v, false);
            break;
        case kpidSize:
            PropU64(v, e.reconstructed_size());
            break;
        case kpidPackSize:
            PropU64(v, e.stored_size());
            break;
        case kpidMethod: {
            std::wstring m = e.any_compressed() ? (dx10_->version() == 3 ? L"LZ4" : L"zlib") : L"Store";
            m += L" (" + std::to_wstring(e.chunks.size()) + L" chunks)";
            PropBstr(v, m);
            break;
        }
        }
        return S_OK;
    }
    if (bsa_) {
        if (i >= bsa_->entries().size()) return E_INVALIDARG;
        const auto& e = bsa_->entries()[i];
        switch (id) {
        case kpidPath:
            PropBstr(v, decoded_paths_.at(i));
            break;
        case kpidIsDir:
            PropBool(v, false);
            break;
        case kpidSize:
            PropU64(v, e.unpacked_size);
            break;
        case kpidPackSize:
            PropU64(v, e.packed_size());
            break;
        case kpidMethod:
            PropBstr(v, e.compressed ? (bsa_->version() >= 105 ? L"LZ4 frame" : L"zlib") : L"Store");
            break;
        }
        return S_OK;
    }
    if (tes3_) {
        if (i >= tes3_->entries().size()) return E_INVALIDARG;
        const auto& e = tes3_->entries()[i];
        switch (id) {
        case kpidPath:
            PropBstr(v, decoded_paths_.at(i));
            break;
        case kpidIsDir:
            PropBool(v, false);
            break;
        case kpidSize:
        case kpidPackSize:
            PropU64(v, e.size);
            break;
        case kpidMethod:
            PropBstr(v, L"Store");
            break;
        }
        return S_OK;
    }
    return E_INVALIDARG;
}
Z7_COM7F_IMF(CHandler::Extract(const UInt32* idx, UInt32 n, Int32 test, IArchiveExtractCallback* cb)) {
    if ((!gnrl_ && !dx10_ && !bsa_ && !tes3_) || !stream_ || !cb) return E_FAIL;
    try {
        namespace pe = parallel_extract;
        const bool all = (n == (UInt32)(Int32)-1);
        const UInt32 count = gnrl_ ? static_cast<UInt32>(gnrl_->entries().size())
                                   : (dx10_ ? static_cast<UInt32>(dx10_->entries().size())
                                            : (bsa_ ? static_cast<UInt32>(bsa_->entries().size())
                                                    : static_cast<UInt32>(tes3_->entries().size())));
        if (all)
            n = count;
        else if (n && !idx)
            return E_INVALIDARG;
        auto itemSize = [&](UInt32 i) -> UInt64 {
            return gnrl_ ? gnrl_->entries()[i].unpacked_size
                         : (dx10_ ? dx10_->entries()[i].reconstructed_size()
                                  : (bsa_ ? bsa_->entries()[i].unpacked_size : tes3_->entries()[i].size));
        };
        UInt64 total = 0;
        for (UInt32 k = 0; k < n; k++) {
            UInt32 i = all ? k : idx[k];
            if (i >= count || itemSize(i) > std::numeric_limits<UInt64>::max() - total) return E_INVALIDARG;
            total += itemSize(i);
        }
        CheckCallback(cb->SetTotal(total));
        UInt64 done = 0;
        SevenZipRandomReader rr(stream_.get());
        auto decode = [&](RandomAccessReader& reader, std::size_t i, SequentialWriter& sink,
                          const std::function<void(std::uint64_t)>& progress) {
            if (gnrl_)
                gnrl_->extract(reader, i, sink, pe::buffer_size, progress);
            else if (dx10_)
                dx10_->extract(reader, i, sink, pe::buffer_size, progress);
            else if (bsa_)
                bsa_->extract(reader, i, sink, pe::buffer_size, progress);
            else
                tes3_->extract(reader, i, sink, pe::buffer_size, progress);
        };
        auto plan = [&](UInt32 i) {
            if (gnrl_) return pe::plan(*gnrl_, i, test != 0);
            if (dx10_) return pe::plan(*dx10_, i, test != 0);
            if (bsa_) return pe::plan(*bsa_, i, test != 0);
            return pe::plan(*tes3_, i, test != 0);
        };
        const Int32 ask = test ? NArchive::NExtract::NAskMode::kTest : NArchive::NExtract::NAskMode::kExtract;
        // Deliver one member at a time; all host callbacks and stream writes
        // stay on the invoking thread, even when decoding happens in workers.
        auto deliver = [&](UInt32 i, const pe::Result* prepared) {
            ISequentialOutStream* raw = nullptr;
            const HRESULT streamHr = cb->GetStream(i, &raw, ask);
            ComPtr<ISequentialOutStream> out(raw, false);
            CheckCallback(streamHr);
            CheckCallback(cb->PrepareOperation(ask));
            auto progress = [&](std::uint64_t memberDone) {
                UInt64 value = done + memberDone;
                CheckCallback(cb->SetCompleted(&value));
            };
            Int32 result = NArchive::NExtract::NOperationResult::kOK;
            try {
                if (prepared) {
                    if (prepared->error) std::rethrow_exception(prepared->error);
                    if (!test && out) {
                        CallbackWriter sink(out.get());
                        for (std::size_t pos = 0; pos < prepared->decoded.size();) {
                            auto take =
                                std::min<std::size_t>(pe::buffer_size, prepared->decoded.size() - pos);
                            sink.write(prepared->decoded.data() + pos, take);
                            pos += take;
                            progress(pos);
                        }
                    }
                    progress(itemSize(i));
                } else if (test || !out) {
                    DiscardWriter sink;
                    decode(rr, i, sink, progress);
                } else {
                    CallbackWriter sink(out.get());
                    decode(rr, i, sink, progress);
                }
            } catch (const CallbackError&) {
                throw;
            } catch (...) {
                result = NArchive::NExtract::NOperationResult::kDataError;
            }
            out.reset();
            CheckCallback(cb->SetOperationResult(result));
            done += itemSize(i);
            CheckCallback(cb->SetCompleted(&done));
        };
        std::unique_ptr<pe::Pool> pool;
        for (UInt32 k = 0; k < n;) {
            std::vector<pe::Plan> plans;
            std::uint64_t reserved = 0;
            // Small/medium members can be staged within the budget.
            // Large members retain the original streaming path.
            if (extract_threads_ > 1) {
                for (UInt32 pos = k; pos < n && plans.size() < extract_threads_ * 8; ++pos) {
                    auto p = plan(all ? pos : idx[pos]);
                    if (!p.compressed) break;
                    const auto cost =
                        pe::decode_leader(plans, p, plans.size()) == plans.size() ? p.reserve : 0;
                    if (cost > extract_budget_ - reserved) break;
                    reserved += cost;
                    plans.push_back(std::move(p));
                }
            }
            if (plans.size() < 2) {
                deliver(all ? k : idx[k], nullptr);
                ++k;
                continue;
            }
            if (!pool)
                pool = std::make_unique<pe::Pool>(
                    std::min<std::size_t>({extract_threads_, static_cast<std::size_t>(n),
                                           static_cast<std::size_t>(extract_budget_ / (16 * pe::MiB))}));
            auto results = pe::run_batch(*pool, rr, plans, test != 0, extract_budget_, decode,
                                         [&] { CheckCallback(cb->SetCompleted(&done)); });
            for (std::size_t j = 0; j < plans.size(); ++j)
                deliver(static_cast<UInt32>(plans[j].index), &results[j]);
            k += static_cast<UInt32>(plans.size());
        }
        return S_OK;
    } catch (const CallbackError& e) {
        return e.hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

Z7_COM7F_IMF(CHandler::GetArchiveProperty(PROPID id, PROPVARIANT* v)) {
    if (!gnrl_ && !dx10_ && !bsa_ && !tes3_) return S_OK;
    if (id == kpidCharacts) {
        if (gnrl_)
            PropBstr(v, L"BTDX GNRL v" + std::to_wstring(gnrl_->version()));
        else if (dx10_)
            PropBstr(v, L"BTDX DX10 v" + std::to_wstring(dx10_->version()));
        else if (bsa_)
            PropBstr(v, L"BSA TES4-family v" + std::to_wstring(bsa_->version()));
        else
            PropBstr(v, L"BSA TES3");
    } else if (id == kpidPhySize && stream_) {
        IStreamGetSize* gs = nullptr;
        if (stream_->QueryInterface(IID_IStreamGetSize, (void**)&gs) == S_OK && gs) {
            UInt64 s = 0;
            if (gs->GetSize(&s) == S_OK) PropU64(v, s);
            gs->Release();
        }
    }
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetNumberOfProperties(UInt32* n)) {
    *n = 5;
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetPropertyInfo(UInt32 i, BSTR* n, PROPID* p, VARTYPE* t)) {
    static const PROPID ids[] = {kpidPath, kpidIsDir, kpidSize, kpidPackSize, kpidMethod};
    static const VARTYPE ts[] = {VT_BSTR, VT_BOOL, VT_UI8, VT_UI8, VT_BSTR};
    static const wchar_t* ns[] = {L"Path", L"Folder", L"Size", L"Packed Size", L"Method"};
    if (i >= 5) return E_INVALIDARG;
    if (n) *n = SysAllocString(ns[i]);
    if (p) *p = ids[i];
    if (t) *t = ts[i];
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetNumberOfArchiveProperties(UInt32* n)) {
    *n = 0;
    return S_OK;
}
Z7_COM7F_IMF(CHandler::GetArchivePropertyInfo(UInt32, BSTR*, PROPID*, VARTYPE*)) {
    return E_INVALIDARG;
}
Z7_COM7F_IMF(CHandler::GetFileTimeType(UInt32* t)) {
    if (!t) return E_POINTER;
    *t = NFileTimeType::kWindows;
    return S_OK;
}
Z7_COM7F_IMF(CHandler::UpdateItems(ISequentialOutStream* out, UInt32 num, IArchiveUpdateCallback* cb)) {
    if (!ProfileWritable(profile_)) return E_NOTIMPL;
    if (settings_.compress && ((settings_.lz4f_requested && WriteVersion() != 105) ||
                               (settings_.zlib_requested && (WriteVersion() == 105 || WriteVersion() == 3))))
        return E_INVALIDARG;
#ifndef SEVENBSA_HAVE_LZ4
    if (settings_.compress && (WriteVersion() == 3 || WriteVersion() == 105)) return E_NOTIMPL;
#endif
    if (!out || !cb) return E_POINTER;
    try {
        std::vector<InputEntry> inputs;
        std::vector<bool> callback_streams;
        inputs.reserve(num);
        callback_streams.reserve(num);
        // Updating a salvage-only inventory would rewrite unknown asset names.
        if ((gnrl_ && !gnrl_->name_table_offset()) || (dx10_ && !dx10_->name_table_offset()) ||
            (bsa_ && (!bsa_->directory_names_present() || !bsa_->file_names_present())))
            return E_NOTIMPL;
        auto old_path = [&](UInt32 old) -> const std::string& {
            if (gnrl_) return gnrl_->entries().at(old).path;
            if (dx10_) return dx10_->entries().at(old).path;
            if (bsa_) return bsa_->entries().at(old).path;
            if (tes3_) return tes3_->entries().at(old).path;
            throw std::runtime_error("missing old archive");
        };
        auto old_size = [&](UInt32 old) -> std::uint64_t {
            if (gnrl_) return gnrl_->entries().at(old).unpacked_size;
            if (dx10_) return dx10_->entries().at(old).reconstructed_size();
            if (bsa_) return bsa_->entries().at(old).unpacked_size;
            if (tes3_) return tes3_->entries().at(old).size;
            throw std::runtime_error("missing old archive");
        };
        UInt64 total = 0;
        // Creating a new archive with a Main/Textures game entry: Main takes everything except
        // .dds files and Textures takes only .dds files, so running Add to Archive once with each
        // entry on the same folder produces the pair. Skipped files are never opened, so 7-Zip's
        // "Delete files after compression" leaves them alone. Updates of an open archive add
        // whatever they are given.
        const bool creating = !gnrl_ && !dx10_ && !bsa_ && !tes3_;
        const SplitRole split = creating && settings_.split_filter ? ProfileSplit(profile_) : SplitRole::None;
        UInt32 skipped = 0;
        std::map<std::string, std::string> components;
        std::set<std::string> files;
        for (UInt32 i = 0; i < num; i++) {
            Int32 nd = 0, np = 0;
            UInt32 old = 0;
            CheckCallback(cb->GetUpdateItemInfo(i, &nd, &np, &old));
            if ((!nd || !np) && old >= decoded_paths_.size()) return E_INVALIDARG;
            const bool is_dir = np && GetBoolProp(cb, i, kpidIsDir, false);
            if (is_dir) {
                CheckCallback(cb->SetOperationResult(NArchive::NUpdate::NOperationResult::kOK));
                continue;
            }
            InputEntry e;
            const auto raw_unicode =
                np ? GetPathProp(cb, i)
                   : WideToUtf8(decoded_paths_[old].data(), static_cast<UINT>(decoded_paths_[old].size()));
            auto unicode = member_encoding::safe(raw_unicode);
            if (split != SplitRole::None && nd && np) {
                const bool dds =
                    unicode.size() >= 4 && _stricmp(unicode.c_str() + unicode.size() - 4, ".dds") == 0;
                if (dds != (split == SplitRole::Textures)) {
                    ++skipped;
                    CheckCallback(cb->SetOperationResult(NArchive::NUpdate::NOperationResult::kOK));
                    continue;
                }
            }
            auto reg = [&](const std::string& q) {
                auto [it, ok] = components.emplace(member_encoding::collision_key(q), q);
                if (!ok && it->second != q) throw std::runtime_error("case-folded path collision");
            };
            reg(unicode);
            if (!files.insert(unicode).second) throw std::runtime_error("duplicate normalized path");
            for (auto pos = unicode.find('/'); pos != std::string::npos; pos = unicode.find('/', pos + 1))
                reg(unicode.substr(0, pos));
            e.path = np ? member_encoding::encode(unicode,
                                                  settings_.encoding.value_or(member_encoding::Mode::ascii))
                        : old_path(old);
            e.declared_size = nd ? GetSizeProp(cb, i) : old_size(old);
            if (!ProfileIsTexture(profile_) && e.declared_size > std::numeric_limits<std::uint32_t>::max())
                return E_INVALIDARG;
            if (e.declared_size > std::numeric_limits<UInt64>::max() - total) return E_INVALIDARG;
            total += e.declared_size;
            e.compress = ProfileIsTexture(profile_) ? true : Fo4ShouldCompressPath(e.path);
            if (nd)
                e.open = [cb, i]() -> std::unique_ptr<SequentialReader> {
                    ISequentialInStream* s = nullptr;
                    HRESULT h = cb->GetStream(i, &s);
                    if (h != S_OK || !s) throw CallbackError(h == S_OK ? E_FAIL : h);
                    return std::make_unique<SevenZipSeqReader>(s);
                };
            else
                e.open = [this, cb, old]() -> std::unique_ptr<SequentialReader> {
                    auto spool = std::make_unique<UpdateSpool>();
                    SevenZipRandomReader reader(stream_.get());
                    const auto poll = [&](std::uint64_t) { CheckCallback(cb->SetCompleted(nullptr)); };
                    constexpr std::size_t block = 256u << 10;
                    if (gnrl_)
                        gnrl_->extract(reader, old, *spool, block, poll);
                    else if (dx10_)
                        dx10_->extract(reader, old, *spool, block, poll);
                    else if (bsa_)
                        bsa_->extract(reader, old, *spool, block, poll);
                    else if (tes3_)
                        tes3_->extract(reader, old, *spool, block, poll);
                    else
                        throw std::runtime_error("missing old archive");
                    spool->rewind();
                    return spool;
                };
            callback_streams.push_back(nd != 0);
            inputs.push_back(std::move(e));
        }
        for (const auto& f : files)
            for (auto i = f.find('/'); i != std::string::npos; i = f.find('/', i + 1))
                if (files.count(f.substr(0, i))) return E_INVALIDARG;
        // Nothing left for this half of the pair (e.g. Textures on a folder without .dds files):
        // fail instead of writing an empty archive.
        if (inputs.empty() && skipped) return HRESULT_FROM_WIN32(ERROR_NO_MORE_FILES);
        CheckCallback(cb->SetTotal(total));
        SevenZipSeqWriter writer(out);
        auto progress = [cb](std::uint64_t completed) {
            UInt64 v = completed;
            CheckCallback(cb->SetCompleted(&v));
        };
        auto completed = [cb, &callback_streams](std::size_t preparedIndex) {
            if (preparedIndex >= callback_streams.size()) throw CallbackError(E_FAIL);
            if (callback_streams[preparedIndex])
                CheckCallback(cb->SetOperationResult(NArchive::NUpdate::NOperationResult::kOK));
        };
        auto common = [&](auto& opts) {
            opts.version = WriteVersion();
            opts.compress = settings_.compress;
            opts.zlib_level = settings_.zlib_level;
            opts.share = settings_.share;
            opts.store_if_larger = settings_.store_if_larger;
            opts.use_libdeflate = settings_.libdeflate;
            opts.libdeflate_level = settings_.libdeflate_level;
            opts.libdeflate_adaptive = settings_.libdeflate_adaptive;
            opts.libdeflate_content = settings_.libdeflate_content;
            opts.libdeflate_best = settings_.libdeflate_best;
            opts.libdeflate_segmented = settings_.libdeflate_segmented;
            opts.libdeflate_linked = settings_.libdeflate_linked;
            opts.lz4_level = settings_.lz4_level;
            opts.libdeflate_max_input_bytes = settings_.libdeflate_cap;
            opts.allow_streaming_fallback = settings_.fallback;
            opts.progress = progress;
            opts.input_consumed = completed;
            opts.threads = settings_.threads;
            opts.worker_memory_budget = settings_.worker_memory_budget;
        };
        if (ProfileIsTes3(profile_)) {
            Tes3WriteOptions opts;
            opts.share = settings_.share;
            opts.progress = progress;
            opts.input_consumed = completed;
            opts.threads = settings_.threads;
            opts.worker_memory_budget = settings_.worker_memory_budget;
            Tes3Writer::write(inputs, writer, opts);
        } else if (ProfileIsBsa(profile_)) {
            BsaWriteOptions opts;
            common(opts);
            opts.archive_flags = settings_.archive_flags;
            opts.file_flags = settings_.file_flags;
            BsaWriter::write(inputs, writer, opts);
        } else if (ProfileIsTexture(profile_)) {
            Dx10WriteOptions opts;
            common(opts);
            opts.max_chunk_count = settings_.chunks;
            opts.single_mip_chunk_x = settings_.mip_x;
            opts.single_mip_chunk_y = settings_.mip_y;
            Ba2Dx10Writer::write(inputs, writer, opts);
        } else {
            GnrlWriteOptions opts;
            common(opts);
            Ba2GnrlWriter::write(inputs, writer, opts);
        }
        UInt64 exact = total;
        CheckCallback(cb->SetCompleted(&exact));
        return S_OK;
    } catch (const CallbackError& e) {
        return e.hr;
    } catch (const std::bad_alloc&) {
        return E_OUTOFMEMORY;
    } catch (...) {
        return E_FAIL;
    }
}

namespace {
HandlerProfile IndexProfile(UInt32 i) {
    if (i >= kProfileCount) throw std::out_of_range("format index");
    return kProfiles[i].profile;
}
const wchar_t* ProfileName(HandlerProfile p) {
    return Info(p).name;
}
HRESULT FormatProp(HandlerProfile profile, PROPID id, PROPVARIANT* v) {
    switch (id) {
    case NArchive::NHandlerPropID::kName:
        PropBstr(v, ProfileName(profile));
        break;
    case NArchive::NHandlerPropID::kExtension:
        PropBstr(v, (ProfileIsBsa(profile) || ProfileIsTes3(profile)) ? L"bsa" : L"ba2");
        break;
    case NArchive::NHandlerPropID::kUpdate:
        PropBool(v, ProfileWritable(profile));
        break;
    case NArchive::NHandlerPropID::kKeepName:
        PropBool(v, false);
        break;
    case NArchive::NHandlerPropID::kClassID: {
        const auto& g = ProfileClassId(profile);
        PropBin(v, &g, sizeof(g));
        break;
    }
    case NArchive::NHandlerPropID::kSignature:
        PropBin(v, ProfileIsTes3(profile) ? "\0\1\0\0" : (ProfileIsBsa(profile) ? "BSA\0" : "BTDX"), 4);
        break;
    case NArchive::NHandlerPropID::kSignatureOffset:
        v->vt = VT_UI4;
        v->ulVal = 0;
        break;
    }
    return S_OK;
}
} // namespace
extern "C" HRESULT WINAPI CreateObject(const GUID* c, const GUID* i, void** o) {
    if (!c || !i || !o) return E_POINTER;
    *o = nullptr;
    const ProfileInfo* info = nullptr;
    for (const auto& p : kProfiles)
        if (*c == p.id) {
            info = &p;
            break;
        }
    if (!info) return CLASS_E_CLASSNOTAVAILABLE;
    const auto profile = info->profile;
    if (*i != IID_IInArchive && *i != IID_IOutArchive) return E_NOINTERFACE;
    if (!ProfileWritable(profile) && *i == IID_IOutArchive) return E_NOINTERFACE;
    auto* h = new (std::nothrow) CHandler(profile);
    if (!h) return E_OUTOFMEMORY;
    HRESULT hr = h->QueryInterface(*i, o);
    h->Release();
    return hr;
}
extern "C" HRESULT WINAPI GetNumberOfFormats(UInt32* n) {
    if (!n) return E_POINTER;
    *n = kProfileCount;
    return S_OK;
}
extern "C" HRESULT WINAPI GetHandlerProperty2(UInt32 i, PROPID p, PROPVARIANT* v) {
    if (i >= kProfileCount) return E_INVALIDARG;
    try {
        return FormatProp(IndexProfile(i), p, v);
    } catch (...) {
        return E_INVALIDARG;
    }
}
extern "C" HRESULT WINAPI GetHandlerProperty(PROPID p, PROPVARIANT* v) {
    return FormatProp(HandlerProfile::Fo4Main, p, v);
}
