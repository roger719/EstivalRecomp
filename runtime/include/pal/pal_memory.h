#pragma once

#include <cstdint>
#include <cstddef>
#include <cstring>
#include <atomic>
#include <map>
#include <vector>
#include <mutex>
#include <stdexcept>
#include <iostream>
#include "cpu_context.h"

namespace HLETracker {
    inline std::string& last_hle_name() {
        static thread_local std::string name = "None";
        return name;
    }
    inline uint32_t& last_hle_id() {
        static thread_local uint32_t id = 0;
        return id;
    }
    inline const CPUContext*& current_ctx() {
        static thread_local const CPUContext* ctx = nullptr;
        return ctx;
    }
}

#if defined(__SWITCH__)
#include <switch.h>
#else
#include <sys/mman.h>
#include <unistd.h>
#endif

enum class MemoryProt {
    None = 0,
    Read = 1,
    Write = 2,
    Exec = 4,
    ReadWrite = 3,
    ReadExec = 5,
    ReadWriteExec = 7
};

struct CommittedRegion {
    uint32_t guest_addr;
    size_t size;
    MemoryProt prot;
};

class PALMemory {
private:
    // Hot fields packed into the first L1 cache line for minimal AArch64 load latency
    uint8_t* m_base_addr;
    uint32_t m_arena_min = 0x1000u;
    uint32_t m_arena_span = 0xFFFFE000u; // valid iff (guest_addr - m_arena_min) <= (m_arena_span - N)
    size_t m_arena_size;
    uint64_t m_arena_max = 0x100000000ULL;
    std::map<uint32_t, CommittedRegion> m_committed_regions;
    mutable std::mutex m_mutex;

public:
    PALMemory();
    ~PALMemory();

    bool reserve_arena(size_t size_bytes = 0x100000000ULL); // 4GB Arena (or 896MB direct-mapped HeapRegion on Switch)
    bool commit(uint32_t guest_addr, size_t size, MemoryProt prot = MemoryProt::ReadWrite);
    bool uncommit(uint32_t guest_addr, size_t size);

#if defined(__GNUC__) || defined(__clang__)
#define PAL_ALWAYS_INLINE __attribute__((always_inline)) inline
#else
#define PAL_ALWAYS_INLINE inline
#endif

    PAL_ALWAYS_INLINE uint8_t* get_base() const { return m_base_addr; }

    PAL_ALWAYS_INLINE bool is_invalid_range(uint32_t guest_addr, size_t size) const {
        return !m_base_addr || guest_addr < m_arena_min ||
               (static_cast<uint64_t>(guest_addr) + size) > m_arena_max;
    }

    // Accessors avec gestion propre des accès non alignés (sans UB)
#if defined(__SWITCH__)
    // Switch direct-mapped 896 MB arena [0x74000000 .. 0xAC000000): compile-time constants
    // eliminate per-access m_arena_min/m_arena_span memory loads and allow GCC to hoist bounds!
    static constexpr uint32_t kSwitchArenaMin  = 0x74000000u;
    static constexpr uint32_t kSwitchArenaSafe = 0x37FF0000u; // 64 KB guard margin at top of 896 MB
#define PAL_CHECK_OOB(addr, sz) __builtin_expect(((addr) - kSwitchArenaMin) >= kSwitchArenaSafe, 0)
#else
#define PAL_CHECK_OOB(addr, sz) __builtin_expect(((addr) - m_arena_min) > (m_arena_span - (sz)), 0)
#endif

    PAL_ALWAYS_INLINE uint8_t read8(uint32_t guest_addr) const {
        if (PAL_CHECK_OOB(guest_addr, 1u)) return 0;
        return m_base_addr[guest_addr];
    }

    PAL_ALWAYS_INLINE uint16_t read16(uint32_t guest_addr) const {
        if (PAL_CHECK_OOB(guest_addr, 2u)) return 0;
        uint16_t val;
        std::memcpy(&val, m_base_addr + guest_addr, 2);
        return val;
    }

    PAL_ALWAYS_INLINE uint32_t read32(uint32_t guest_addr) const {
        if (PAL_CHECK_OOB(guest_addr, 4u)) return 0;
        uint32_t val;
        std::memcpy(&val, m_base_addr + guest_addr, 4);
        return val;
    }

    PAL_ALWAYS_INLINE uint64_t read64(uint32_t guest_addr) const {
        if (PAL_CHECK_OOB(guest_addr, 8u)) return 0;
        uint64_t val;
        std::memcpy(&val, m_base_addr + guest_addr, 8);
        return val;
    }

    PAL_ALWAYS_INLINE void write8(uint32_t guest_addr, uint8_t val) {
        if (PAL_CHECK_OOB(guest_addr, 1u)) return;
        m_base_addr[guest_addr] = val;
    }

    PAL_ALWAYS_INLINE void write16(uint32_t guest_addr, uint16_t val) {
        if (PAL_CHECK_OOB(guest_addr, 2u)) return;
        std::memcpy(m_base_addr + guest_addr, &val, 2);
    }

    PAL_ALWAYS_INLINE void write32(uint32_t guest_addr, uint32_t val) {
        if (PAL_CHECK_OOB(guest_addr, 4u)) return;
        std::memcpy(m_base_addr + guest_addr, &val, 4);
    }

    PAL_ALWAYS_INLINE void write64(uint32_t guest_addr, uint64_t val) {
        if (PAL_CHECK_OOB(guest_addr, 8u)) return;
        std::memcpy(m_base_addr + guest_addr, &val, 8);
    }
#undef PAL_CHECK_OOB

    inline void write_bytes(uint32_t guest_addr, const void* src, size_t size) {
        if (size == 0 || is_invalid_range(guest_addr, size)) return;
        std::memcpy(m_base_addr + guest_addr, src, size);
    }

    inline void read_bytes(uint32_t guest_addr, void* dst, size_t size) const {
        if (size == 0) return;
        if (is_invalid_range(guest_addr, size)) {
            std::memset(dst, 0, size);
            return;
        }
        std::memcpy(dst, m_base_addr + guest_addr, size);
    }
};
