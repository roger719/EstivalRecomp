#include "pal/pal_memory.h"
#include <cstdlib>
#include <cstring>
#if defined(__SWITCH__)
#include <malloc.h>
#else
#include <signal.h>
#endif

static uint8_t* g_arena_base = nullptr;
static std::string g_pal_last_error;
#if defined(__SWITCH__)
static void* g_switch_heap_arena = nullptr;
#endif

const char* pal_memory_last_error() {
    return g_pal_last_error.c_str();
}

#if !defined(__SWITCH__)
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
#endif

PALMemory::PALMemory() : m_base_addr(nullptr), m_arena_min(0xFFFFFFFFu), m_arena_span(8u), m_arena_size(0) {
}

PALMemory::~PALMemory() {
    if (m_base_addr) {
#if defined(__SWITCH__)
        if (g_switch_heap_arena) {
            std::free(g_switch_heap_arena);
            g_switch_heap_arena = nullptr;
        }
#else
        munmap(m_base_addr, m_arena_size);
#endif
        m_base_addr = nullptr;
    }
}

bool PALMemory::reserve_arena(size_t size_bytes) {
    m_arena_size = size_bytes;

#if defined(__SWITCH__)
    g_pal_last_error.clear();
    g_switch_heap_arena = nullptr;
    u64 total_mem = 0, used_mem = 0;
    svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);

    constexpr uint32_t kCompactBase = 0x74000000u;
    constexpr size_t   kCompactSize = 0x38000000ULL; // 896 MB: [0x74000000 .. 0xAC000000)

    // Direct-mapped contiguous 896 MB arena in Switch Full RAM HeapRegion (~3.2 GB available).
    // 100% pre-committed and RW from frame 0: eliminates per-load/store bitmap checks (cuts NRO size
    // in half for Cortex-A57 48 KB L1-I cache) and eliminates StackRegion ASLR fragmentation failures!
    if (total_mem < kCompactSize + (256ULL << 20)) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "Mode Full RAM requis (Title Override: maintenez R sur un jeu). TotalRAM=%lluMB",
                      (unsigned long long)(total_mem >> 20));
        g_pal_last_error = buf;
        std::cerr << "[-] [PALMemory] " << g_pal_last_error << "\n";
        return false;
    }

    void* heap_buf = memalign(0x10000, kCompactSize);
    if (!heap_buf) {
        char buf[256];
        std::snprintf(buf, sizeof(buf),
                      "memalign(896MB) failed (TotalRAM=%lluMB, UsedRAM=%lluMB)",
                      (unsigned long long)(total_mem >> 20),
                      (unsigned long long)(used_mem >> 20));
        g_pal_last_error = buf;
        std::cerr << "[-] [PALMemory] " << g_pal_last_error << "\n";
        return false;
    }

    std::memset(heap_buf, 0, kCompactSize);
    g_switch_heap_arena = heap_buf;
    m_arena_min = kCompactBase;
    m_arena_max = static_cast<uint64_t>(kCompactBase) + kCompactSize;
    m_arena_span = static_cast<uint32_t>(kCompactSize);
    m_base_addr = static_cast<uint8_t*>(heap_buf) - static_cast<uint64_t>(kCompactBase);
    g_arena_base = m_base_addr;
    std::cout << "[PALMemory] Switch direct-mapped 896MB HeapRegion arena @ " << heap_buf
              << " (guest window=[0x" << std::hex << m_arena_min << "..0x" << m_arena_max
              << "), TotalRAM=" << std::dec << (total_mem >> 20) << "MB)\n";
    return true;
#else
    // Réservation PROT_NONE + MAP_NORESERVE sous Linux
    void* addr = mmap(nullptr, size_bytes, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    if (addr == MAP_FAILED) {
        m_base_addr = nullptr;
        return false;
    }
    m_base_addr = static_cast<uint8_t*>(addr);
    m_arena_min = 0x1000u;
    m_arena_max = size_bytes;
    m_arena_span = static_cast<uint32_t>(std::min<uint64_t>(size_bytes - m_arena_min, 0xFFFFF000ULL));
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
    if (!m_base_addr || size == 0) return false;
    if (guest_addr < m_arena_min || static_cast<uint64_t>(guest_addr) + size > m_arena_max) {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_mutex);

#if defined(__SWITCH__)
    // Entire 896 MB Switch HeapRegion arena is already pre-committed & RW from reserve_arena().
    uint32_t aligned_start = guest_addr & ~0xFFFu;
    size_t aligned_size = ((static_cast<size_t>(guest_addr) + size + 0xFFFULL) & ~0xFFFULL) - aligned_start;
    m_committed_regions[aligned_start] = CommittedRegion{ aligned_start, aligned_size, prot };
    return true;
#else
    // Page alignment (4096 bytes)
    size_t page_mask = 0xFFF;
    uint32_t aligned_start = guest_addr & ~0xFFFu;
    size_t aligned_size = ((static_cast<size_t>(guest_addr) + size + page_mask) & ~page_mask) - aligned_start;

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
    if (aligned_end <= aligned_start || aligned_end > m_arena_max) return false;
    size_t aligned_size = static_cast<size_t>(aligned_end - aligned_start);

#if !defined(__SWITCH__)
    if (mprotect(m_base_addr + aligned_start, aligned_size, PROT_NONE) != 0) {
        return false;
    }
    m_committed_regions.erase(static_cast<uint32_t>(aligned_start));
#else
    (void)aligned_size;
#endif
    return true;
}
