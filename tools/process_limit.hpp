#pragma once
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <stdexcept>
#include <string>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/resource.h>
#endif
namespace sevenbsa::cli {
// Standalone native processes ONLY. A format-handler DLL must never limit
// its host process. This is address space on Linux and private committed
// process memory on Windows, not an RSS cap. Fail closed if unavailable.
inline void apply_process_limit() {
    const char* text = std::getenv("SEVENBSA_PROCESS_LIMIT_MIB");
    if (!text) return;
    std::string value(text);
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos)
        throw std::runtime_error("invalid SEVENBSA_PROCESS_LIMIT_MIB");
    auto mib = std::stoull(value);
    if (!mib || mib > 16384) throw std::runtime_error("process limit must be 1..16384 MiB");
    const auto bytes = std::uint64_t(mib) << 20;
#if defined(_WIN32)
    // Wine can report success for a Job Object limit without enforcing
    // committed memory. Refuse an asserted hard limit there, rather than
    // silently continue with a false guarantee.
    if (auto ntdll = GetModuleHandleW(L"ntdll.dll"); ntdll && GetProcAddress(ntdll, "wine_get_version"))
        throw std::runtime_error("process memory limit is not certified under Wine");
    if (bytes > std::numeric_limits<SIZE_T>::max())
        throw std::runtime_error("process memory limit exceeds addressable size");
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) throw std::runtime_error("cannot create process memory job");
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    info.ProcessMemoryLimit = static_cast<SIZE_T>(bytes);
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info)) ||
        !AssignProcessToJobObject(job, GetCurrentProcess())) {
        CloseHandle(job);
        throw std::runtime_error("cannot enforce process memory limit (job assignment may be restricted)");
    }
    // Keep the handle alive until exit; no kill-on-close and no child process.
    // The OS closes it on process termination.
#elif defined(__linux__)
    struct rlimit limits {};
    if (getrlimit(RLIMIT_AS, &limits) != 0)
        throw std::runtime_error("cannot query process address-space limit");
    if (bytes > std::numeric_limits<rlim_t>::max())
        throw std::runtime_error("process memory limit exceeds addressable size");
    const auto cap = static_cast<rlim_t>(bytes);
    // Never relax an existing lower soft or hard limit.
    if (limits.rlim_cur == RLIM_INFINITY || cap < limits.rlim_cur) limits.rlim_cur = cap;
    if (setrlimit(RLIMIT_AS, &limits) != 0)
        throw std::runtime_error("cannot enforce process address-space limit");
#else
    throw std::runtime_error("native process memory limit is unavailable on this platform");
#endif
}
} // namespace sevenbsa::cli
