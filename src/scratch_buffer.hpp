#pragma once
#include <cstddef>
#include <memory>
#include <type_traits>
#include <limits>
#include <new>
#include <utility>
#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#elif defined(__linux__)
#include <sys/mman.h>
#endif
#if defined(__has_feature)
#if __has_feature(address_sanitizer)
#define B7_SCRATCH_ASAN 1
#endif
#endif
#if defined(__SANITIZE_ADDRESS__)
#define B7_SCRATCH_ASAN 1
#endif
namespace sevenbsa::detail {
// Byte scratch is overwritten by a checked reader or codec before use.
// Directly map large buffers so their physical pages are released on scope
// exit instead of being retained in per-thread heap arenas. Small buffers
// retain the ordinary allocator, and unsupported platforms use it throughout.
// These buffers contain implicit-lifetime, trivially destructible byte types.
template <class T> class ScratchBuffer {
    static_assert(std::is_same_v<T, char> || std::is_same_v<T, unsigned char>);
    std::size_t size_ = 0;
    T* bytes_ = nullptr;
    bool mapped_ = false;
    void release() noexcept {
        if (mapped_) {
#if defined(_WIN32)
            VirtualFree(bytes_, 0, MEM_RELEASE);
#elif defined(__linux__)
            munmap(bytes_, size_);
#endif
        } else
            delete[] bytes_;
        bytes_ = nullptr;
        size_ = 0;
        mapped_ = false;
    }

public:
    explicit ScratchBuffer(std::size_t size) : size_(size) {
        constexpr std::size_t map_threshold = 1u << 20;
        if (size >= map_threshold) {
#if !defined(B7_SCRATCH_ASAN)
#if defined(_WIN32)
            bytes_ = static_cast<T*>(VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            if (!bytes_) throw std::bad_alloc();
            mapped_ = true;
#elif defined(__linux__)
            void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
            if (p == MAP_FAILED) throw std::bad_alloc();
            bytes_ = static_cast<T*>(p);
            mapped_ = true;
#endif

#endif
        }
        if (!mapped_) bytes_ = new T[size];
    }
    ~ScratchBuffer() { release(); }
    ScratchBuffer(const ScratchBuffer&) = delete;
    ScratchBuffer& operator=(const ScratchBuffer&) = delete;
    ScratchBuffer(ScratchBuffer&& other) noexcept
        : size_(std::exchange(other.size_, 0)), bytes_(std::exchange(other.bytes_, nullptr)),
          mapped_(std::exchange(other.mapped_, false)) {}
    ScratchBuffer& operator=(ScratchBuffer&& other) noexcept {
        if (this != &other) {
            release();
            size_ = std::exchange(other.size_, 0);
            bytes_ = std::exchange(other.bytes_, nullptr);
            mapped_ = std::exchange(other.mapped_, false);
        }
        return *this;
    }
    T* data() noexcept { return bytes_; }
    const T* data() const noexcept { return bytes_; }
    std::size_t size() const noexcept { return size_; }
};
} // namespace sevenbsa::detail
