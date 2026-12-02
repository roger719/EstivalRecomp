#include "pal/pal_memory.h"
#include <signal.h>
#include <cstdlib>
#include <cstring>

static uint8_t* g_arena_base = nullptr;

static void segfault_handler(int sig, siginfo_t* info, void* context) {
    (void)sig;
    (void)context;
    void* host_addr = info ? info->si_addr : nullptr;
    uintptr_t guest_addr = (g_arena_base && host_addr) ? (uintptr_t)host_addr - (uintptr_t)g_arena_base : 0;
    if (g_arena_base && (uint8_t*)host_addr >= g_arena_base + 0x10000u && (uint8_t*)host_addr < g_arena_base + 0xF0000000u) {
        uintptr_t page_base = guest_addr & ~static_cast<uintptr_t>(0xFFFFu);
        if (mprotect(g_arena_base + page_base, 0x10000, PROT_READ | PROT_WRITE) == 0) {
            return;
        }
    }
    const char msg[] = "[FATAL SIGSEGV] Unmapped memory access outside valid guest arena.\n";
    ssize_t unused = write(STDERR_FILENO, msg, sizeof(msg) - 1);
    (void)unused;
    _exit(139);
}

PALMemory::PALMemory() : m_base_addr(nullptr), m_arena_size(0) {}

PALMemory::~PALMemory() {
    if (m_base_addr) {
#if !defined(__SWITCH__)
        munmap(m_base_addr, m_arena_size);
#endif
        m_base_addr = nullptr;
    }
}

bool PALMemory::reserve_arena(size_t size_bytes) {
    m_arena_size = size_bytes;

#if defined(__SWITCH__)
    VirtmemReservation* res = virtmemAddReservation(size_bytes);
    if (!res) return false;
    m_base_addr = static_cast<uint8_t*>(virtmemGetAddr(res));
    std::cout << "[PALMemory] Arène 4 Go réservée virtuellement sur Switch à " << (void*)m_base_addr << "\n";
    g_arena_base = m_base_addr;
    return m_base_addr != nullptr;
#else
    // Réservation PROT_NONE + MAP_NORESERVE sous Linux
    void* addr = mmap(nullptr, size_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (addr == MAP_FAILED) {
        m_base_addr = nullptr;
        return false;
    }
    m_base_addr = static_cast<uint8_t*>(addr);
    g_arena_base = m_base_addr;
    std::cout << "[PALMemory] Arène 4 Go réservée (PROT_NONE) sous Linux à " << addr << "\n";

    struct sigaction sa;
    std::memset(&sa, 0, sizeof(sa));
    sa.sa_flags = SA_SIGINFO;
    sa.sa_sigaction = segfault_handler;
    sigaction(SIGSEGV, &sa, nullptr);

    return true;
#endif
}

bool PALMemory::commit(uint32_t guest_addr, size_t size, MemoryProt prot) {
    if (!m_base_addr) return false;

    std::lock_guard<std::mutex> lock(m_mutex);

    // Page alignment (4096 bytes)
    size_t page_mask = 0xFFF;
    uint32_t aligned_start = guest_addr & ~0xFFFu;
    size_t aligned_size = ((static_cast<size_t>(guest_addr) + size + page_mask) & ~page_mask) - aligned_start;

#if defined(__SWITCH__)
    // Switch physical page commitment (svcMapPhysicalMemory / virtmem)
    // Pour simulation devkitA64 / libnx
    return true;
#else
    int posix_prot = 0;
    if (int(prot) & int(MemoryProt::Read)) posix_prot |= PROT_READ;
    if (int(prot) & int(MemoryProt::Write)) posix_prot |= PROT_WRITE;
    if (int(prot) & int(MemoryProt::Exec)) posix_prot |= PROT_EXEC;

    if (mprotect(m_base_addr + aligned_start, aligned_size, posix_prot) != 0) {
        std::cerr << "[-] mprotect commit failed pour 0x" << std::hex << aligned_start << " size 0x" << aligned_size << std::dec << "\n";
        return false;
    }

    m_committed_regions[aligned_start] = CommittedRegion{ aligned_start, aligned_size, prot };
    return true;
#endif
}

bool PALMemory::uncommit(uint32_t guest_addr, size_t size) {
    if (!m_base_addr) return false;

    std::lock_guard<std::mutex> lock(m_mutex);

    uint64_t page_mask = 0xFFFULL;
    uint64_t aligned_start = static_cast<uint64_t>(guest_addr) & ~page_mask;
    uint64_t aligned_end = (static_cast<uint64_t>(guest_addr) + size + page_mask) & ~page_mask;
    if (aligned_end <= aligned_start || aligned_end > m_arena_size) return false;
    size_t aligned_size = static_cast<size_t>(aligned_end - aligned_start);

#if !defined(__SWITCH__)
    if (mprotect(m_base_addr + aligned_start, aligned_size, PROT_NONE) != 0) {
        return false;
    }
    m_committed_regions.erase(static_cast<uint32_t>(aligned_start));
#endif
    return true;
}
