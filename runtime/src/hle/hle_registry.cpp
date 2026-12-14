#include "hle/hle_registry.h"
#include "hle/mod_manager.h"
#include "gpu/gpu_renderer.h"
#include "stub_map.h"
#include "recomp.h"
#include "recomp_decls.h"
#include <iostream>
#include <iomanip>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <set>
#include <map>
#include <unordered_map>
#include <deque>
#include <filesystem>
#include <algorithm>
#include <thread>
#include <mutex>
#include <condition_variable>
#include <chrono>
#include <memory>
#include <fstream>
#include <random>
#include <cmath>
#include <atomic>
#if defined(__SWITCH__)
#include <pthread.h>
#endif

static void spawn_detached_thread(std::function<void()> fn, size_t stack_bytes = 1024 * 1024) {
#if defined(__SWITCH__)
    auto* heap_fn = new std::function<void()>(std::move(fn));
    pthread_t th{};
    pthread_attr_t attr{};
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack_bytes);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    int rc = pthread_create(&th, &attr, [](void* arg) -> void* {
        auto* f = static_cast<std::function<void()>*>(arg);
        (*f)();
        delete f;
        return nullptr;
    }, heap_fn);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        delete heap_fn;
        std::cerr << "[-] [Switch] pthread_create failed rc=" << rc << "\n";
    }
#else
    (void)stack_bytes;
    std::thread(std::move(fn)).detach();
#endif
}

extern "C" {
#include <libavcodec/avcodec.h>
#include <libswscale/swscale.h>
#include <libavutil/imgutils.h>
}

static std::atomic<bool> g_np_thread_started{false};
static std::atomic<int> g_post_save_trace{0};

struct EventFlagState {
    uint32_t uid;
    std::string name;
    uint32_t current_pattern;
    uint32_t init_pattern;
    int attr;
    std::mutex mtx;
    std::condition_variable cv;
};

struct VirtualClock {
    std::chrono::steady_clock::time_point start_time;

    VirtualClock() {
        start_time = std::chrono::steady_clock::now();
    }

    uint64_t get() const {
        auto now = std::chrono::steady_clock::now();
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - start_time).count()
        );
    }
};
static VirtualClock g_vclock;

static std::unordered_map<uint32_t, std::shared_ptr<EventFlagState>> g_event_flags;
static std::mutex g_event_flags_mtx;

// Synchronize OS_Thread [CpuFunc] and OS_Thread [GpuFunc]:
// On PS Vita, GpuFunc only records GXM commands (~1ms) so CpuFunc can compute frame N+1 in parallel.
// On PC, GpuFunc executes synchronous OpenGL draws (~6-15ms) while -Og CpuFunc finishes in ~2ms,
// which caused CpuFunc to overwrite character/camera/bone matrices mid-frame (stutters + 1-frame-lagged outline).
// Deferring CpuFunc's wake (bit 0x2) until GpuFunc finishes frame N and signals bit 0x10 keeps
// frame N completely coherent AND gives CpuFunc a jitter-free delta-time (0x81b609f0)!
static std::atomic<uint32_t> g_cpu_thread_uid{0};
static std::atomic<uint32_t> g_gpu_thread_uid{0};
static std::mutex g_deferred_wake_mtx;
static std::shared_ptr<EventFlagState> g_deferred_wake_ef;
static uint32_t g_deferred_wake_pat = 0;

static void flush_deferred_cpu_wake() {
    std::shared_ptr<EventFlagState> ef;
    uint32_t pat = 0;
    {
        std::lock_guard<std::mutex> lk(g_deferred_wake_mtx);
        if (!g_deferred_wake_ef) return;
        ef = std::move(g_deferred_wake_ef);
        pat = g_deferred_wake_pat;
        g_deferred_wake_pat = 0;
    }
    if (ef && pat != 0) {
        {
            std::lock_guard<std::mutex> lk(ef->mtx);
            ef->current_pattern |= pat;
        }
        ef->cv.notify_all();
    }
}
static std::mutex g_hle_alloc_mtx;
static std::mutex g_vfs_mtx;
static std::mutex g_threads_mtx;
static std::condition_variable g_threads_cv;

struct MemBlock {
    uint32_t va;
    size_t size;
    uint32_t type;
    std::string name;
};

struct SceMspaceArena {
    uint32_t handle;
    uint32_t base;
    size_t capacity;
    uint32_t cursor;

    std::map<uint32_t, size_t> free_by_addr;
    std::map<size_t, std::set<uint32_t>> free_by_size;
    std::unordered_map<uint32_t, size_t> allocs;

    void add_free_block(uint32_t addr, size_t size) {
        free_by_addr[addr] = size;
        free_by_size[size].insert(addr);
    }

    void remove_free_block(uint32_t addr, size_t size) {
        free_by_addr.erase(addr);
        auto it = free_by_size.find(size);
        if (it != free_by_size.end()) {
            it->second.erase(addr);
            if (it->second.empty()) free_by_size.erase(it);
        }
    }

    uint32_t alloc(size_t size, size_t align) {
        if (align < 16) align = 16;
        size_t aligned_size = (size + 15) & ~15ULL;
        if (aligned_size == 0) aligned_size = 16;

        auto it = free_by_size.lower_bound(aligned_size);
        while (it != free_by_size.end()) {
            auto& addrs = it->second;
            for (uint32_t b_start : addrs) {
                size_t b_size = it->first;
                uint32_t b_end = b_start + static_cast<uint32_t>(b_size);
                uint32_t a_start = (b_start + static_cast<uint32_t>(align) - 1) & ~(static_cast<uint32_t>(align) - 1);

                if (a_start >= b_start && a_start + aligned_size <= b_end) {
                    remove_free_block(b_start, b_size);
                    if (a_start > b_start) {
                        add_free_block(b_start, a_start - b_start);
                    }
                    uint32_t a_end = a_start + static_cast<uint32_t>(aligned_size);
                    if (a_end < b_end) {
                        add_free_block(a_end, b_end - a_end);
                    }
                    allocs[a_start] = aligned_size;
                    return a_start;
                }
            }
            ++it;
        }

        uint32_t cur = (cursor + static_cast<uint32_t>(align) - 1) & ~(static_cast<uint32_t>(align) - 1);
        if (static_cast<uint64_t>(cur) + aligned_size <= static_cast<uint64_t>(base) + capacity) {
            cursor = cur + static_cast<uint32_t>(aligned_size);
            allocs[cur] = aligned_size;
            return cur;
        }
        return 0;
    }

    void free(uint32_t ptr) {
        auto it = allocs.find(ptr);
        if (it == allocs.end()) return;
        size_t sz = it->second;
        allocs.erase(it);

        uint32_t f_start = ptr;
        size_t f_size = sz;

        auto next = free_by_addr.upper_bound(f_start);
        if (next != free_by_addr.end() && f_start + f_size == next->first) {
            f_size += next->second;
            uint32_t n_start = next->first;
            size_t n_size = next->second;
            next = free_by_addr.erase(next);
            auto sit = free_by_size.find(n_size);
            if (sit != free_by_size.end()) {
                sit->second.erase(n_start);
                if (sit->second.empty()) free_by_size.erase(sit);
            }
        }

        if (next != free_by_addr.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second == f_start) {
                f_start = prev->first;
                f_size += prev->second;
                uint32_t p_start = prev->first;
                size_t p_size = prev->second;
                free_by_addr.erase(prev);
                auto sit = free_by_size.find(p_size);
                if (sit != free_by_size.end()) {
                    sit->second.erase(p_start);
                    if (sit->second.empty()) free_by_size.erase(sit);
                }
            }
        }

        add_free_block(f_start, f_size);
    }
};

struct GuestThread {
    uint32_t uid;
    std::string name;
    uint32_t entry_va;
    int priority;
    size_t stack_size;
    bool started;
    bool finished;
    uint32_t stack_va;
};

extern uint32_t gpu_poll_touch_points(uint8_t ids[8], int16_t xs[8], int16_t ys[8]);

struct FreeMemBlock {
    uint32_t va;
    size_t size;
    uint32_t type;
};
static std::vector<FreeMemBlock> g_free_mem_blocks;

static std::unordered_map<uint32_t, MemBlock> g_mem_blocks;
static std::unordered_map<uint32_t, SceMspaceArena> g_mspace_arenas;
static std::unordered_map<uint32_t, GuestThread> g_guest_threads;
static uint32_t g_next_thread_uid = 0x1001;
static std::unordered_map<int, FILE*> g_open_files;
static int g_next_fd = 0x2001;

static uint32_t g_next_uid = 0x1001;
static uint32_t g_next_alloc_va = 0x82200000;
#if defined(__SWITCH__)
static uint32_t g_next_cdram_va = 0x74000000; // Fits inside 896 MB ASLR-safe Switch window [0x74000000..0xAC000000)
#else
static uint32_t g_next_cdram_va = 0x60000000;
#endif

inline uint32_t float_to_u32(float f) {
    uint32_t u;
    std::memcpy(&u, &f, 4);
    return u;
}
inline float u32_to_float(uint32_t u) {
    float f;
    std::memcpy(&f, &u, 4);
    return f;
}
#if defined(__SWITCH__)
static uint32_t g_heap_ptr = 0xA0000000; // Fits inside 896 MB ASLR-safe Switch window [0x74000000..0xAC000000)
#else
static uint32_t g_heap_ptr = 0xB0000000;
#endif
static uint32_t g_gxm_heap_va = 0x88500000;
static std::mutex g_alloc_mtx;

inline std::string read_guest_string(PALMemory& mem, uint32_t guest_addr, size_t max_len = 256) {
    if (guest_addr == 0) return "";
    const uint8_t* ptr = mem.get_base() + guest_addr;
    std::string s;
    for (size_t i = 0; i < max_len; ++i) {
        char c = static_cast<char>(ptr[i]);
        if (c == '\0') break;
        s.push_back(c);
    }
    return s;
}

inline std::string resolve_vfs_path(const std::string& vita_path) {
    std::string path = vita_path;
    if (path.rfind("app0:/", 0) == 0) {
        path = path.substr(6);
    } else if (path.rfind("app0:", 0) == 0) {
        path = path.substr(5);
    } else if (path.rfind("savedata0:/", 0) == 0) {
        std::error_code ec;
        std::filesystem::create_directories("savedata", ec);
        return "savedata/" + path.substr(11);
    } else if (path.rfind("savedata0:", 0) == 0) {
        std::error_code ec;
        std::filesystem::create_directories("savedata", ec);
        return "savedata/" + path.substr(10);
    } else if (path.rfind("addcont0:/", 0) == 0 || path.rfind("addcont0:", 0) == 0) {
        std::string sub = (path.rfind("addcont0:/", 0) == 0) ? path.substr(10) : path.substr(9);
        std::error_code ec;
        std::string p1 = "game_data/addcont/" + sub;
        if (std::filesystem::exists(p1, ec)) return p1;
        std::string p2 = "game_data/Senran Kagura - Estival Versus (USA)/addcont/PCSE00787/" + sub;
        if (std::filesystem::exists(p2, ec)) return p2;
        return p1;
    }
    // Check enabled rePatch / mods/ overrides first (transparent Vita rePatch VFS layer)
    std::string mod_path = ModManager::instance().resolve_override(path);
    if (!mod_path.empty()) {
        return mod_path;
    }
    // Map to game_data/decrypted/
    return "game_data/decrypted/" + path;
}

HLERegistry& HLERegistry::instance() {
    static HLERegistry inst;
    return inst;
}

HLERegistry::HLERegistry() {
    auto stub_map = get_stub_map();
    for (const auto& [stub_va, info] : stub_map) {
        uint32_t nid = info.first;
        std::string full_name = info.second;
        size_t sep = full_name.find(" :: ");
        std::string lib = "UnknownLib";
        std::string name = full_name;
        if (sep != std::string::npos) {
            lib = full_name.substr(0, sep);
            name = full_name.substr(sep + 4);
        }
        m_info[nid] = HleInfo{nid, lib, name};
    }

    // Active HLE Handlers
    register_handler(0xBFE02B3A, "SceLibc", "__cxa_set_dso_handle_main", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0x81400000;
    });

    register_handler(0x54F87EAC, "SceLibc", "_sceLdTlsRegisterModuleInfo", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x20FE0FFF, "SceLibc", "abort", [](CPUContext* ctx, PALMemory& mem) {
        std::cerr << "[-] HLE abort() called by guest binary!\n";
        std::abort();
    });

    register_handler(0x5DFB9CA0, "SceAppUtil", "sceAppUtilSystemParamGetInt", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t val_ptr = ctx->r[1];
        if (val_ptr != 0) {
            mem.write32(val_ptr, 1);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x632980D7, "SceLibKernel", "sceClibMemset", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] != 0) {
            std::memset(mem.get_base() + ctx->r[0], ctx->r[1] & 0xFF, ctx->r[2]);
        }
    });
    register_handler(0x4D0C54B2, "SceLibKernel", "sceClibMemcpy", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] != 0 && ctx->r[1] != 0) {
            std::memcpy(mem.get_base() + ctx->r[0], mem.get_base() + ctx->r[1], ctx->r[2]);
        }
    });
    register_handler(0x4373B548, "SceLibKernel", "__sce_aeabi_idiv0", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xFB235848, "SceLibKernel", "__sce_aeabi_ldiv0", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
        ctx->r[1] = 0;
    });

    register_handler(0x79A0160A, "SceSysmodule", "sceSysmoduleLoadModule", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x31D87805, "SceSysmodule", "sceSysmoduleUnloadModule", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x53099B7A, "SceSysmodule", "sceSysmoduleIsLoaded", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 1;
    });

    auto gxm_alloc = [&](size_t size, PALMemory& mem) -> uint32_t {
        std::lock_guard<std::mutex> lk(g_alloc_mtx);
        g_gxm_heap_va = (g_gxm_heap_va + 15) & ~15u;
        size_t aligned_size = (size + 15) & ~15ULL;
        if (aligned_size == 0) aligned_size = 16;
        uint32_t ptr = g_gxm_heap_va;
        g_gxm_heap_va += aligned_size;
        mem.commit(ptr, aligned_size);
        return ptr;
    };

    static std::unordered_map<uint32_t, size_t> g_alloc_sizes;
    static std::map<size_t, std::vector<uint32_t>> g_free_blocks;

    auto guest_alloc = [](size_t size, size_t alignment, PALMemory& mem) -> uint32_t {
        if (size > 0x10000000) {
            std::cerr << "[WARN] guest_alloc huge size=0x" << std::hex << size << " from " << HLETracker::last_hle_name() << std::dec << "\n";
            return 0;
        }
        if (alignment < 16) alignment = 16;
        size_t aligned_size = (size + 4095) & ~4095ULL;
        if (aligned_size < 0x1000) aligned_size = 0x1000;
        std::lock_guard<std::mutex> lk(g_alloc_mtx);
        auto it = g_free_blocks.lower_bound(aligned_size);
        while (it != g_free_blocks.end() && it->first <= aligned_size * 2) {
            auto& vec = it->second;
            for (size_t i = 0; i < vec.size(); ++i) {
                if ((vec[i] & (alignment - 1)) == 0) {
                    uint32_t reused = vec[i];
                    vec.erase(vec.begin() + i);
                    if (vec.empty()) g_free_blocks.erase(it);
                    return reused;
                }
            }
            ++it;
        }
        g_heap_ptr = (g_heap_ptr + alignment - 1) & ~(alignment - 1);
        uint32_t ptr = g_heap_ptr;
        g_heap_ptr += aligned_size;
        mem.commit(ptr, aligned_size);
        g_alloc_sizes[ptr] = aligned_size;
        return ptr;
    };

    auto guest_free = [](uint32_t ptr) {
        if (ptr < 0x10000) return;
        std::lock_guard<std::mutex> lk(g_alloc_mtx);
        auto it = g_alloc_sizes.find(ptr);
        if (it != g_alloc_sizes.end()) {
            g_free_blocks[it->second].push_back(ptr);
        }
    };

    register_handler(0xDAFFE671, "SceAppUtil", "sceAppUtilInit", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t app_util_struct = gxm_alloc(0x1000, mem);
        std::vector<uint8_t> zero(0x1000, 0);
        mem.write_bytes(app_util_struct, zero.data(), zero.size());
        mem.write32(0x81b60b84, app_util_struct);
        mem.write_bytes(app_util_struct + 8, "app0:\x00", 6);
        ctx->r[0] = 0;
    });
    register_handler(0xEE0DBED9, "SceAppUtil", "sceAppUtilReceiveAppEvent", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ev_ptr = ctx->r[0];
        if (ev_ptr >= 0x10000) mem.write32(ev_ptr, 0);
        std::this_thread::yield();
        ctx->r[0] = 0x80100603; // No pending app event
    });
    register_handler(0xB220B00B, "SceAppUtil", "sceAppUtilShutdown", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x6E6AA267, "SceAppUtil", "sceAppUtilSystemParamGetString", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t buf_ptr = ctx->r[1];
        uint32_t buf_size = ctx->r[2];
        if (buf_ptr >= 0x10000 && buf_size > 0) {
            const char* name = "Player";
            size_t len = std::min<size_t>(std::strlen(name) + 1, buf_size);
            mem.write_bytes(buf_ptr, name, len);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xE61453B0, "SceAppUtil", "sceAppUtilSaveDataMount", [](CPUContext* ctx, PALMemory&) {
        std::error_code ec;
        std::filesystem::create_directories("savedata", ec);
        ctx->r[0] = 0;
    });
    register_handler(0xEB720402, "SceAppUtil", "sceAppUtilSaveDataUmount", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x7E8FE96A, "SceAppUtil", "sceAppUtilSaveDataSlotCreate", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t slot_id = ctx->r[0];
        uint32_t param_ptr = ctx->r[1];
        std::string dir = "savedata/slot_" + std::to_string(slot_id);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::vector<uint8_t> buf(0x34C, 0);
        if (param_ptr >= 0x10000 && !mem.is_invalid_range(param_ptr, buf.size())) {
            std::memcpy(buf.data(), mem.get_base() + param_ptr, buf.size());
        }
        std::ofstream f(dir + "/param.bin", std::ios::binary | std::ios::trunc);
        if (f) f.write(reinterpret_cast<const char*>(buf.data()), buf.size());
        ctx->r[0] = 0;
    });
    register_handler(0x266A7646, "SceAppUtil", "sceAppUtilSaveDataSlotDelete", [](CPUContext* ctx, PALMemory&) {
        uint32_t slot_id = ctx->r[0];
        std::error_code ec;
        std::filesystem::remove_all("savedata/slot_" + std::to_string(slot_id), ec);
        ctx->r[0] = 0;
    });
    auto savedata_slot_file = [](uint32_t slot_id) -> std::filesystem::path {
        std::error_code ec;
        std::filesystem::path pfile = "savedata/slot_" + std::to_string(slot_id) + "/param.bin";
        if (std::filesystem::exists(pfile, ec)) return pfile;
        char buf[64];
        std::snprintf(buf, sizeof(buf), "savedata/savedata%03u.dat", slot_id);
        if (std::filesystem::exists(buf, ec)) return buf;
        std::snprintf(buf, sizeof(buf), "savedata/sysdata%03u.dat", slot_id);
        if (std::filesystem::exists(buf, ec)) return buf;
        return {};
    };
    auto savedata_slot_exists = [savedata_slot_file](uint32_t slot_id) -> bool {
        return !savedata_slot_file(slot_id).empty();
    };
    auto savedata_slot_mtime = [savedata_slot_file](uint32_t slot_id) -> std::time_t {
        std::error_code ec;
        std::time_t best = 0;
        auto check_p = [&](const std::filesystem::path& p) {
            if (p.empty() || !std::filesystem::exists(p, ec)) return;
            auto ftime = std::filesystem::last_write_time(p, ec);
            if (!ec) {
                auto sctp = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                    ftime - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
                std::time_t t = std::chrono::system_clock::to_time_t(sctp);
                if (t > best) best = t;
            }
        };
        check_p("savedata/slot_" + std::to_string(slot_id) + "/param.bin");
        char buf[64];
        std::snprintf(buf, sizeof(buf), "savedata/savedata%03u.dat", slot_id);
        check_p(buf);
        std::snprintf(buf, sizeof(buf), "savedata/sysdata%03u.dat", slot_id);
        check_p(buf);
        return best;
    };
    auto savedata_slot_load_param = [savedata_slot_file, savedata_slot_mtime](uint32_t slot_id, std::vector<uint8_t>& out_buf) -> bool {
        if (savedata_slot_file(slot_id).empty()) return false;
        out_buf.assign(0x34C, 0);
        std::string pfile = "savedata/slot_" + std::to_string(slot_id) + "/param.bin";
        std::ifstream f(pfile, std::ios::binary);
        if (f) {
            f.read(reinterpret_cast<char*>(out_buf.data()), out_buf.size());
        }
        // Status = 0 (SCE_APPUTIL_SAVEDATA_SLOT_STATUS_AVAILABLE)
        uint32_t status = 0;
        std::memcpy(out_buf.data() + 0x000, &status, 4);
        // Ensure valid sizeKB (+0x308) if 0
        uint32_t size_kb = 0;
        std::memcpy(&size_kb, out_buf.data() + 0x308, 4);
        if (size_kb == 0) {
            std::error_code ec;
            uint64_t total_b = 0;
            char buf[64];
            std::snprintf(buf, sizeof(buf), "savedata/savedata%03u.dat", slot_id);
            if (std::filesystem::exists(buf, ec)) total_b += std::filesystem::file_size(buf, ec);
            std::snprintf(buf, sizeof(buf), "savedata/sysdata%03u.dat", slot_id);
            if (std::filesystem::exists(buf, ec)) total_b += std::filesystem::file_size(buf, ec);
            size_kb = std::max<uint32_t>(32u, static_cast<uint32_t>((total_b + 1023) / 1024));
            std::memcpy(out_buf.data() + 0x308, &size_kb, 4);
        }
        // Ensure valid modifiedTime (+0x30C: SceDateTime = 16 bytes) if year == 0
        uint16_t year = 0;
        std::memcpy(&year, out_buf.data() + 0x30C, 2);
        if (year == 0) {
            std::time_t mt = savedata_slot_mtime(slot_id);
            if (mt == 0) mt = std::time(nullptr);
            std::tm ltm{};
            localtime_r(&mt, &ltm);
            uint16_t dt[6] = {
                static_cast<uint16_t>(ltm.tm_year + 1900),
                static_cast<uint16_t>(ltm.tm_mon + 1),
                static_cast<uint16_t>(ltm.tm_mday),
                static_cast<uint16_t>(ltm.tm_hour),
                static_cast<uint16_t>(ltm.tm_min),
                static_cast<uint16_t>(ltm.tm_sec)
            };
            uint32_t usec = 0;
            std::memcpy(out_buf.data() + 0x30C, dt, 12);
            std::memcpy(out_buf.data() + 0x318, &usec, 4);
        }
        return true;
    };

    register_handler(0x93F0D89F, "SceAppUtil", "sceAppUtilSaveDataSlotGetParam", [savedata_slot_load_param](CPUContext* ctx, PALMemory& mem) {
        uint32_t slot_id = ctx->r[0];
        uint32_t param_ptr = ctx->r[1];
        std::vector<uint8_t> buf;
        if (savedata_slot_load_param(slot_id, buf)) {
            if (param_ptr >= 0x10000 && !mem.is_invalid_range(param_ptr, buf.size())) {
                mem.write_bytes(param_ptr, buf.data(), buf.size());
            }
            std::cout << "[SceAppUtil] SlotGetParam slot=" << slot_id << " -> FOUND\n";
            ctx->r[0] = 0;
        } else {
            if (param_ptr >= 0x10000 && !mem.is_invalid_range(param_ptr, 0x34C)) {
                std::vector<uint8_t> z(0x34C, 0);
                mem.write_bytes(param_ptr, z.data(), z.size());
            }
            std::cout << "[SceAppUtil] SlotGetParam slot=" << slot_id << " -> NOT_FOUND\n";
            ctx->r[0] = 0x80100641; // SCE_APPUTIL_ERROR_SAVEDATA_SLOT_NOT_FOUND
        }
    });
    register_handler(0x98630136, "SceAppUtil", "sceAppUtilSaveDataSlotSetParam", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t slot_id = ctx->r[0];
        uint32_t param_ptr = ctx->r[1];
        std::string dir = "savedata/slot_" + std::to_string(slot_id);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        std::vector<uint8_t> buf(0x34C, 0);
        if (param_ptr >= 0x10000 && !mem.is_invalid_range(param_ptr, buf.size())) {
            std::memcpy(buf.data(), mem.get_base() + param_ptr, buf.size());
        }
        std::ofstream f(dir + "/param.bin", std::ios::binary | std::ios::trunc);
        if (f) f.write(reinterpret_cast<const char*>(buf.data()), buf.size());
        ctx->r[0] = 0;
    });
    register_handler(0xE6057A85, "SceAppUtil", "sceAppUtilSaveDataSlotSearch", [savedata_slot_exists, savedata_slot_load_param, savedata_slot_mtime](CPUContext* ctx, PALMemory& mem) {
        // Vita ABI: sceAppUtilSaveDataSlotSearch(workBuf=r0, cond=r1, result=r2, mountPoint=r3)
        uint32_t work_ptr = ctx->r[0];
        uint32_t cond_ptr = ctx->r[1];
        uint32_t res_ptr  = ctx->r[2];
        if (work_ptr < 0x10000 || cond_ptr < 0x10000 || res_ptr < 0x10000 ||
            mem.is_invalid_range(work_ptr, 0x08) || mem.is_invalid_range(cond_ptr, 0x14) || mem.is_invalid_range(res_ptr, 0x08)) {
            ctx->r[0] = 0;
            return;
        }
        uint32_t work_buf_va = mem.read32(work_ptr + 0x00);
        uint32_t work_buf_sz = mem.read32(work_ptr + 0x04);
        uint32_t max_entries = work_buf_sz / 16u;

        uint32_t type  = mem.read32(cond_ptr + 0x00); // 0=ALL, 1=EXIST, 2=EMPTY
        uint32_t from  = mem.read32(cond_ptr + 0x04);
        uint32_t range = mem.read32(cond_ptr + 0x08);
        uint32_t key   = mem.read32(cond_ptr + 0x0C); // 0=SLOT_ID, 1=USER_PARAM, 2=SIZE, 3=MODIFIED_TIME
        uint32_t order = mem.read32(cond_ptr + 0x10); // 0=ASC, 1=DESC
        if (range > 256) range = 256;

        struct SlotHit {
            uint32_t id;
            uint32_t status; // 0=AVAILABLE, 2=EMPTY
            int32_t user_param;
            uint32_t size_kb;
            std::time_t mtime;
        };
        std::vector<SlotHit> hits;
        for (uint32_t i = 0; i < range; ++i) {
            uint32_t sid = from + i;
            bool exists = savedata_slot_exists(sid);
            bool match = (type == 0) || (type == 1 && exists) || (type == 2 && !exists);
            if (!match) continue;
            SlotHit h{sid, exists ? 0u : 2u, 0, 0, 0};
            if (exists) {
                std::vector<uint8_t> pbuf;
                if (savedata_slot_load_param(sid, pbuf)) {
                    std::memcpy(&h.user_param, pbuf.data() + 0x304, 4);
                    std::memcpy(&h.size_kb, pbuf.data() + 0x308, 4);
                }
                h.mtime = savedata_slot_mtime(sid);
            }
            hits.push_back(h);
        }
        std::sort(hits.begin(), hits.end(), [key, order](const SlotHit& a, const SlotHit& b) {
            bool less = false;
            switch (key) {
                case 1: less = (a.user_param < b.user_param); break;
                case 2: less = (a.size_kb < b.size_kb); break;
                case 3: less = (a.mtime < b.mtime); break;
                default: less = (a.id < b.id); break;
            }
            return order == 1 ? !less : less;
        });

        if (max_entries > 0 && hits.size() > max_entries) {
            hits.resize(max_entries);
        }
        mem.write32(res_ptr + 0x00, static_cast<uint32_t>(hits.size()));
        mem.write32(res_ptr + 0x04, work_buf_va);
        std::cout << "[SceAppUtil] SlotSearch type=" << type << " from=" << from << " range=" << range
                  << " -> hits=" << hits.size() << "\n";
        if (work_buf_va >= 0x10000 && !hits.empty() && !mem.is_invalid_range(work_buf_va, hits.size() * 16)) {
            for (size_t i = 0; i < hits.size(); ++i) {
                uint32_t entry = work_buf_va + static_cast<uint32_t>(i * 16);
                mem.write32(entry + 0x00, hits[i].id);
                mem.write32(entry + 0x04, hits[i].status);
                mem.write32(entry + 0x08, static_cast<uint32_t>(hits[i].user_param));
                mem.write32(entry + 0x0C, 0);
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0x607647BA, "SceAppUtil", "sceAppUtilSaveDataDataSave", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t slot_ptr = ctx->r[0];
        uint32_t files_ptr = ctx->r[1];
        uint32_t file_num = ctx->r[2];
        uint32_t req_kb_ptr = (ctx->r[13] >= 0x10000) ? mem.read32(ctx->r[13]) : 0;
        uint32_t slot_id = (slot_ptr >= 0x10000) ? mem.read32(slot_ptr) : 0;
        std::string sdir = "savedata/slot_" + std::to_string(slot_id);
        std::error_code ec_dir;
        std::filesystem::create_directories(sdir, ec_dir);
        if (!std::filesystem::exists(sdir + "/param.bin", ec_dir)) {
            std::vector<uint8_t> z(0x34C, 0);
            std::ofstream pf(sdir + "/param.bin", std::ios::binary);
            if (pf) pf.write(reinterpret_cast<const char*>(z.data()), z.size());
        }
        if (files_ptr >= 0x10000 && file_num > 0 && file_num <= 64) {
            for (uint32_t i = 0; i < file_num; ++i) {
                uint32_t entry = files_ptr + i * 64;
                uint32_t path_va = mem.read32(entry + 0);
                uint32_t buf_va  = mem.read32(entry + 4);
                uint32_t buf_sz  = mem.read32(entry + 8);
                std::string rel = read_guest_string(mem, path_va);
                if (!rel.empty() && buf_va >= 0x10000 && buf_sz > 0 && !mem.is_invalid_range(buf_va, buf_sz)) {
                    std::filesystem::path out_p = std::filesystem::path("savedata") / rel;
                    std::error_code ec;
                    std::filesystem::create_directories(out_p.parent_path(), ec);
                    // IMPORTANT (Switch Horizon OS): Never pass mem.get_base() + buf_va directly to
                    // ofstream::write / fsFileWrite! Horizon IPC temporarily locks the source 4 KB pages
                    // as Read-Only (Perm_R) during the SD card write, causing a Level-3 Write Permission
                    // Fault (ESR=0x9200004f) if another guest thread writes to the same .bss 4 KB page!
                    std::vector<uint8_t> host_buf(buf_sz);
                    std::memcpy(host_buf.data(), mem.get_base() + buf_va, buf_sz);
                    std::ofstream of(out_p, std::ios::binary | std::ios::trunc);
                    if (of) {
                        of.write(reinterpret_cast<const char*>(host_buf.data()), host_buf.size());
                        std::cout << "[SceAppUtil] Saved " << out_p.string() << " (" << buf_sz << " bytes)\n";
                    }
                }
            }
        }
        if (req_kb_ptr >= 0x10000 && !mem.is_invalid_range(req_kb_ptr, 4)) mem.write32(req_kb_ptr, 0);
        g_post_save_trace.store(40, std::memory_order_relaxed);
        ctx->r[0] = 0;
    });
    register_handler(0xD1C6AB8E, "SceAppUtil", "sceAppUtilSaveDataDataRemove", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t files_ptr = ctx->r[1];
        uint32_t file_num = ctx->r[2];
        if (files_ptr >= 0x10000 && file_num > 0 && file_num <= 64) {
            for (uint32_t i = 0; i < file_num; ++i) {
                uint32_t path_va = mem.read32(files_ptr + i * 40);
                std::string rel = read_guest_string(mem, path_va);
                if (!rel.empty()) {
                    std::error_code ec;
                    std::filesystem::remove(std::filesystem::path("savedata") / rel, ec);
                }
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0xC560E716, "SceAppUtil", "sceAppUtilSaveDataGetQuota", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) mem.write32(ctx->r[1], 1024 * 1024);
        if (ctx->r[2] >= 0x10000) mem.write32(ctx->r[2], 0);
        ctx->r[0] = 0;
    });
    register_handler(0x53B2C020, "SceAppUtil", "sceAppUtilAddcontMount", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x1B36AF8C, "SceAppUtil", "sceAppUtilAddcontUmount", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x2DB7BE3B, "SceAppUtil", "sceAppUtilDrmOpen", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x6A140498, "SceAppUtil", "sceAppUtilDrmClose", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x3424D772, "SceAppUtil", "sceAppUtilLoadSafeMemory", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x9D8AC677, "SceAppUtil", "sceAppUtilSaveSafeMemory", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });

static uint32_t g_display_queue_cb = 0;
static uint32_t g_display_queue_cb_size = 0;

    register_handler(0xB0F1E4EC, "SceGxm", "sceGxmInitialize", [](CPUContext* ctx, PALMemory& mem) {
        GPURenderer::instance().init(960, 544);
        uint32_t params_ptr = ctx->r[0];
        if (params_ptr != 0) {
            g_display_queue_cb = mem.read32(params_ptr + 0x08);
            g_display_queue_cb_size = mem.read32(params_ptr + 0x0C);
            std::cout << "[SceGxm] sceGxmInitialize displayQueueCB=0x" << std::hex << g_display_queue_cb
                      << " cbSize=0x" << g_display_queue_cb_size << std::dec << "\n";
        }
        ctx->r[0] = 0;
    });

    register_handler(0xE84CE5B4, "SceGxm", "sceGxmCreateContext", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t context_ptr = ctx->r[1];
        uint32_t ctx_va = gxm_alloc(0x4000, mem);
        std::vector<uint8_t> zero(0x4000, 0);
        mem.write_bytes(ctx_va, zero.data(), zero.size());
        if (context_ptr != 0) {
            mem.write32(context_ptr, ctx_va);
        }
        std::cout << "[SceGxm] CreateContext ptr=0x" << std::hex << context_ptr << " -> ctx_va=0x" << ctx_va << std::dec << "\n";
        ctx->r[0] = 0;
    });

    register_handler(0x207AF96B, "SceGxm", "sceGxmCreateRenderTarget", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t rt_ptr = ctx->r[1];
        uint32_t rt_va = gxm_alloc(0x1000, mem);
        if (rt_ptr != 0) {
            mem.write32(rt_ptr, rt_va);
        }
        ctx->r[0] = 0;
    });

    auto call_guest_function = [&](uint32_t fn_va, CPUContext* ctx, PALMemory& mem, uint32_t a0, uint32_t a1, uint32_t a2, uint32_t a3) -> uint32_t {
        uint32_t saved_r[16];
        std::memcpy(saved_r, ctx->r, sizeof(saved_r));
        ctx->r[0] = a0;
        ctx->r[1] = a1;
        ctx->r[2] = a2;
        ctx->r[3] = a3;
        ctx->r[13] -= 64;

        auto fn_ptr = lookup_lifted_function(fn_va & ~1u);
        if (fn_ptr) {
            fn_ptr(ctx, mem);
        } else {
            std::cerr << "[WARNING GUEST CALLBACK] function at 0x" << std::hex << fn_va << " not lifted, returning dummy alloc\n";
            ctx->r[0] = gxm_alloc(0x1000, mem);
        }
        uint32_t ret = ctx->r[0];
        std::memcpy(ctx->r, saved_r, sizeof(saved_r));
        return ret;
    };

    register_handler(0xA7CBE4A6, "SceLibc", "qsort", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t base_va = ctx->r[0];
        uint32_t num = ctx->r[1];
        uint32_t size = ctx->r[2];
        uint32_t compar_va = ctx->r[3];

        if (num > 0x100000) {
            std::cerr << "[WARNING QSORT] Aberrant nmemb=0x" << std::hex << num << ", clamping to 1 for fallback\n";
            num = 1;
        }

        if (base_va != 0 && num > 1 && size > 0 && compar_va != 0) {
            std::vector<uint32_t> indices(num);
            for (uint32_t i = 0; i < num; ++i) indices[i] = i;

            std::sort(indices.begin(), indices.end(), [&](uint32_t i_a, uint32_t i_b) {
                uint32_t a_va = base_va + i_a * size;
                uint32_t b_va = base_va + i_b * size;
                int res = (int)call_guest_function(compar_va, ctx, mem, a_va, b_va, 0, 0);
                return res < 0;
            });

            std::vector<uint8_t> sorted_buf(num * size);
            for (uint32_t i = 0; i < num; ++i) {
                mem.read_bytes(base_va + indices[i] * size, sorted_buf.data() + i * size, size);
            }
            mem.write_bytes(base_va, sorted_buf.data(), sorted_buf.size());
        }
        ctx->r[0] = 0;
    });

    register_handler(0x05032658, "SceGxm", "sceGxmShaderPatcherCreate", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t params_ptr = ctx->r[0];
        uint32_t patcher_out = ctx->r[1];
        uint32_t patcher_va = gxm_alloc(0x2000, mem);
        if (patcher_out != 0) {
            mem.write32(patcher_out, patcher_va);
        }
        for (uint32_t off = 0; off < 0x40; off += 4) {
            mem.write32(patcher_va + off, 0x8120032c);
        }
        std::cout << "[SceGxm] ShaderPatcherCreate params=0x" << std::hex << params_ptr << " -> patcher=0x" << patcher_va << std::dec << "\n";
        ctx->r[0] = 0;
    });

    register_handler(0x6A6013E1, "SceGxm", "sceGxmSyncObjectCreate", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t sync_ptr = ctx->r[0];
        uint32_t sync_va = gxm_alloc(0x100, mem);
        if (sync_ptr != 0) {
            mem.write32(sync_ptr, sync_va);
        }
        ctx->r[0] = 0;
    });

    // SceNgs (Audio Mixer: Template1 PCM Player + Master Buss Output -> SceAudioOut)
    struct NgsBufParam {
        uint32_t va = 0;
        int32_t bytes_count = 0;
        int16_t loop_count = 0;
        int16_t next_idx = -1;
    };
    struct NgsVoiceState {
        uint32_t handle = 0;
        uint32_t rack_handle = 0;
        bool is_master = false;
        bool playing = false;
        bool paused = false;
        uint32_t param_buf_va = 0;
        uint32_t locked_module = 0;
        uint32_t locked_id = 0;
        uint32_t cb_va = 0;
        uint32_t cb_userdata = 0;
        uint32_t cb_module = 0;
        NgsBufParam bufs[4];
        int cur_buf = 0;
        double sample_pos = 0.0;
        int16_t loops_left = 0;
        float freq = 48000.0f;
        float scalar = 1.0f;
        int channels = 2;
        int32_t samples_gen = 0;
        int32_t bytes_consumed = 0;
    };
    struct NgsRackState {
        uint32_t handle = 0;
        uint32_t def_va = 0;
        bool is_master = false;
        std::vector<uint32_t> voices;
    };
    struct NgsPatchState {
        uint32_t handle = 0;
        uint32_t src_voice = 0;
        uint32_t dst_voice = 0;
        float m[2][2] = {{1.0f, 0.0f}, {0.0f, 1.0f}};
    };
    static std::mutex g_ngs_mtx;
    static std::unordered_map<uint32_t, NgsRackState> g_ngs_racks;
    static std::unordered_map<uint32_t, NgsVoiceState> g_ngs_voices;
    static std::unordered_map<uint32_t, NgsPatchState> g_ngs_patches;
    static int16_t g_ngs_master_pcm[512] = {}; // 256 stereo S16 samples
    static uint32_t g_ngs_def_master = 0;
    static uint32_t g_ngs_def_template1 = 0;
    static uint32_t g_ngs_def_other = 0;
    static uint32_t g_ngs_cb_info_va = 0;

    auto get_ngs_def_va = [&](uint32_t& slot, PALMemory& mem) -> uint32_t {
        if (slot == 0) slot = guest_alloc(0x40, 16, mem);
        return slot;
    };

    register_handler(0x6CE8B36F, "SceNgs", "sceNgsSystemGetRequiredMemorySize", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) mem.write32(ctx->r[1], 0x100);
        ctx->r[0] = 0;
    });
    register_handler(0xED14CF4A, "SceNgs", "sceNgsSystemInit", [=](CPUContext* ctx, PALMemory& mem) {
        // SceInt32 sceNgsSystemInit(void *pMem, u32 uMemSize, const SceNgsSystemInitParams *pParams, SceNgsHSynSystem *pHandle)
        uint32_t out_ptr = ctx->r[3];
        uint32_t h = guest_alloc(0x100, 16, mem);
        if (out_ptr >= 0x10000) mem.write32(out_ptr, h);
        std::cout << "[SceNgs] SystemInit -> handle=0x" << std::hex << h << std::dec << "\n";
        ctx->r[0] = 0;
    });
    register_handler(0x4A25BEBC, "SceNgs", "sceNgsSystemRelease", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x684F080C, "SceNgs", "sceNgsSystemUpdate", [=](CPUContext* ctx, PALMemory& mem) {
        constexpr int GRAN = 256;
        float mix[GRAN * 2] = {};
        struct PendingCb {
            uint32_t cb_va, voice, rack, mod, reason, reason2, buf_va, userdata;
        };
        std::vector<PendingCb> cbs;

        {
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            // Helper: compute effective 2x2 stereo gain matrix from a voice to MasterBuss
            auto compute_voice_gain = [&](uint32_t voice_h, float out_m[2][2]) -> bool {
                out_m[0][0] = 0.0f; out_m[0][1] = 0.0f;
                out_m[1][0] = 0.0f; out_m[1][1] = 0.0f;
                if (g_ngs_patches.empty()) {
                    out_m[0][0] = 1.0f; out_m[1][1] = 1.0f;
                    return true;
                }
                struct PathNode { uint32_t v; float m[2][2]; int depth; };
                PathNode stack[16];
                int sp = 0;
                stack[sp++] = {voice_h, {{1.0f, 0.0f}, {0.0f, 1.0f}}, 0};
                bool reached_any = false;
                bool has_outgoing = false;
                while (sp > 0) {
                    PathNode cur = stack[--sp];
                    if (cur.depth > 4) continue;
                    bool found_edge = false;
                    for (const auto& pkv : g_ngs_patches) {
                        const NgsPatchState& pt = pkv.second;
                        if (pt.src_voice != cur.v) continue;
                        found_edge = true;
                        if (cur.depth == 0) has_outgoing = true;
                        float nm[2][2];
                        nm[0][0] = cur.m[0][0] * pt.m[0][0] + cur.m[0][1] * pt.m[1][0];
                        nm[0][1] = cur.m[0][0] * pt.m[0][1] + cur.m[0][1] * pt.m[1][1];
                        nm[1][0] = cur.m[1][0] * pt.m[0][0] + cur.m[1][1] * pt.m[1][0];
                        nm[1][1] = cur.m[1][0] * pt.m[0][1] + cur.m[1][1] * pt.m[1][1];
                        auto dit = g_ngs_voices.find(pt.dst_voice);
                        bool dst_master = (dit != g_ngs_voices.end() && dit->second.is_master);
                        if (dst_master || cur.depth == 4) {
                            out_m[0][0] += nm[0][0]; out_m[0][1] += nm[0][1];
                            out_m[1][0] += nm[1][0]; out_m[1][1] += nm[1][1];
                            reached_any = true;
                        } else if (sp < 16) {
                            stack[sp++] = {pt.dst_voice, {{nm[0][0], nm[0][1]}, {nm[1][0], nm[1][1]}}, cur.depth + 1};
                        }
                    }
                    if (!found_edge && cur.depth > 0) {
                        // Terminal bus voice without further explicit patch to master
                        out_m[0][0] += cur.m[0][0]; out_m[0][1] += cur.m[0][1];
                        out_m[1][0] += cur.m[1][0]; out_m[1][1] += cur.m[1][1];
                        reached_any = true;
                    }
                }
                if (!has_outgoing) {
                    out_m[0][0] = 1.0f; out_m[1][1] = 1.0f;
                    return true;
                }
                return reached_any;
            };

            for (auto& kv : g_ngs_voices) {
                NgsVoiceState& v = kv.second;
                if (v.is_master || !v.playing || v.paused) continue;
                int ch = (v.channels == 1) ? 1 : 2;
                int frame_bytes = ch * 2;
                double step = (static_cast<double>(v.freq) * static_cast<double>(v.scalar)) / 48000.0;
                if (step <= 0.01 || step > 8.0) step = 1.0;

                float gm[2][2];
                compute_voice_gain(v.handle, gm);
                bool audible = (std::fabs(gm[0][0]) + std::fabs(gm[0][1]) +
                                std::fabs(gm[1][0]) + std::fabs(gm[1][1])) > 1e-4f;

                for (int s = 0; s < GRAN; ++s) {
                    if (v.cur_buf < 0 || v.cur_buf >= 4) { v.playing = false; break; }
                    const NgsBufParam& bp = v.bufs[v.cur_buf];
                    if (bp.va < 0x10000 || bp.bytes_count < frame_bytes ||
                        static_cast<uint64_t>(bp.va) + static_cast<uint64_t>(bp.bytes_count) >= 0xF8000000ULL) {
                        if (v.samples_gen > 0) v.playing = false;
                        break;
                    }
                    int total_frames = bp.bytes_count / frame_bytes;
                    int idx = static_cast<int>(v.sample_pos);
                    if (idx >= total_frames) {
                        uint32_t finished_va = bp.va;
                        int finished_idx = v.cur_buf;
                        v.bytes_consumed += bp.bytes_count;
                        if (bp.loop_count == -1 || v.loops_left > 0) {
                            if (v.loops_left > 0) v.loops_left--;
                            v.sample_pos = 0.0;
                            if (v.cb_va >= 0x10000) {
                                // SCE_NGS_PLAYER_LOOPED_BUFFER = 1
                                cbs.push_back({v.cb_va, v.handle, v.rack_handle, v.cb_module, 1, static_cast<uint32_t>(finished_idx), finished_va, v.cb_userdata});
                            }
                        } else if (bp.next_idx >= 0 && bp.next_idx < 4 && v.bufs[bp.next_idx].va >= 0x10000 && v.bufs[bp.next_idx].bytes_count >= frame_bytes) {
                            v.cur_buf = bp.next_idx;
                            v.loops_left = v.bufs[v.cur_buf].loop_count;
                            v.sample_pos = 0.0;
                            if (v.cb_va >= 0x10000) {
                                // SCE_NGS_PLAYER_SWAPPED_BUFFER = 2
                                cbs.push_back({v.cb_va, v.handle, v.rack_handle, v.cb_module, 2, static_cast<uint32_t>(finished_idx), finished_va, v.cb_userdata});
                            }
                        } else {
                            v.playing = false;
                            if (v.cb_va >= 0x10000) {
                                // SCE_NGS_PLAYER_END_OF_DATA = 3
                                cbs.push_back({v.cb_va, v.handle, v.rack_handle, v.cb_module, 3, static_cast<uint32_t>(finished_idx), finished_va, v.cb_userdata});
                            }
                            break;
                        }
                        idx = 0;
                    }
                    if (audible) {
                        const NgsBufParam& cbp = v.bufs[v.cur_buf];
                        const int16_t* pcm = reinterpret_cast<const int16_t*>(mem.get_base() + cbp.va);
                        float inL = 0.0f, inR = 0.0f;
                        if (ch == 2) {
                            inL = pcm[idx * 2 + 0] * (1.0f / 32768.0f);
                            inR = pcm[idx * 2 + 1] * (1.0f / 32768.0f);
                        } else {
                            inL = inR = pcm[idx] * (1.0f / 32768.0f);
                        }
                        mix[s * 2 + 0] += inL * gm[0][0] + inR * gm[1][0];
                        mix[s * 2 + 1] += inL * gm[0][1] + inR * gm[1][1];
                    }
                    v.sample_pos += step;
                    v.samples_gen++;
                }
            }
            for (int i = 0; i < GRAN * 2; ++i) {
                float x = mix[i];
                // Smooth soft-limiter to prevent harsh digital clipping when BGM + SFX + voices overlap
                if (x > 0.85f) x = 0.85f + 0.15f * std::tanh((x - 0.85f) / 0.15f);
                else if (x < -0.85f) x = -0.85f + 0.15f * std::tanh((x + 0.85f) / 0.15f);
                g_ngs_master_pcm[i] = static_cast<int16_t>(std::clamp(x, -1.0f, 1.0f) * 32767.0f);
            }
        }

        // Invoke guest refill callbacks outside mutex
        if (!cbs.empty()) {
            if (g_ngs_cb_info_va == 0) g_ngs_cb_info_va = guest_alloc(0x40, 16, mem);
            for (const auto& cb : cbs) {
                auto fn = lookup_lifted_function(cb.cb_va & ~1u);
                if (fn) {
                    mem.write32(g_ngs_cb_info_va + 0x00, cb.voice);
                    mem.write32(g_ngs_cb_info_va + 0x04, cb.rack);
                    mem.write32(g_ngs_cb_info_va + 0x08, cb.mod);
                    mem.write32(g_ngs_cb_info_va + 0x0C, cb.reason);
                    mem.write32(g_ngs_cb_info_va + 0x10, cb.reason2);
                    mem.write32(g_ngs_cb_info_va + 0x14, cb.buf_va);
                    mem.write32(g_ngs_cb_info_va + 0x18, cb.userdata);
                    CPUContext cb_ctx = *ctx;
                    cb_ctx.r[0] = g_ngs_cb_info_va;
                    cb_ctx.r[14] = 0xFFFFFFFFu;
                    fn(&cb_ctx, mem);
                }
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0x477318C0, "SceNgs", "sceNgsRackGetRequiredMemorySize", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[2] >= 0x10000) mem.write32(ctx->r[2], 0x100);
        ctx->r[0] = 0;
    });
    register_handler(0x0A92E4EC, "SceNgs", "sceNgsRackInit", [=](CPUContext* ctx, PALMemory& mem) {
        // SceInt32 sceNgsRackInit(hSys, pRackBuf, pRackDesc, pRackHandle)
        uint32_t desc_va = ctx->r[2];
        uint32_t out_ptr = ctx->r[3];
        uint32_t rack_h = guest_alloc(0x100, 16, mem);
        uint32_t def_va = (desc_va >= 0x10000) ? mem.read32(desc_va) : 0;
        bool is_master = (def_va != 0 && def_va == g_ngs_def_master);
        {
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            g_ngs_racks[rack_h] = NgsRackState{rack_h, def_va, is_master, {}};
        }
        if (out_ptr >= 0x10000) mem.write32(out_ptr, rack_h);
        ctx->r[0] = 0;
    });
    register_handler(0xDD5CA10B, "SceNgs", "sceNgsRackRelease", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xFE1A98E9, "SceNgs", "sceNgsRackGetVoiceHandle", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t rack_h = ctx->r[0];
        uint32_t idx = ctx->r[1];
        uint32_t out_ptr = ctx->r[2];
        uint32_t vh = 0;
        {
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            auto& rack = g_ngs_racks[rack_h];
            if (idx >= rack.voices.size()) rack.voices.resize(idx + 1, 0);
            if (rack.voices[idx] == 0) {
                vh = guest_alloc(0x100, 16, mem);
                rack.voices[idx] = vh;
                NgsVoiceState vs;
                vs.handle = vh;
                vs.rack_handle = rack_h;
                vs.is_master = rack.is_master;
                g_ngs_voices[vh] = vs;
            } else {
                vh = rack.voices[idx];
            }
        }
        if (out_ptr >= 0x10000) mem.write32(out_ptr, vh);
        ctx->r[0] = 0;
    });
    register_handler(0xAB6BEF8F, "SceNgs", "sceNgsVoiceLockParams", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t voice = ctx->r[0];
        uint32_t mod = ctx->r[1];
        uint32_t struct_id = ctx->r[2];
        uint32_t buf_va = 0;
        {
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            auto& vs = g_ngs_voices[voice];
            if (vs.handle == 0) vs.handle = voice;
            if (vs.param_buf_va == 0) vs.param_buf_va = guest_alloc(0x1000, 16, mem);
            vs.locked_module = mod;
            vs.locked_id = struct_id;
            buf_va = vs.param_buf_va;
        }
        mem.write32(buf_va + 0, struct_id);
        if (ctx->r[3] >= 0x10000) {
            mem.write32(ctx->r[3] + 0, buf_va);
            mem.write32(ctx->r[3] + 4, 0x1000);
        }
        ctx->r[0] = 0;
    });
    register_handler(0x3D46D8A7, "SceNgs", "sceNgsVoiceUnlockParams", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t voice = ctx->r[0];
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(voice);
        if (it != g_ngs_voices.end() && it->second.param_buf_va >= 0x10000) {
            NgsVoiceState& v = it->second;
            uint32_t p = v.param_buf_va;
            uint32_t d0 = mem.read32(p + 0);
            uint32_t d8 = mem.read32(p + 8);
            if (d0 != 0x01015CE6u && d8 == 0x01015CE6u) p += 8;
            uint32_t desc_id = mem.read32(p + 0);
            if (desc_id == 0x01015CE6u || v.locked_id == 0x01015CE6u) { // SCE_NGS_PLAYER_PARAMS_STRUCT_ID
                for (int i = 0; i < 4; ++i) {
                    uint32_t bp = p + 8 + i * 12;
                    v.bufs[i].va = mem.read32(bp + 0);
                    v.bufs[i].bytes_count = static_cast<int32_t>(mem.read32(bp + 4));
                    v.bufs[i].loop_count = static_cast<int16_t>(mem.read16(bp + 8));
                    v.bufs[i].next_idx = static_cast<int16_t>(mem.read16(bp + 10));
                }
                float f = 48000.0f, sc = 1.0f;
                uint32_t fb = mem.read32(p + 0x38), sb = mem.read32(p + 0x3C);
                std::memcpy(&f, &fb, 4);
                std::memcpy(&sc, &sb, 4);
                if (std::isfinite(f) && f >= 8000.0f && f <= 96000.0f) v.freq = f;
                if (std::isfinite(sc) && sc > 0.01f && sc <= 4.0f) v.scalar = sc;
                int8_t ch = static_cast<int8_t>(mem.read8(p + 0x4C));
                if (ch == 1 || ch == 2) v.channels = ch;
                int32_t start_byte = static_cast<int32_t>(mem.read32(p + 0x48));
                int8_t start_buf = static_cast<int8_t>(mem.read8(p + 0x50));
                bool need_arm = !v.playing || v.cur_buf < 0 || v.cur_buf >= 4 || v.bufs[v.cur_buf].va < 0x10000;
                if (start_buf >= 0 && start_buf < 4 && need_arm) {
                    v.cur_buf = start_buf;
                    v.loops_left = v.bufs[start_buf].loop_count;
                    int fb_sz = ((v.channels == 1) ? 1 : 2) * 2;
                    v.sample_pos = (start_byte > 0 && start_byte < v.bufs[start_buf].bytes_count)
                                       ? static_cast<double>(start_byte / fb_sz)
                                       : 0.0;
                }
                static int s_pl = 0;
                if (++s_pl <= 4) {
                    std::cout << "[SceNgs] PlayerParams #" << s_pl << " v=0x" << std::hex << voice
                              << " buf0=0x" << v.bufs[0].va << " sz=" << std::dec << v.bufs[0].bytes_count
                              << " freq=" << v.freq << " ch=" << v.channels << "\n";
                }
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0xD668B49C, "SceNgs", "sceNgsPatchCreateRouting", [=](CPUContext* ctx, PALMemory& mem) {
        // SceInt32 sceNgsPatchCreateRouting(const SceNgsPatchSetupInfo *pPatchInfo, SceNgsHPatch *pPatchHandle)
        uint32_t info_va = ctx->r[0];
        uint32_t out_ptr = ctx->r[1];
        uint32_t patch_h = guest_alloc(0x40, 16, mem);
        if (info_va >= 0x10000) {
            NgsPatchState ps;
            ps.handle = patch_h;
            ps.src_voice = mem.read32(info_va + 0x00);
            ps.dst_voice = mem.read32(info_va + 0x0C);
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            g_ngs_patches[patch_h] = ps;
        }
        if (out_ptr >= 0x10000) mem.write32(out_ptr, patch_h);
        ctx->r[0] = 0;
    });
    register_handler(0xD0C9AE5A, "SceNgs", "sceNgsPatchRemoveRouting", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        g_ngs_patches.erase(ctx->r[0]);
        ctx->r[0] = 0;
    });
    register_handler(0x98703DBC, "SceNgs", "sceNgsPatchGetInfo", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t patch_h = ctx->r[0];
        uint32_t route_va = ctx->r[1];
        uint32_t setup_va = ctx->r[2];
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_patches.find(patch_h);
        if (route_va >= 0x10000) {
            mem.write32(route_va + 0x00, 2);
            mem.write32(route_va + 0x04, 2);
            float m[4] = {1.0f, 0.0f, 0.0f, 1.0f};
            if (it != g_ngs_patches.end()) {
                m[0] = it->second.m[0][0]; m[1] = it->second.m[0][1];
                m[2] = it->second.m[1][0]; m[3] = it->second.m[1][1];
            }
            for (int i = 0; i < 4; ++i) {
                uint32_t bits = 0;
                std::memcpy(&bits, &m[i], 4);
                mem.write32(route_va + 0x08 + i * 4, bits);
            }
        }
        if (setup_va >= 0x10000 && it != g_ngs_patches.end()) {
            mem.write32(setup_va + 0x00, it->second.src_voice);
            mem.write32(setup_va + 0x04, 0);
            mem.write32(setup_va + 0x08, 0);
            mem.write32(setup_va + 0x0C, it->second.dst_voice);
            mem.write32(setup_va + 0x10, 0);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xA0F5402D, "SceNgs", "sceNgsVoicePatchSetVolumesMatrix", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t patch_h = ctx->r[0];
        uint32_t mat_va = ctx->r[1];
        if (mat_va >= 0x10000) {
            float m[4];
            for (int i = 0; i < 4; ++i) {
                uint32_t bits = mem.read32(mat_va + i * 4);
                std::memcpy(&m[i], &bits, 4);
                if (!std::isfinite(m[i])) m[i] = 0.0f;
                m[i] = std::clamp(m[i], -4.0f, 4.0f);
            }
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            auto it = g_ngs_patches.find(patch_h);
            if (it != g_ngs_patches.end()) {
                it->second.m[0][0] = m[0];
                it->second.m[0][1] = m[1];
                it->second.m[1][0] = m[2];
                it->second.m[1][1] = m[3];
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0xFA0A0F34, "SceNgs", "sceNgsVoicePlay", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(ctx->r[0]);
        if (it != g_ngs_voices.end()) {
            it->second.playing = true;
            it->second.paused = false;
            it->second.samples_gen = 0;
            it->second.bytes_consumed = 0;
        }
        ctx->r[0] = 0;
    });
    register_handler(0x0E291AAD, "SceNgs", "sceNgsVoiceKill", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(ctx->r[0]);
        if (it != g_ngs_voices.end()) it->second.playing = false;
        ctx->r[0] = 0;
    });
    register_handler(0xBB13373D, "SceNgs", "sceNgsVoiceKeyOff", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(ctx->r[0]);
        if (it != g_ngs_voices.end()) it->second.playing = false;
        ctx->r[0] = 0;
    });
    register_handler(0xD7786E99, "SceNgs", "sceNgsVoicePause", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(ctx->r[0]);
        if (it != g_ngs_voices.end()) it->second.paused = true;
        ctx->r[0] = 0;
    });
    register_handler(0x54CFB981, "SceNgs", "sceNgsVoiceResume", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto it = g_ngs_voices.find(ctx->r[0]);
        if (it != g_ngs_voices.end()) it->second.paused = false;
        ctx->r[0] = 0;
    });
    register_handler(0x5551410D, "SceNgs", "sceNgsVoiceGetInfo", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) {
            uint32_t state = 0;
            {
                std::lock_guard<std::mutex> lk(g_ngs_mtx);
                auto it = g_ngs_voices.find(ctx->r[0]);
                if (it != g_ngs_voices.end() && it->second.playing) state = it->second.paused ? 0x21u : 0x01u;
            }
            mem.write32(ctx->r[1] + 0, state);
            for (uint32_t i = 4; i < 24; i += 4) mem.write32(ctx->r[1] + i, 0);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xC9B8C0B4, "SceNgs", "sceNgsVoiceGetStateData", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t voice = ctx->r[0];
        uint32_t dst_va = ctx->r[2];
        uint32_t dst_sz = ctx->r[3];
        if (dst_va >= 0x10000 && dst_sz > 0) {
            std::lock_guard<std::mutex> lk(g_ngs_mtx);
            auto it = g_ngs_voices.find(voice);
            if ((it != g_ngs_voices.end() && it->second.is_master) || dst_sz == 1024) {
                uint32_t cp = std::min<uint32_t>(dst_sz, sizeof(g_ngs_master_pcm));
                mem.write_bytes(dst_va, reinterpret_cast<const uint8_t*>(g_ngs_master_pcm), cp);
            } else if (it != g_ngs_voices.end() && dst_sz >= 24) {
                const NgsVoiceState& v = it->second;
                int ch = (v.channels == 1) ? 1 : 2;
                mem.write32(dst_va + 0, static_cast<uint32_t>(static_cast<int>(v.sample_pos) * ch * 2));
                mem.write32(dst_va + 4, static_cast<uint32_t>(v.cur_buf));
                mem.write32(dst_va + 8, static_cast<uint32_t>(v.samples_gen));
                mem.write32(dst_va + 12, static_cast<uint32_t>(v.bytes_consumed));
                mem.write32(dst_va + 16, static_cast<uint32_t>(v.samples_gen));
                mem.write32(dst_va + 20, static_cast<uint32_t>(v.bytes_consumed));
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0x4CBE08F3, "SceNgs", "sceNgsVoiceGetParamsOutOfRange", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x24E909A8, "SceNgs", "sceNgsVoiceSetModuleCallback", [](CPUContext* ctx, PALMemory&) {
        std::lock_guard<std::mutex> lk(g_ngs_mtx);
        auto& v = g_ngs_voices[ctx->r[0]];
        v.handle = ctx->r[0];
        v.cb_module = ctx->r[1];
        v.cb_va = ctx->r[2];
        v.cb_userdata = ctx->r[3];
        ctx->r[0] = 0;
    });
    register_handler(0x9AB87E71, "SceNgs", "sceNgsVoiceBypassModule", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x0E0ACB68, "SceNgs", "sceNgsVoiceDefGetCompressorBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0x14EF65A0, "SceNgs", "sceNgsVoiceDefGetAtrac9Voice", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0x4D705E3E, "SceNgs", "sceNgsVoiceDefGetDelayBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0x79A121D1, "SceNgs", "sceNgsVoiceDefGetMasterBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_master, mem); });
    register_handler(0x9DCF50F5, "SceNgs", "sceNgsVoiceDefGetReverbBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0xAAD90DEB, "SceNgs", "sceNgsVoiceDefGetDistortionBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0xE0AC8776, "SceNgs", "sceNgsVoiceDefGetMixerBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0xE9B572B7, "SceNgs", "sceNgsVoiceDefGetTemplate1", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_template1, mem); });
    register_handler(0xF964120E, "SceNgs", "sceNgsVoiceDefGetEqBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });
    register_handler(0xFBE515D4, "SceNgs", "sceNgsVoiceDefGetPitchShiftBuss", [=](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = get_ngs_def_va(g_ngs_def_other, mem); });

    register_handler(0x5435C586, "SceUlt", "sceUltUlthreadRuntimeGetWorkAreaSize", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0x1000;
    });
    register_handler(0x86DDA3AE, "SceUlt", "_sceUltUlthreadRuntimeCreate", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    struct UltThreadState {
        std::mutex mtx;
        std::condition_variable cv;
        bool finished = false;
        uint32_t ret_val = 0;
    };
    static std::mutex g_ult_mtx;
    static std::unordered_map<uint32_t, std::shared_ptr<UltThreadState>> g_ult_threads;
    static std::atomic<uint32_t> g_ult_next_tid{0x2000};
    static std::mutex g_ult_stack_mtx;
    static std::vector<std::pair<uint32_t, size_t>> g_ult_stack_pool;

    // Persistent worker pool for SceUlt ulthreads (avoids spawning/leaking 1800 OS threads/sec in 3D combat)
    struct UltJob {
        PALMemory* mem;
        uint32_t tid;
        uint32_t entry_func_va;
        uint32_t arg;
        uint32_t stack_va;
        size_t stack_sz;
        uint32_t sp_thread;
        std::shared_ptr<UltThreadState> st;
    };
    static std::mutex g_ult_pool_mtx;
    static std::condition_variable g_ult_pool_cv;
    static std::deque<UltJob> g_ult_job_queue;
    static bool g_ult_workers_started = false;

    auto ensure_ult_workers = []() {
        std::lock_guard<std::mutex> lk(g_ult_pool_mtx);
        if (g_ult_workers_started) return;
        g_ult_workers_started = true;
        // Match PS Vita's 3 game CPU cores and execute jobs in FIFO order to avoid
        // starving early-joined jobs or thrashing shared guest LwMutexes in heavy combat.
        for (int w = 0; w < 3; ++w) {
            spawn_detached_thread([w]() {
#if defined(__SWITCH__)
                // Horizon OS pins all new pthreads to Core 0 by default! Explicitly distribute
                // the 3 SceUlt combat workers onto Core 1 & Core 2 (lower priority than Core 2
                // Async GL at 0x2B) so Core 1 is no longer sitting 100% idle in 3D combat!
                if (w == 0) {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, 1u << 1);
                } else if (w == 1) {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 2, (1u << 1) | (1u << 2));
                    svcSetThreadPriority(CUR_THREAD_HANDLE, 0x2E);
                } else {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, (1u << 0) | (1u << 1));
                }
#else
                (void)w;
#endif
                while (true) {
                    UltJob job{};
                    {
                        std::unique_lock<std::mutex> lk(g_ult_pool_mtx);
                        g_ult_pool_cv.wait(lk, [] { return !g_ult_job_queue.empty(); });
                        job = std::move(g_ult_job_queue.front());
                        g_ult_job_queue.pop_front();
                    }
                    CPUContext thread_ctx;
                    thread_ctx.mem_base = job.mem->get_base();
                    thread_ctx.thread_id = job.tid;
                    thread_ctx.r[0] = job.arg;
                    thread_ctx.r[13] = job.sp_thread;
                    thread_ctx.r[14] = 0xDEADBEEF;

                    auto fn_ptr = lookup_lifted_function(job.entry_func_va);
                    if (fn_ptr) {
                        fn_ptr(&thread_ctx, *job.mem);
                    } else {
                        fatal_unmapped_target(&thread_ctx, job.entry_func_va, job.entry_func_va, 0xDEADBEEF);
                    }
                    // Recycle guest stack immediately so g_guest_heap_ptr never wraps 4 GB!
                    {
                        std::lock_guard<std::mutex> slk(g_ult_stack_mtx);
                        g_ult_stack_pool.push_back({job.stack_va, job.stack_sz});
                    }
                    {
                        std::lock_guard<std::mutex> slk(job.st->mtx);
                        job.st->ret_val = thread_ctx.r[0];
                        job.st->finished = true;
                    }
                    job.st->cv.notify_all();
                }
            }, 1024 * 1024);
        }
    };

    static std::atomic<uint64_t> g_ult_jobs_submitted{0};
    register_handler(0xB1290375, "SceUlt", "_sceUltUlthreadCreate", [=](CPUContext* ctx, PALMemory& mem) {
        ensure_ult_workers();
        g_ult_jobs_submitted.fetch_add(1, std::memory_order_relaxed);
        uint32_t ulthread_va = ctx->r[0];
        uint32_t name_va = ctx->r[1];
        uint32_t entry_va = ctx->r[2];
        uint32_t arg = ctx->r[3];
        uint32_t ctx_size = mem.read32(ctx->r[13] + 4);
        size_t stack_sz = (ctx_size >= 0x10000 && ctx_size <= 0x400000) ? ctx_size : 0x40000;
        uint32_t stack_va = 0;
        {
            std::lock_guard<std::mutex> slk(g_ult_stack_mtx);
            for (size_t i = 0; i < g_ult_stack_pool.size(); ++i) {
                if (g_ult_stack_pool[i].second >= stack_sz) {
                    stack_va = g_ult_stack_pool[i].first;
                    stack_sz = g_ult_stack_pool[i].second;
                    g_ult_stack_pool[i] = g_ult_stack_pool.back();
                    g_ult_stack_pool.pop_back();
                    break;
                }
            }
        }
        if (stack_va == 0) {
            stack_va = guest_alloc(stack_sz, 4096, mem);
        }
        uint32_t sp_thread = stack_va + static_cast<uint32_t>(stack_sz) - 64;
        uint32_t tid = g_ult_next_tid.fetch_add(1);

        auto st = std::make_shared<UltThreadState>();
        {
            std::lock_guard<std::mutex> lk(g_ult_mtx);
            g_ult_threads[ulthread_va] = st;
        }

        if (tid < 0x200C) {
            std::string name = (name_va >= 0x10000) ? read_guest_string(mem, name_va) : "";
            std::cout << "[SceUlt] CreateUlthread \"" << name << "\" va=0x" << std::hex << ulthread_va
                      << " entry=0x" << entry_va << " arg=0x" << arg << " tid=0x" << tid
                      << " sp=0x" << sp_thread << std::dec << "\n";
        }

        {
            std::lock_guard<std::mutex> lk(g_ult_pool_mtx);
            g_ult_job_queue.push_back(UltJob{&mem, tid, entry_va & ~1u, arg, stack_va, stack_sz, sp_thread, st});
        }
        g_ult_pool_cv.notify_one();

        ctx->r[0] = 0;
    });
    register_handler(0x4E9A745C, "SceUlt", "sceUltUlthreadRuntimeDestroy", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x63483381, "SceUlt", "sceUltUlthreadJoin", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ulthread_va = ctx->r[0];
        uint32_t status_ptr = ctx->r[1];
        std::shared_ptr<UltThreadState> st;
        {
            std::lock_guard<std::mutex> lk(g_ult_mtx);
            auto it = g_ult_threads.find(ulthread_va);
            if (it != g_ult_threads.end()) st = it->second;
        }
        if (st) {
            std::unique_lock<std::mutex> lk(st->mtx);
            st->cv.wait(lk, [&] { return st->finished; });
            if (status_ptr >= 0x10000) mem.write32(status_ptr, st->ret_val);
        }
        ctx->r[0] = 0;
    });
    register_handler(0x7F373376, "SceUlt", "_sceUltUlthreadOptParamInitialize", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xCAD57BAD, "SceUlt", "sceUltUlthreadYield", [](CPUContext* ctx, PALMemory& mem) {
        std::this_thread::yield();
        ctx->r[0] = 0;
    });

    // SceNpTrophy
    register_handler(0x34516838, "SceNpTrophy", "sceNpTrophyInit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xBFE0F28F, "SceNpTrophy", "sceNpTrophyTerm", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xC49FD33F, "SceNpTrophy", "sceNpTrophyCreateContext", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t context_ptr = ctx->r[0];
        if (context_ptr != 0) {
            mem.write32(context_ptr, 0x100);
        }
        ctx->r[0] = 0;
    });
    register_handler(0x56F5CBA5, "SceNpTrophy", "sceNpTrophyDestroyContext", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x4EBC6977, "SceNpTrophy", "sceNpTrophyCreateHandle", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t handle_ptr = ctx->r[0];
        if (handle_ptr != 0) {
            mem.write32(handle_ptr, 0x200);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xFF142071, "SceNpTrophy", "sceNpTrophyDestroyHandle", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xBA2B7F2A, "SceNpTrophy", "sceNpTrophyGetGameInfo", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xFE382529, "SceNpTrophy", "sceNpTrophyGetGameIcon", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x087B0535, "SceNpTrophy", "sceNpTrophyGetGroupInfo", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x1B8C3192, "SceNpTrophy", "sceNpTrophyGetGroupIcon", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xA4ADDD91, "SceNpTrophy", "sceNpTrophyGetTrophyInfo", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x94BAB8D0, "SceNpTrophy", "sceNpTrophyGetTrophyIcon", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xC8D2A4DE, "SceNpTrophy", "sceNpTrophyGetTrophyUnlockState", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xB397AA24, "SceNpTrophy", "sceNpTrophyUnlockTrophy", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    // SceCommonDialog (0=NONE, 1=RUNNING, 2=FINISHED)
    static int g_common_dialog_status = 0;
    static int g_trophy_dialog_status = 0;
    static int g_msg_dialog_status = 0;
    static int g_savedata_dialog_status = 0;
    static int g_ime_dialog_status = 0;
    static int g_netcheck_dialog_status = 0;

    register_handler(0x90530F2F, "SceCommonDialog", "sceCommonDialogUpdate", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xDFB04F98, "SceCommonDialog", "sceCommonDialogGetStatus", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = g_common_dialog_status;
    });
    register_handler(0x1E7043BF, "SceCommonDialog", "sceImeDialogInit", [](CPUContext* ctx, PALMemory& mem) {
        g_ime_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0xCF0431FD, "SceCommonDialog", "sceImeDialogGetStatus", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = g_ime_dialog_status;
    });
    register_handler(0x2EB3D046, "SceCommonDialog", "sceImeDialogGetResult", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] != 0) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0;
    });
    register_handler(0x838A3AF4, "SceCommonDialog", "sceImeDialogTerm", [](CPUContext* ctx, PALMemory& mem) {
        g_ime_dialog_status = 0;
        ctx->r[0] = 0;
    });
    static int g_savedata_dialog_mode = 1;
    static int g_savedata_dialog_disp_type = 1;
    static uint32_t g_savedata_dialog_slot_id = 0;
    static uint32_t g_savedata_dialog_userdata = 0;
    static int g_savedata_dialog_substatus = 0;
    auto parse_savedata_dialog_param = [savedata_slot_exists, savedata_slot_mtime](uint32_t param_va, PALMemory& mem) {
        if (param_va < 0x10000 || mem.is_invalid_range(param_va, 0x80)) return;
        g_savedata_dialog_mode = static_cast<int>(mem.read32(param_va + 0x50));
        g_savedata_dialog_disp_type = static_cast<int>(mem.read32(param_va + 0x54));
        uint32_t fixed_ptr = mem.read32(param_va + 0x60);
        uint32_t list_ptr  = mem.read32(param_va + 0x64);
        g_savedata_dialog_userdata = mem.read32(param_va + 0x78);

        if (fixed_ptr >= 0x10000 && !mem.is_invalid_range(fixed_ptr, 0x10)) {
            g_savedata_dialog_slot_id = mem.read32(fixed_ptr + 0x00);
        } else if (list_ptr >= 0x10000 && !mem.is_invalid_range(list_ptr, 0x18)) {
            uint32_t slot_list_va = mem.read32(list_ptr + 0x00);
            uint32_t slot_count   = mem.read32(list_ptr + 0x04);
            uint32_t focus_id     = mem.read32(list_ptr + 0x0C);
            if (slot_count > 64) slot_count = 64;
            uint32_t chosen = focus_id;
            if (slot_list_va >= 0x10000 && slot_count > 0 && !mem.is_invalid_range(slot_list_va, slot_count * 16)) {
                chosen = mem.read32(slot_list_va + 0x00);
                // For LOAD (dispType==2) or LIST, pick the most recently modified existing slot
                std::time_t best_mtime = -1;
                for (uint32_t i = 0; i < slot_count; ++i) {
                    uint32_t sid = mem.read32(slot_list_va + i * 16 + 0x00);
                    if (savedata_slot_exists(sid)) {
                        std::time_t mt = savedata_slot_mtime(sid);
                        if (mt > best_mtime) {
                            best_mtime = mt;
                            chosen = sid;
                        }
                    }
                }
            }
            g_savedata_dialog_slot_id = chosen;
        }
    };
    register_handler(0xBF5248FA, "SceCommonDialog", "sceSaveDataDialogInit", [parse_savedata_dialog_param](CPUContext* ctx, PALMemory& mem) {
        parse_savedata_dialog_param(ctx->r[0], mem);
        std::cout << "[SaveDlg] Init mode=" << g_savedata_dialog_mode
                  << " disp=" << g_savedata_dialog_disp_type
                  << " slot=" << g_savedata_dialog_slot_id << "\n";
        g_savedata_dialog_status = 1;    // SCE_COMMON_DIALOG_STATUS_RUNNING
        g_savedata_dialog_substatus = 2; // SCE_COMMON_DIALOG_STATUS_FINISHED (sub-step ready)
        ctx->r[0] = 0;
    });
    register_handler(0x6E258046, "SceCommonDialog", "sceSaveDataDialogGetStatus", [](CPUContext* ctx, PALMemory& mem) {
        static int s_last = -1;
        if (g_savedata_dialog_status != s_last) {
            std::cout << "[SaveDlg] GetStatus -> " << g_savedata_dialog_status << "\n";
            s_last = g_savedata_dialog_status;
        }
        ctx->r[0] = g_savedata_dialog_status;
    });
    register_handler(0xB2FF576E, "SceCommonDialog", "sceSaveDataDialogGetResult", [savedata_slot_exists, savedata_slot_load_param](CPUContext* ctx, PALMemory& mem) {
        uint32_t res = ctx->r[0];
        bool exists = savedata_slot_exists(g_savedata_dialog_slot_id);
        std::cout << "[SaveDlg] GetResult ptr=0x" << std::hex << res << std::dec
                  << " mode=" << g_savedata_dialog_mode
                  << " slot=" << g_savedata_dialog_slot_id
                  << " exists=" << (exists ? 1 : 0) << "\n";
        if (res >= 0x10000 && !mem.is_invalid_range(res, 0x18)) {
            mem.write32(res + 0x00, static_cast<uint32_t>(g_savedata_dialog_mode));
            mem.write32(res + 0x04, 0); // SCE_COMMON_DIALOG_RESULT_OK
            mem.write32(res + 0x08, 1); // SCE_SAVEDATA_DIALOG_BUTTON_ID_OK / YES
            mem.write32(res + 0x0C, g_savedata_dialog_slot_id);
            uint32_t slot_info_va = mem.read32(res + 0x10);
            if (slot_info_va >= 0x10000 && !mem.is_invalid_range(slot_info_va, 8)) {
                mem.write32(slot_info_va + 0x00, exists ? 1u : 0u); // isExist
                uint32_t slot_param_va = mem.read32(slot_info_va + 0x04);
                if (exists && slot_param_va >= 0x10000 && !mem.is_invalid_range(slot_param_va, 0x34C)) {
                    std::vector<uint8_t> pbuf;
                    if (savedata_slot_load_param(g_savedata_dialog_slot_id, pbuf)) {
                        mem.write_bytes(slot_param_va, pbuf.data(), pbuf.size());
                    }
                }
            }
            mem.write32(res + 0x14, g_savedata_dialog_userdata);
        }
        ctx->r[0] = 0;
    });
    register_handler(0x2192A10A, "SceCommonDialog", "sceSaveDataDialogTerm", [](CPUContext* ctx, PALMemory& mem) {
        std::cout << "[SaveDlg] Term\n";
        g_savedata_dialog_status = 0;
        g_savedata_dialog_substatus = 0;
        ctx->r[0] = 0;
    });
    register_handler(0x6C49924B, "SceCommonDialog", "sceSaveDataDialogFinish", [](CPUContext* ctx, PALMemory&) {
        std::cout << "[SaveDlg] Finish\n";
        g_savedata_dialog_status = 2;    // SCE_COMMON_DIALOG_STATUS_FINISHED
        g_savedata_dialog_substatus = 0; // SCE_COMMON_DIALOG_STATUS_NONE
        ctx->r[0] = 0;
    });
    register_handler(0x755FF270, "SceCommonDialog", "sceMsgDialogInit", [](CPUContext* ctx, PALMemory& mem) {
        std::cout << "[SceCommonDialog] sceMsgDialogInit\n";
        g_msg_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0x4107019E, "SceCommonDialog", "sceMsgDialogGetStatus", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = g_msg_dialog_status;
    });
    register_handler(0xBB3BFC89, "SceCommonDialog", "sceMsgDialogGetResult", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t res = ctx->r[0];
        if (res >= 0x10000 && !mem.is_invalid_range(res, 0x0C)) {
            mem.write32(res + 0x00, 1); // mode = USER_MSG
            mem.write32(res + 0x04, 0); // SCE_COMMON_DIALOG_RESULT_OK
            mem.write32(res + 0x08, 1); // SCE_MSG_DIALOG_BUTTON_ID_YES / OK
        }
        ctx->r[0] = 0;
    });
    register_handler(0x81ACF695, "SceCommonDialog", "sceMsgDialogTerm", [](CPUContext* ctx, PALMemory& mem) {
        g_msg_dialog_status = 0;
        ctx->r[0] = 0;
    });

    register_handler(0x9E2C02C9, "SceCommonDialog", "sceNpTrophySetupDialogInit", [](CPUContext* ctx, PALMemory& mem) {
        g_trophy_dialog_status = 2; // SCE_COMMON_DIALOG_STATUS_FINISHED
        ctx->r[0] = 0;
    });
    register_handler(0xA81082DD, "SceCommonDialog", "sceNpTrophySetupDialogTerm", [](CPUContext* ctx, PALMemory& mem) {
        g_trophy_dialog_status = 0;
        ctx->r[0] = 0;
    });
    register_handler(0xC3A59547, "SceCommonDialog", "sceNpTrophySetupDialogGetStatus", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = g_trophy_dialog_status;
    });
    register_handler(0xDC346979, "SceCommonDialog", "sceNpTrophySetupDialogAbort", [](CPUContext* ctx, PALMemory& mem) {
        g_trophy_dialog_status = 0;
        ctx->r[0] = 0;
    });
    register_handler(0xE37069D5, "SceCommonDialog", "sceNpTrophySetupDialogGetResult", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] != 0) mem.write32(ctx->r[0], 0); // SCE_COMMON_DIALOG_RESULT_OK
        ctx->r[0] = 0;
    });
    register_handler(0xA38A4A0D, "SceCommonDialog", "sceNetCheckDialogInit", [](CPUContext* ctx, PALMemory&) {
        g_netcheck_dialog_status = 2; // SCE_COMMON_DIALOG_STATUS_FINISHED
        ctx->r[0] = 0;
    });
    register_handler(0x8027292A, "SceCommonDialog", "sceNetCheckDialogGetStatus", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = g_netcheck_dialog_status;
    });
    register_handler(0xB05FCE9E, "SceCommonDialog", "sceNetCheckDialogGetResult", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) {
            mem.write32(ctx->r[0] + 0, 1); // SCE_COMMON_DIALOG_RESULT_USER_CANCELED (offline)
            mem.write32(ctx->r[0] + 4, 0); // psnModeSucceeded = SCE_FALSE
        }
        ctx->r[0] = 0;
    });
    register_handler(0x8BE51C15, "SceCommonDialog", "sceNetCheckDialogTerm", [](CPUContext* ctx, PALMemory&) {
        g_netcheck_dialog_status = 0;
        ctx->r[0] = 0;
    });
    register_handler(0x2D8EDF09, "SceCommonDialog", "sceNetCheckDialogAbort", [](CPUContext* ctx, PALMemory&) {
        g_netcheck_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0x013E7F74, "SceCommonDialog", "sceSaveDataDialogAbort", [](CPUContext* ctx, PALMemory&) {
        g_savedata_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0x19192C8B, "SceCommonDialog", "sceSaveDataDialogContinue", [parse_savedata_dialog_param](CPUContext* ctx, PALMemory& mem) {
        parse_savedata_dialog_param(ctx->r[0], mem);
        std::cout << "[SaveDlg] Continue mode=" << g_savedata_dialog_mode
                  << " disp=" << g_savedata_dialog_disp_type
                  << " slot=" << g_savedata_dialog_slot_id << "\n";
        g_savedata_dialog_status = 1;    // RUNNING
        g_savedata_dialog_substatus = 2; // FINISHED (ready for next step)
        ctx->r[0] = 0;
    });
    register_handler(0x415D6068, "SceCommonDialog", "sceSaveDataDialogSubClose", [](CPUContext* ctx, PALMemory&) {
        std::cout << "[SaveDlg] SubClose\n";
        g_savedata_dialog_status = 1;
        g_savedata_dialog_substatus = 2;
        ctx->r[0] = 0;
    });
    register_handler(0x5C322D1E, "SceCommonDialog", "sceSaveDataDialogProgressBarSetValue", [](CPUContext* ctx, PALMemory&) {
        std::cout << "[SaveDlg] ProgressBarSetValue target=" << ctx->r[0] << " rate=" << ctx->r[1] << "\n";
        ctx->r[0] = 0;
    });
    register_handler(0xBA0542CA, "SceCommonDialog", "sceSaveDataDialogGetSubStatus", [](CPUContext* ctx, PALMemory&) {
        static int s_last_sub = -1;
        if (g_savedata_dialog_substatus != s_last_sub) {
            std::cout << "[SaveDlg] GetSubStatus -> " << g_savedata_dialog_substatus << "\n";
            s_last_sub = g_savedata_dialog_substatus;
        }
        ctx->r[0] = g_savedata_dialog_substatus;
    });
    register_handler(0x0CC66115, "SceCommonDialog", "sceMsgDialogAbort", [](CPUContext* ctx, PALMemory&) {
        g_msg_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0xC296D396, "SceCommonDialog", "sceMsgDialogClose", [](CPUContext* ctx, PALMemory&) {
        g_msg_dialog_status = 2;
        ctx->r[0] = 0;
    });
    register_handler(0x594A220E, "SceCommonDialog", "sceImeDialogAbort", [](CPUContext* ctx, PALMemory&) {
        g_ime_dialog_status = 2;
        ctx->r[0] = 0;
    });

    register_handler(0x1B9C5D14, "SceTouch", "sceTouchSetSamplingState", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x169A1D58, "SceTouch", "sceTouchRead", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t port = ctx->r[0];
        uint32_t data_ptr = ctx->r[1];
        uint32_t nbufs = ctx->r[2];
        if (nbufs == 0) { ctx->r[0] = 0; return; }
        if (nbufs > 64) nbufs = 64;

        uint8_t ids[8] = {};
        int16_t xs[8] = {};
        int16_t ys[8] = {};
        uint32_t count = (port == 0) ? gpu_poll_touch_points(ids, xs, ys) : 0u;
        if (count > 8) count = 8;

        auto now_us = static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count());

        // PS Vita SceTouchData layout = 144 bytes (0x90):
        // +0x00: uint64_t timeStamp
        // +0x08: uint32_t status (0)
        // +0x0C: uint32_t reportNum (0..8)
        // +0x10: SceTouchReport report[8] (16 bytes each: u8 id, u8 force, i16 x, i16 y, u8 res[8], u16 info)
        constexpr uint32_t kTouchDataSize = 144u;
        if (data_ptr >= 0x10000 && !mem.is_invalid_range(data_ptr, static_cast<size_t>(nbufs) * kTouchDataSize)) {
            uint8_t zero16[16] = {};
            for (uint32_t i = 0; i < nbufs; ++i) {
                uint32_t base = data_ptr + i * kTouchDataSize;
                mem.write64(base + 0x00, now_us);
                mem.write32(base + 0x08, 0u);
                mem.write32(base + 0x0C, count);
                for (uint32_t r = 0; r < count; ++r) {
                    uint32_t rb = base + 0x10 + r * 16u;
                    mem.write_bytes(rb, zero16, 16);
                    mem.write8(rb + 0x00, ids[r]);
                    mem.write8(rb + 0x01, 64u); // force (1..128)
                    mem.write16(rb + 0x02, static_cast<uint16_t>(xs[r]));
                    mem.write16(rb + 0x04, static_cast<uint16_t>(ys[r]));
                }
            }
        }
        ctx->r[0] = nbufs;
    });
    register_handler(0x10A2CA25, "SceTouch", "sceTouchGetPanelInfo", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t info_ptr = ctx->r[1];
        if (info_ptr >= 0x10000 && !mem.is_invalid_range(info_ptr, 0x14)) {
            mem.write16(info_ptr + 0x00, 0);    // minAaX
            mem.write16(info_ptr + 0x02, 0);    // minAaY
            mem.write16(info_ptr + 0x04, 1919); // maxAaX
            mem.write16(info_ptr + 0x06, 1087); // maxAaY
            mem.write16(info_ptr + 0x08, 0);    // minDispX
            mem.write16(info_ptr + 0x0A, 0);    // minDispY
            mem.write16(info_ptr + 0x0C, 1919); // maxDispX
            mem.write16(info_ptr + 0x0E, 1087); // maxDispY
            mem.write8(info_ptr + 0x10, 1);     // minForce
            mem.write8(info_ptr + 0x11, 128);   // maxForce
        }
        ctx->r[0] = 0;
    });

    register_handler(0x28034AC9, "SceMotion", "sceMotionStartSampling", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xAF32CB1D, "SceMotion", "sceMotionStopSampling", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x0FD2CDA2, "SceMotion", "sceMotionReset", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xBDB32767, "SceMotion", "sceMotionGetState", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t state_ptr = ctx->r[0];
        if (state_ptr >= 0x10000) {
            std::memset(mem.get_base() + state_ptr, 0, 148);
            uint64_t ts = g_vclock.get();
            // timestamp (offset 0x00)
            mem.write64(state_ptr + 0x00, ts);
            // acceleration (offset 0x08): x=0, y=-1.0f (1G gravity), z=0
            float g_y = -1.0f;
            uint32_t g_y_u; std::memcpy(&g_y_u, &g_y, 4);
            mem.write32(state_ptr + 0x0C, g_y_u);
            // basicOrientation (offset 0x20): x=0, y=0, z=1.0f
            float b_z = 1.0f;
            uint32_t b_z_u; std::memcpy(&b_z_u, &b_z, 4);
            mem.write32(state_ptr + 0x28, b_z_u);
            // deviceOrientation (offset 0x2C): unit quaternion {x=0, y=0, z=0, w=1.0f}
            mem.write32(state_ptr + 0x38, b_z_u);
            // rotationMatrix (offset 0x3C): 4x4 Identity Matrix
            mem.write32(state_ptr + 0x3C, b_z_u); // m00 = 1.0
            mem.write32(state_ptr + 0x50, b_z_u); // m11 = 1.0
            mem.write32(state_ptr + 0x64, b_z_u); // m22 = 1.0
            mem.write32(state_ptr + 0x78, b_z_u); // m33 = 1.0
            // hostTimestamp (offset 0x8C)
            mem.write64(state_ptr + 0x8C, ts);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x04D9F484, "SceNpManager", "sceNpInit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xEB03E265, "SceNet", "sceNetInit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x52136009, "SceNpTrophy", "sceNpTrophyRegisterContext", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x37691BF8, "SceLibc", "__stack_chk_fail", [](CPUContext* ctx, PALMemory& mem) {
        std::cerr << "[FATAL STACK CHK FAIL] __stack_chk_fail appelé ! lr=0x" << std::hex << ctx->r[14]
                  << " sp=0x" << ctx->r[13] << " tid=0x" << ctx->thread_id
                  << " r0=0x" << ctx->r[0] << " r1=0x" << ctx->r[1]
                  << " r2=0x" << ctx->r[2] << " r3=0x" << ctx->r[3] << std::dec << "\n";
        std::abort();
    });

    // SceVoice (Microphone / Voice Chat — used by Dressing Room)
    static std::atomic<uint32_t> g_voice_next_port{1};
    static std::atomic<uint8_t> g_voice_mute_all{0};
    register_handler(0x805CC20F, "SceVoice", "sceVoiceInit", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xAC98853E, "SceVoice", "sceVoiceEnd", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xB2ED725B, "SceVoice", "sceVoiceStart", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xC3868DF6, "SceVoice", "sceVoiceStop", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xFA4E57B1, "SceVoice", "sceVoiceCreatePort", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t pid = g_voice_next_port.fetch_add(1);
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], pid);
        ctx->r[0] = 0;
    });
    register_handler(0xAE46564D, "SceVoice", "sceVoiceDeletePort", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x698BDAAE, "SceVoice", "sceVoiceConnectIPortToOPort", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x09E4D18C, "SceVoice", "sceVoiceReadFromOPort", [](CPUContext* ctx, PALMemory& mem) {
        // SceInt32 sceVoiceReadFromOPort(SceVoicePortId id, void *data, SceUInt32 *size)
        if (ctx->r[2] >= 0x10000) mem.write32(ctx->r[2], 0); // 0 bytes available (silent mic)
        ctx->r[0] = 0;
    });
    register_handler(0x0A22EC0E, "SceVoice", "sceVoiceWriteToIPort", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x5933CCFB, "SceVoice", "sceVoiceGetPortInfo", [](CPUContext* ctx, PALMemory& mem) {
        // SceVoicePortInfo: +0 port_type, +4 state(2=RUNNING), +8 num_bytes, +C data_size, +10 frame_size, +14 attr
        uint32_t info_va = ctx->r[1];
        if (info_va >= 0x10000) {
            mem.write32(info_va + 0x00, 0);
            mem.write32(info_va + 0x04, 2);   // SCE_VOICE_PORTSTATE_RUNNING
            mem.write32(info_va + 0x08, 0);   // 0 bytes buffered
            mem.write32(info_va + 0x0C, 0);   // data_size
            mem.write32(info_va + 0x10, 320); // frame_size
            mem.write32(info_va + 0x14, 0);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xC913F7E9, "SceVoice", "sceVoiceGetMuteFlag", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) mem.write8(ctx->r[1], g_voice_mute_all.load());
        ctx->r[0] = 0;
    });
    register_handler(0xDB90EAC4, "SceVoice", "sceVoiceSetMuteFlagAll", [](CPUContext* ctx, PALMemory&) {
        g_voice_mute_all.store(ctx->r[0] ? 1 : 0);
        ctx->r[0] = 0;
    });

    register_handler(0xEDC939E1, "SceLibc", "__aeabi_atexit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x33B83B70, "SceLibc", "__cxa_atexit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xD0310E31, "SceLibc", "__cxa_guard_acquire", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t guard_va = ctx->r[0];
        uint8_t val = mem.read8(guard_va);
        if (val == 0) {
            ctx->r[0] = 1;
        } else {
            ctx->r[0] = 0;
        }
    });

    register_handler(0x4ED1056F, "SceLibc", "__cxa_guard_release", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t guard_va = ctx->r[0];
        mem.write8(guard_va, 1);
        ctx->r[0] = 0;
    });

    register_handler(0xCEF7C575, "SceLibc", "mspace_create", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t base = ctx->r[0];
        size_t capacity = ctx->r[1];
        if (capacity < 0x200000) capacity = 0x200000;
        if (base == 0) {
            base = guest_alloc(capacity, 16, mem);
        } else {
            mem.commit(base, capacity);
        }
        for (uint32_t i = 0; i < 0x100; i += 4) {
            mem.write32(base + i, 0);
        }
        {
            std::lock_guard<std::mutex> lk(g_hle_alloc_mtx);
            SceMspaceArena arena;
            arena.handle = base;
            arena.base = base;
            arena.capacity = capacity;
            arena.cursor = base + 0x100;
            g_mspace_arenas[base] = std::move(arena);
        }
        std::cout << "[SceMspace] mspace_create base=0x" << std::hex << base << " capacity=0x" << capacity << std::dec << "\n";
        ctx->r[0] = base;
    });

    register_handler(0x30CBBC66, "SceLibc", "mspace_destroy", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t msp = ctx->r[0];
        std::lock_guard<std::mutex> lk(g_hle_alloc_mtx);
        g_mspace_arenas.erase(msp);
        ctx->r[0] = 0;
    });

    register_handler(0x3CDFD2A3, "SceLibc", "mspace_free", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t msp = ctx->r[0];
        uint32_t ptr = ctx->r[1];
        if (ptr != 0) {
            std::lock_guard<std::mutex> lk(g_hle_alloc_mtx);
            if (g_mspace_arenas.count(msp)) {
                g_mspace_arenas[msp].free(ptr);
            }
        }
        ctx->r[0] = 0;
    });

    register_handler(0x52F780DD, "SceLibc", "mspace_memalign", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t msp = ctx->r[0];
        uint32_t align = ctx->r[1];
        size_t size = ctx->r[2];
        uint32_t ptr = 0;
        {
            std::lock_guard<std::mutex> lk(g_hle_alloc_mtx);
            if (g_mspace_arenas.count(msp)) {
                ptr = g_mspace_arenas[msp].alloc(size, align);
            } else {
                ptr = guest_alloc(size ? size : 16, align < 16 ? 16 : align, mem);
            }
        }
        ctx->r[0] = ptr;
    });

    register_handler(0xE080B96E, "SceLibc", "mspace_malloc", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t msp = ctx->r[0];
        size_t size = ctx->r[1];
        uint32_t ptr = 0;
        {
            std::lock_guard<std::mutex> lk(g_hle_alloc_mtx);
            if (g_mspace_arenas.count(msp)) {
                ptr = g_mspace_arenas[msp].alloc(size, 16);
            } else {
                ptr = guest_alloc(size ? size : 16, 16, mem);
            }
        }
        static bool trace_sync = (std::getenv("SK_TRACE_SYNC") != nullptr && std::string(std::getenv("SK_TRACE_SYNC")) == "1");
        static int s_zero_sz_log = 0;
        if (trace_sync || (size == 0 && s_zero_sz_log < 5)) {
            if (size == 0) s_zero_sz_log++;
            std::cout << "[SceMspace] mspace_malloc msp=0x" << std::hex << msp << " size=0x" << size << " -> 0x" << ptr << " lr=0x" << ctx->r[14] << std::dec << "\n";
        }
        ctx->r[0] = ptr;
    });

    register_handler(0x8D2A14C4, "SceLibc", "mspace_malloc_stats", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xFA437510, "SceGxm", "sceGxmMapVertexUsseMemory", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t addr = ctx->r[0];
        uint32_t offset_ptr = ctx->r[2];
        if (offset_ptr != 0) {
            mem.write32(offset_ptr, addr & 0xFFFFFF);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x2B528462, "SceGxm", "sceGxmShaderPatcherRegisterProgram", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t patcher = ctx->r[0];
        uint32_t prog_ptr = ctx->r[1];
        uint32_t id_out = ctx->r[2];
        uint32_t id_va = gxm_alloc(0x100, mem);
        mem.write32(id_va, prog_ptr);
        if (id_out != 0) {
            mem.write32(id_out, id_va);
        }
        std::cout << "[SceGxm] ShaderPatcherRegisterProgram prog=0x" << std::hex << prog_ptr << " -> id=0x" << id_va << std::dec << "\n";
        ctx->r[0] = 0;
    });

    register_handler(0xED8B6C69, "SceGxm", "sceGxmProgramCheck", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t prog_va = ctx->r[0];
        if (prog_va < 0x10000) {
            ctx->r[0] = 0x805B0001;
            return;
        }
        uint32_t magic = mem.read32(prog_va);
        uint32_t size = mem.read32(prog_va + 8);
        uint32_t params = mem.read32(prog_va + 0x20);
        std::cout << "[SceGxm] ProgramCheck va=0x" << std::hex << prog_va
                  << " magic=0x" << magic << " size=0x" << size << " params=" << params << std::dec << "\n";
        if (magic != 0x00505847) { // "GXP\0"
            ctx->r[0] = 0x805B0002;
            return;
        }
        ctx->r[0] = 0;
    });

    register_handler(0x277794C4, "SceGxm", "sceGxmProgramFindParameterByName", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t prog_va = ctx->r[0];
        uint32_t name_va = ctx->r[1];
        std::string target_name = read_guest_string(mem, name_va);
        uint32_t res_param_va = 0;

        if (prog_va >= 0x10000 && !target_name.empty()) {
            uint32_t param_count = mem.read32(prog_va + 0x24);
            uint32_t param_offset = mem.read32(prog_va + 0x28);
            uint32_t first_param_va = (prog_va + 0x28) + param_offset;

            for (uint32_t i = 0; i < param_count; ++i) {
                uint32_t param_va = first_param_va + i * 16;
                int32_t name_off = (int32_t)mem.read32(param_va + 0);
                uint32_t param_name_va = param_va + name_off;
                std::string param_name = read_guest_string(mem, param_name_va);
                if (param_name == target_name) {
                    res_param_va = param_va;
                    break;
                }
            }
        }
        std::cout << "[SceGxm] ProgramFindParameterByName name=\"" << target_name << "\" -> param_va=0x" << std::hex << res_param_va << std::dec << "\n";
        ctx->r[0] = res_param_va;
    });

    register_handler(0x633CAA54, "SceGxm", "sceGxmProgramFindParameterBySemantic", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t prog_va = ctx->r[0];
        uint32_t semantic = ctx->r[1];
        uint32_t index = ctx->r[2];
        uint32_t res_param_va = 0;

        if (prog_va >= 0x10000) {
            uint32_t param_count = mem.read32(prog_va + 0x24);
            uint32_t param_offset = mem.read32(prog_va + 0x28);
            uint32_t first_param_va = (prog_va + 0x28) + param_offset;

            for (uint32_t i = 0; i < param_count; ++i) {
                uint32_t param_va = first_param_va + i * 16;
                uint8_t sem = mem.read8(param_va + 6);
                uint8_t sem_idx = mem.read8(param_va + 7);
                if (sem == semantic && sem_idx == index) {
                    res_param_va = param_va;
                    break;
                }
            }
        }
        ctx->r[0] = res_param_va;
    });

    register_handler(0x5C79D59A, "SceGxm", "sceGxmProgramParameterGetResourceIndex", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t param_va = ctx->r[0];
        uint32_t res_idx = 0;
        if (param_va >= 0x10000) {
            res_idx = mem.read32(param_va + 12);
        }
        ctx->r[0] = res_idx;
    });

    register_handler(0xB7BBA6D5, "SceGxm", "sceGxmShaderPatcherCreateVertexProgram", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t prog_id = ctx->r[1];
        uint32_t attrs_va = ctx->r[2];
        uint32_t attr_count = ctx->r[3];
        uint32_t streams_va = mem.read32(ctx->r[13]);
        uint32_t stream_count = mem.read32(ctx->r[13] + 4);
        uint32_t out_ptr = mem.read32(ctx->r[13] + 8);

        uint32_t vert_va = gxm_alloc(0x200, mem);
        uint32_t gxp_va = (prog_id >= 0x10000) ? mem.read32(prog_id) : 0;
        mem.write32(vert_va, prog_id);
        if (out_ptr != 0) {
            mem.write32(out_ptr, vert_va);
        }

        std::vector<GxmAttrDesc> attrs;
        if (attrs_va >= 0x10000 && attr_count <= 32) {
            for (uint32_t i = 0; i < attr_count; ++i) {
                uint32_t a_va = attrs_va + i * 8;
                GxmAttrDesc a;
                a.stream_index = mem.read16(a_va + 0);
                a.offset = mem.read16(a_va + 2);
                a.format = mem.read8(a_va + 4);
                a.component_count = mem.read8(a_va + 5);
                a.reg_index = mem.read16(a_va + 6);
                attrs.push_back(a);
            }
        }
        std::vector<GxmStreamDesc> streams;
        if (streams_va >= 0x10000 && stream_count <= 16) {
            for (uint32_t i = 0; i < stream_count; ++i) {
                uint32_t s_va = streams_va + i * 4;
                GxmStreamDesc s;
                s.stride = mem.read16(s_va + 0);
                s.index_source = mem.read16(s_va + 2);
                streams.push_back(s);
            }
        }
        GPURenderer::instance().register_vertex_program(vert_va, gxp_va, attrs, streams, mem.get_base());
        ctx->r[0] = 0;
    });

    register_handler(0x4ED2E49D, "SceGxm", "sceGxmShaderPatcherCreateFragmentProgram", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t prog_id = ctx->r[1];
        uint32_t blend_info_va = mem.read32(ctx->r[13]);
        uint32_t out_ptr = mem.read32(ctx->r[13] + 8);

        uint32_t frag_va = gxm_alloc(0x200, mem);
        uint32_t gxp_va = (prog_id >= 0x10000) ? mem.read32(prog_id) : 0;
        uint32_t blend_info = (blend_info_va >= 0x10000) ? mem.read32(blend_info_va) : 0;
        mem.write32(frag_va, prog_id);
        if (out_ptr != 0) {
            mem.write32(out_ptr, frag_va);
        }
        GPURenderer::instance().register_fragment_program(frag_va, gxp_va, blend_info, mem.get_base());
        ctx->r[0] = 0;
    });

    register_handler(0xF103AF8A, "SceGxm", "sceGxmShaderPatcherUnregisterProgram", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x5E60B2B3, "SceLibstdcxx", "_ZNSt8ios_base4InitC1Ev", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x65D88619, "SceLibstdcxx", "_ZNSt8ios_base4InitD1Ev", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xABB11CF9, "SceLibstdcxx", "_ZNSt6_WinitC1Ev", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x579C349B, "SceLibstdcxx", "_ZNSt6_WinitD1Ev", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x72293931, "SceLibstdcxx", "_ZdlPv", [=](CPUContext* ctx, PALMemory& mem) {
        guest_free(ctx->r[0]);
        ctx->r[0] = 0;
    });
    register_handler(0x91B0DC47, "SceLibstdcxx", "_ZdaPv", [=](CPUContext* ctx, PALMemory& mem) {
        guest_free(ctx->r[0]);
        ctx->r[0] = 0;
    });
    register_handler(0xF99ED5AC, "SceLibstdcxx", "_Znwj", [=](CPUContext* ctx, PALMemory& mem) {
        size_t size = ctx->r[0];
        ctx->r[0] = guest_alloc(size, 16, mem);
    });
    register_handler(0xE7FB2BF4, "SceLibstdcxx", "_Znaj", [=](CPUContext* ctx, PALMemory& mem) {
        size_t size = ctx->r[0];
        ctx->r[0] = guest_alloc(size, 16, mem);
    });
    register_handler(0x938F2E0E, "SceLibstdcxx", "_Mtx_init", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xEC07EEEA, "SceLibstdcxx", "_Mtx_destroy", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0xB0705E73, "SceLibstdcxx", "_Mtx_lock", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x1C4A8E64, "SceLibstdcxx", "_Mtx_unlock", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x2F6A7265, "SceLibstdcxx", "_ZSt14_Xlength_errorPKc", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x553E56BD, "SceLibstdcxx", "_ZSt14_Xout_of_rangePKc", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xED0F6E25, "SceGxm", "sceGxmColorSurfaceInit", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t surface_va = ctx->r[0];
        uint32_t color_fmt = ctx->r[1];
        uint32_t surf_type = ctx->r[2];
        uint32_t scale_mode = ctx->r[3];
        uint32_t out_reg_size = mem.read32(ctx->r[13] + 0);
        uint32_t width = mem.read32(ctx->r[13] + 4);
        uint32_t height = mem.read32(ctx->r[13] + 8);
        uint32_t stride_px = mem.read32(ctx->r[13] + 12);
        uint32_t data_va = mem.read32(ctx->r[13] + 16);
        if (surface_va >= 0x10000) {
            uint32_t flags = (scale_mode == 1) ? 2u : 0u;
            mem.write32(surface_va + 0x00, flags);
            mem.write32(surface_va + 0x04, width);
            mem.write32(surface_va + 0x08, height);
            mem.write32(surface_va + 0x0C, stride_px);
            mem.write32(surface_va + 0x10, data_va);
            mem.write32(surface_va + 0x14, color_fmt);
            mem.write32(surface_va + 0x18, surf_type);
            mem.write32(surface_va + 0x1C, out_reg_size);
        }
        ctx->r[0] = 0;
    });

    register_handler(0xCA9D41D1, "SceGxm", "sceGxmDepthStencilSurfaceInit", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    auto init_gxm_texture = [](PALMemory& mem, uint32_t tex_va, uint32_t data_va, uint32_t tex_fmt, uint32_t w, uint32_t h, uint32_t stride, uint32_t tex_type) {
        if (tex_va < 0x10000) return;
        uint32_t cw0 = ((tex_fmt & 0x80000000u) >> 31) << 31;
        uint32_t wh_bits = 0;
        if (tex_type == 0x00000000u || tex_type == 0x40000000u) { // SWIZZLED or CUBE
            uint32_t wb2 = 0, hb2 = 0;
            while ((1u << wb2) < w && wb2 < 15) wb2++;
            while ((1u << hb2) < h && hb2 < 15) hb2++;
            wh_bits = ((wb2 & 0xFu) << 16) | (hb2 & 0xFu);
        } else {
            uint32_t w_enc = (w > 0) ? (w - 1) : 0;
            uint32_t h_enc = (h > 0) ? (h - 1) : 0;
            wh_bits = ((w_enc & 0xFFFu) << 12) | (h_enc & 0xFFFu);
        }
        uint32_t cw1 = (tex_type & 0xE0000000u) | (tex_fmt & 0x1F000000u) | wh_bits;
        uint32_t cw2 = (data_va & 0xFFFFFFFCu);
        uint32_t cw3 = ((tex_fmt & 0x00007000u) << 16);
        mem.write32(tex_va + 0, cw0);
        mem.write32(tex_va + 4, cw1);
        mem.write32(tex_va + 8, cw2);
        mem.write32(tex_va + 12, cw3);
        bool is_linear = (tex_type == 0x60000000u || tex_type == 0xC0000000u);
        GPURenderer::instance().register_texture(tex_va, data_va, w, h, stride, tex_fmt, tex_type, is_linear);
    };

    register_handler(0x6679BEF0, "SceGxm", "sceGxmTextureInitLinearStrided", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        uint32_t stride = mem.read32(ctx->r[13] + 4);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, stride, 0xC0000000u);
        ctx->r[0] = 0;
    });

    register_handler(0x4811AECB, "SceGxm", "sceGxmTextureInitLinear", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0x60000000u);
        ctx->r[0] = 0;
    });

    register_handler(0xE6F0DB27, "SceGxm", "sceGxmTextureInitTiled", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0x80000000u);
        ctx->r[0] = 0;
    });

    register_handler(0xD572D547, "SceGxm", "sceGxmTextureInitSwizzled", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0x00000000u);
        ctx->r[0] = 0;
    });

    register_handler(0x11DC8DC9, "SceGxm", "sceGxmTextureInitCube", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0x40000000u);
        ctx->r[0] = 0;
    });

    register_handler(0x5DBFBA2C, "SceGxm", "sceGxmTextureInitSwizzledArbitrary", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0xA0000000u);
        ctx->r[0] = 0;
    });

    register_handler(0xE3DF5E3B, "SceGxm", "sceGxmTextureInitCubeArbitrary", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t data_va = ctx->r[1];
        uint32_t fmt = ctx->r[2];
        uint32_t w = ctx->r[3];
        uint32_t h = mem.read32(ctx->r[13]);
        init_gxm_texture(mem, tex_va, data_va, fmt, w, h, 0, 0xE0000000u);
        ctx->r[0] = 0;
    });

    register_handler(0x12AAA7AF, "SceGxm", "sceGxmDepthStencilSurfaceSetForceStoreMode", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xAE7FBB51, "SceGxm", "sceGxmTextureGetMagFilter", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x920666C6, "SceGxm", "sceGxmTextureGetMinFilter", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x2AE22788, "SceGxm", "sceGxmTextureGetUAddrMode", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        ctx->r[0] = (tex_va >= 0x10000) ? ((mem.read32(tex_va + 0) >> 6) & 0x7u) : 0;
    });

    register_handler(0x46136CA9, "SceGxm", "sceGxmTextureGetVAddrMode", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        ctx->r[0] = (tex_va >= 0x10000) ? ((mem.read32(tex_va + 0) >> 3) & 0x7u) : 0;
    });

    register_handler(0xF65D4917, "SceGxm", "sceGxmTextureGetType", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        ctx->r[0] = (tex_va >= 0x10000) ? (mem.read32(tex_va + 4) & 0xE0000000u) : 0;
    });

    register_handler(0xE868D2B3, "SceGxm", "sceGxmTextureGetFormat", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        if (tex_va >= 0x10000) {
            uint32_t w0 = mem.read32(tex_va + 0);
            uint32_t w1 = mem.read32(tex_va + 4);
            uint32_t w3 = mem.read32(tex_va + 12);
            ctx->r[0] = (w0 & 0x80000000u) | (w1 & 0x1F000000u) | ((w3 >> 16) & 0x00007000u);
        } else {
            ctx->r[0] = 0;
        }
    });

    register_handler(0x126A3EB3, "SceGxm", "sceGxmTextureGetWidth", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        if (tex_va >= 0x10000) {
            uint32_t w1 = mem.read32(tex_va + 4);
            uint32_t tex_type = w1 & 0xE0000000u;
            if (tex_type == 0x00000000u || tex_type == 0x40000000u) {
                ctx->r[0] = 1u << ((w1 >> 16) & 0xFu);
            } else {
                ctx->r[0] = ((w1 >> 12) & 0xFFFu) + 1;
            }
        } else {
            ctx->r[0] = 0;
        }
    });

    register_handler(0x5420A086, "SceGxm", "sceGxmTextureGetHeight", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        if (tex_va >= 0x10000) {
            uint32_t w1 = mem.read32(tex_va + 4);
            uint32_t tex_type = w1 & 0xE0000000u;
            if (tex_type == 0x00000000u || tex_type == 0x40000000u) {
                ctx->r[0] = 1u << (w1 & 0xFu);
            } else {
                ctx->r[0] = (w1 & 0xFFFu) + 1;
            }
        } else {
            ctx->r[0] = 0;
        }
    });

    register_handler(0x5341BD46, "SceGxm", "sceGxmTextureGetData", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        ctx->r[0] = (tex_va >= 0x10000) ? (mem.read32(tex_va + 8) & 0xFFFFFFFCu) : 0;
    });

    register_handler(0xFA695FD7, "SceGxm", "sceGxmTextureSetMagFilter", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x416764E3, "SceGxm", "sceGxmTextureSetMinFilter", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x1CA9FE0B, "SceGxm", "sceGxmTextureSetMipFilter", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x4281763E, "SceGxm", "sceGxmTextureSetUAddrMode", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t mode = ctx->r[1] & 0x7u;
        if (tex_va >= 0x10000) {
            uint32_t w0 = mem.read32(tex_va + 0);
            w0 = (w0 & ~(0x7u << 6)) | (mode << 6);
            mem.write32(tex_va + 0, w0);
            GPURenderer::instance().set_texture_addr_mode(tex_va, false, mode);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x126CDAA3, "SceGxm", "sceGxmTextureSetVAddrMode", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t mode = ctx->r[1] & 0x7u;
        if (tex_va >= 0x10000) {
            uint32_t w0 = mem.read32(tex_va + 0);
            w0 = (w0 & ~(0x7u << 3)) | (mode << 3);
            mem.write32(tex_va + 0, w0);
            GPURenderer::instance().set_texture_addr_mode(tex_va, true, mode);
        }
        ctx->r[0] = 0;
    });

    register_handler(0xDD6AABFA, "SceGxm", "sceGxmTextureSetPalette", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_va = ctx->r[0];
        uint32_t pal_va = ctx->r[1];
        if (tex_va >= 0x10000) {
            uint32_t w3 = mem.read32(tex_va + 12);
            w3 = (w3 & 0xFC000000u) | ((pal_va >> 6) & 0x03FFFFFFu);
            mem.write32(tex_va + 12, w3);
        }
        GPURenderer::instance().set_texture_palette(tex_va, pal_va);
        ctx->r[0] = 0;
    });

    register_handler(0x14BD831F, "SceGxm", "sceGxmSetFrontDepthFunc", [](CPUContext* ctx, PALMemory& mem) {
        GPURenderer::instance().set_depth_func(ctx->r[1]);
        ctx->r[0] = 0;
    });

    register_handler(0xB042A4D2, "SceGxm", "sceGxmSetBackDepthFunc", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xF32CBF34, "SceGxm", "sceGxmSetFrontDepthWriteEnable", [](CPUContext* ctx, PALMemory& mem) {
        GPURenderer::instance().set_depth_write(ctx->r[1]);
        ctx->r[0] = 0;
    });

    register_handler(0xC18B706B, "SceGxm", "sceGxmSetBackDepthWriteEnable", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xFD93209D, "SceGxm", "sceGxmSetFrontPolygonMode", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x06752183, "SceGxm", "sceGxmSetFrontPointLineWidth", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xB8645A9A, "SceGxm", "sceGxmSetFrontStencilFunc", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t func  = ctx->r[1];
        uint32_t sfail = ctx->r[2];
        uint32_t dfail = ctx->r[3];
        uint32_t dpass = mem.read32(ctx->r[13] + 0);
        uint8_t  cmask = static_cast<uint8_t>(mem.read32(ctx->r[13] + 4) & 0xFFu);
        uint8_t  wmask = static_cast<uint8_t>(mem.read32(ctx->r[13] + 8) & 0xFFu);
        GPURenderer::instance().set_stencil_func(func, sfail, dfail, dpass, cmask, wmask);
        ctx->r[0] = 0;
    });

    register_handler(0x1A68C8D2, "SceGxm", "sceGxmSetBackStencilFunc", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xE1CA72AE, "SceGxm", "sceGxmSetCullMode", [](CPUContext* ctx, PALMemory& mem) {
        GPURenderer::instance().set_cull_mode(ctx->r[1]);
        ctx->r[0] = 0;
    });

    register_handler(0x3EB3380B, "SceGxm", "sceGxmSetViewport", [](CPUContext* ctx, PALMemory& mem) {
        float xOffset = ctx->vfp.s[0];
        float xScale  = ctx->vfp.s[1];
        float yOffset = ctx->vfp.s[2];
        float yScale  = ctx->vfp.s[3];
        float zOffset = ctx->vfp.s[4];
        float zScale  = ctx->vfp.s[5];
        float vx = xOffset - std::fabs(xScale);
        float vy = yOffset - std::fabs(yScale);
        float vw = std::fabs(xScale) * 2.0f;
        float vh = std::fabs(yScale) * 2.0f;
        if (vw > 0.0f && vh > 0.0f && vw <= 2048.0f && vh <= 2048.0f) {
            GPURenderer::instance().set_viewport(vx, vy, vw, vh, zOffset, zScale);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x70C86868, "SceGxm", "sceGxmSetRegionClip", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t mode = ctx->r[1];
        uint32_t xMin = ctx->r[2];
        uint32_t yMin = ctx->r[3];
        uint32_t xMax = mem.read32(ctx->r[13]);
        uint32_t yMax = mem.read32(ctx->r[13] + 4);
        if (mode == 0) { // SCE_GXM_REGION_CLIP_NONE
            GPURenderer::instance().set_region_clip(0, 0, 960, 544);
        } else {
            GPURenderer::instance().set_region_clip(xMin, yMin, xMax + 1, yMax + 1);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x575958A8, "SceGxm", "sceGxmSetFrontFragmentProgramEnable", [](CPUContext* ctx, PALMemory& mem) {
        // SCE_GXM_FRAGMENT_PROGRAM_ENABLED = 0x00000000, DISABLED = 0x00200000
        GPURenderer::instance().set_fragment_program_enable(ctx->r[1] == 0);
        ctx->r[0] = 0;
    });

    register_handler(0x31FF8ABD, "SceGxm", "sceGxmSetVertexProgram", [](CPUContext* ctx, PALMemory& mem) {
        static std::unordered_map<uint32_t, bool> s_vp_seen;
        if (!s_vp_seen[ctx->r[1]]) {
            s_vp_seen[ctx->r[1]] = true;
            std::cout << "[SceGxmDBG] SetVertexProgram UNIQUE ctx=0x" << std::hex << ctx->r[0]
                      << " prog=0x" << ctx->r[1] << " lr=0x" << ctx->r[14] << std::dec << "\n";
        }
        GPURenderer::instance().set_vertex_program(ctx->r[1]);
        ctx->r[0] = 0;
    });

    register_handler(0xAD2F48D9, "SceGxm", "sceGxmSetFragmentProgram", [](CPUContext* ctx, PALMemory& mem) {
        static std::unordered_map<uint32_t, bool> s_fp_seen;
        if (!s_fp_seen[ctx->r[1]]) {
            s_fp_seen[ctx->r[1]] = true;
            std::cout << "[SceGxm] SetFragmentProgram UNIQUE ctx=0x" << std::hex << ctx->r[0]
                      << " fprog=0x" << ctx->r[1] << " lr=0x" << ctx->r[14] << std::dec << "\n";
        }
        GPURenderer::instance().set_fragment_program(ctx->r[1]);
        ctx->r[0] = 0;
    });

    register_handler(0x895DF2E9, "SceGxm", "sceGxmSetVertexStream", [](CPUContext* ctx, PALMemory& mem) {
        static int s_vs_dbg = 0;
        if (s_vs_dbg < 5) {
            s_vs_dbg++;
            std::cout << "[SceGxmDBG] SetVertexStream ctx=0x" << std::hex << ctx->r[0] << " idx=" << ctx->r[1] << " data=0x" << ctx->r[2] << std::dec << "\n";
        }
        GPURenderer::instance().set_vertex_stream(ctx->r[1], ctx->r[2]);
        ctx->r[0] = 0;
    });

    register_handler(0x29C34DF5, "SceGxm", "sceGxmSetFragmentTexture", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tex_idx = ctx->r[1];
        uint32_t tex_va = ctx->r[2];
        static int s_ft_log = 0;
        if (s_ft_log < 5) {
            s_ft_log++;
            uint32_t gdev = mem.read32(0x81b60744);
            uint32_t vt = (gdev >= 0x10000) ? mem.read32(gdev) : 0;
            uint32_t vt_c = (vt >= 0x10000) ? mem.read32(vt + 0xc) : 0;
            std::cout << "[SceGxm] SetFragmentTexture ctx=0x" << std::hex << ctx->r[0]
                      << " idx=" << std::dec << tex_idx << " tex=0x" << std::hex << tex_va
                      << " lr=0x" << ctx->r[14] << " gdev=0x" << gdev << " vt=0x" << vt << " vt[0xc]=0x" << vt_c << std::dec << "\n";
        }
        if (tex_va >= 0x10000) {
            uint32_t w0 = mem.read32(tex_va + 0);
            uint32_t w1 = mem.read32(tex_va + 4);
            uint32_t w2 = mem.read32(tex_va + 8);
            uint32_t w3 = mem.read32(tex_va + 12);
            uint32_t tex_type = w1 & 0xE0000000u;
            uint32_t tex_fmt = (w0 & 0x80000000u) | (w1 & 0x1F000000u) | ((w3 >> 16) & 0x00007000u);
            uint32_t w = 0, h = 0;
            if (tex_type == 0x00000000u || tex_type == 0x40000000u) { // SWIZZLED / CUBE
                w = 1u << ((w1 >> 16) & 0xFu);
                h = 1u << (w1 & 0xFu);
            } else {
                w = ((w1 >> 12) & 0xFFFu) + 1;
                h = (w1 & 0xFFFu) + 1;
            }
            uint32_t data_va = w2 & 0xFFFFFFFCu;
            uint32_t pal_va = (w3 & 0x03FFFFFFu) << 6;
            static const bool s_debug_gpu = (std::getenv("SK_DEBUG_GPU") != nullptr && std::string(std::getenv("SK_DEBUG_GPU")) == "1");
            if (s_debug_gpu) {
                static std::unordered_map<uint32_t, bool> s_tex_raw_logged;
                if (!s_tex_raw_logged[tex_va]) {
                    s_tex_raw_logged[tex_va] = true;
                    std::cout << "[TEX-RAW] va=0x" << std::hex << tex_va
                              << " w0=0x" << w0 << " w1=0x" << w1 << " w2=0x" << w2 << " w3=0x" << w3
                              << " -> type=0x" << tex_type << " fmt=0x" << tex_fmt
                              << " " << std::dec << w << "x" << h
                              << " data=0x" << std::hex << data_va << " pal=0x" << pal_va << std::dec << "\n";
                }
            }
            GPURenderer::instance().register_texture(tex_va, data_va, w, h, 0, tex_fmt, tex_type, false);
            GPURenderer::instance().set_texture_addr_mode(tex_va, false, (w0 >> 6) & 0x7u);
            GPURenderer::instance().set_texture_addr_mode(tex_va, true, (w0 >> 3) & 0x7u);
            if (pal_va >= 0x10000) {
                GPURenderer::instance().set_texture_palette(tex_va, pal_va);
            }
        }
        GPURenderer::instance().set_fragment_texture(tex_idx, tex_va);
        ctx->r[0] = 0;
    });

    register_handler(0x9EB4380F, "SceGxm", "sceGxmSetVertexTexture", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x65DD0C84, "SceGxm", "sceGxmSetUniformDataF", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ubuf_va = ctx->r[0];
        uint32_t param_va = ctx->r[1];
        uint32_t comp_off = ctx->r[2];
        uint32_t comp_cnt = ctx->r[3];
        uint32_t src_va = mem.read32(ctx->r[13]);
        if (ubuf_va >= 0x10000 && param_va >= 0x10000 && src_va >= 0x10000 && comp_cnt > 0 && comp_cnt <= 4096) {
            uint32_t res_idx = mem.read32(param_va + 12);
            uint32_t dst_va = ubuf_va + (res_idx + comp_off) * 4;
            size_t nbytes = static_cast<size_t>(comp_cnt) * 4;
            if (!mem.is_invalid_range(src_va, nbytes) && !mem.is_invalid_range(dst_va, nbytes)) {
                std::memmove(mem.get_base() + dst_va, mem.get_base() + src_va, nbytes);
            }
        }
        ctx->r[0] = 0;
    });

    register_handler(0x9E047218, "SceGxm", "sceGxmSetVertexUniformBuffer", [](CPUContext* ctx, PALMemory&) {
        GPURenderer::instance().set_vertex_uniform_buffer_slot(ctx->r[1], ctx->r[2]);
        ctx->r[0] = 0;
    });

    register_handler(0x285B7B85, "SceGxm", "sceGxmSetFragmentUniformBuffer", [](CPUContext* ctx, PALMemory&) {
        GPURenderer::instance().set_fragment_uniform_buffer_slot(ctx->r[1], ctx->r[2]);
        ctx->r[0] = 0;
    });

    static uint32_t g_v_ubuf_va = 0;
    static uint32_t g_f_ubuf_va = 0;

    register_handler(0x97118913, "SceGxm", "sceGxmReserveVertexDefaultUniformBuffer", [=](CPUContext* ctx, PALMemory& mem) {
        if (g_v_ubuf_va == 0) {
            g_v_ubuf_va = gxm_alloc(0x10000, mem);
            std::memset(mem.get_base() + g_v_ubuf_va, 0, 0x10000);
        } else {
            std::memset(mem.get_base() + g_v_ubuf_va, 0, 0x1000);
        }
        if (ctx->r[1] != 0) {
            mem.write32(ctx->r[1], g_v_ubuf_va);
        }
        GPURenderer::instance().set_vertex_uniform_buffer(g_v_ubuf_va);
        ctx->r[0] = 0;
    });

    register_handler(0x7B1FABB6, "SceGxm", "sceGxmReserveFragmentDefaultUniformBuffer", [=](CPUContext* ctx, PALMemory& mem) {
        if (g_f_ubuf_va == 0) {
            g_f_ubuf_va = gxm_alloc(0x10000, mem);
            std::memset(mem.get_base() + g_f_ubuf_va, 0, 0x10000);
        } else {
            std::memset(mem.get_base() + g_f_ubuf_va, 0, 0x400);
        }
        if (ctx->r[1] != 0) {
            mem.write32(ctx->r[1], g_f_ubuf_va);
        }
        GPURenderer::instance().set_fragment_uniform_buffer(g_f_ubuf_va);
        ctx->r[0] = 0;
    });

    register_handler(0xBC059AFC, "SceGxm", "sceGxmDraw", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t gxm_ctx = ctx->r[0];
        uint32_t prim_type = ctx->r[1];
        uint32_t index_type = ctx->r[2];
        uint32_t index_data_va = ctx->r[3];
        uint32_t index_count = mem.read32(ctx->r[13]);
        static std::unordered_map<uint32_t, bool> s_draw_lr_seen;
        if (!s_draw_lr_seen[ctx->r[14]]) {
            s_draw_lr_seen[ctx->r[14]] = true;
            std::cout << "[SceGxmDBG] Draw UNIQUE LR=0x" << std::hex << ctx->r[14]
                      << " prim=0x" << prim_type << " cnt=" << std::dec << index_count << "\n";
        }
        static int s_draw_dbg = 0;
        if (s_draw_dbg < 3) {
            s_draw_dbg++;
            uint32_t obj744 = mem.read32(0x81b60744);
            uint32_t vt744 = (obj744 >= 0x10000) ? mem.read32(obj744) : 0;
            uint32_t fn_c = (vt744 >= 0x10000) ? mem.read32(vt744 + 0xc) : 0;
            uint32_t idx730 = mem.read32(0x81b60730);
            uint32_t elem = 0x81b6074c + idx730 * 0x128;
            uint32_t vt_elem = mem.read32(elem);
            uint32_t fn3c = (vt_elem >= 0x10000) ? mem.read32(vt_elem + 0x3c) : 0;
            std::cout << "[SceGxmDBG] Draw #" << s_draw_dbg
                      << " ctx=0x" << std::hex << gxm_ctx
                      << " prim=0x" << prim_type
                      << " idxType=0x" << index_type
                      << " idxData=0x" << index_data_va
                      << " cnt=" << std::dec << index_count
                      << " LR=0x" << std::hex << ctx->r[14]
                      << " [0x81b60748]=0x" << mem.read32(0x81b60748)
                      << " [0x81b60744]=0x" << obj744
                      << " vt=0x" << vt744
                      << " fn_c=0x" << fn_c
                      << " idx730=" << std::dec << idx730
                      << " elem=0x" << std::hex << elem
                      << " vt_elem=0x" << vt_elem
                      << " fn3c=0x" << fn3c << std::dec << "\n";
        }
        GPURenderer::instance().draw(prim_type, index_type, index_data_va, index_count, mem.get_base());
        ctx->r[0] = 0;
    });

    register_handler(0x3D25FCE9, "SceGxm", "sceGxmPadHeartbeat", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x3B0AE9A9, "SceNpManager", "sceNpCheckCallback", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x8734FF4E, "SceGxm", "sceGxmBeginScene", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t color_surf_va = mem.read32(ctx->r[13] + 8);
        uint32_t depth_surf_va = mem.read32(ctx->r[13] + 12);
        uint32_t data_va = 0, w = 0, h = 0;
        bool is_depth_only = false;
        if (color_surf_va >= 0x10000) {
            uint32_t flags = mem.read32(color_surf_va + 0x00);
            if ((flags & 1u) == 0) {
                w = mem.read32(color_surf_va + 0x04);
                h = mem.read32(color_surf_va + 0x08);
                data_va = mem.read32(color_surf_va + 0x10);
            }
        }
        if (data_va == 0 && depth_surf_va >= 0x10000) {
            uint32_t d_va = mem.read32(depth_surf_va + 0x08);
#if defined(__SWITCH__)
            data_va = (d_va >= 0x10000) ? d_va : 0x7FFF0000u;
#else
            data_va = (d_va >= 0x10000) ? d_va : 0x5FFF0000u;
#endif
            w = 512;
            h = 512;
            is_depth_only = true;
        }
        GPURenderer::instance().begin_scene(data_va, w, h, is_depth_only);
        ctx->r[0] = 0;
    });

    register_handler(0x0B94C50A, "SceGxm", "sceGxmDestroyRenderTarget", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x828C68E8, "SceGxm", "sceGxmUnmapMemory", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0xFE300E2F, "SceGxm", "sceGxmEndScene", [](CPUContext* ctx, PALMemory& mem) {
        GPURenderer::instance().end_scene();
        ctx->r[0] = 0;
    });

    register_handler(0x7A410B64, "SceDisplayUser", "sceDisplaySetFrameBuf", [](CPUContext* ctx, PALMemory& mem) {
        // Present & pace frame N. CpuFunc stays deferred until GpuFunc completes its post-swap
        // bookkeeping & internal frame limiter (0x812260be) and signals EventFlag bit 0x10,
        // ensuring zero CpuFunc/GpuFunc race AND a rock-steady delta-time (0x81b609f0)!
        GPURenderer::instance().swap_buffers();

        static const bool s_perf_trace = (std::getenv("SK_PERF_TRACE") != nullptr && std::string(std::getenv("SK_PERF_TRACE")) == "1");
        if (s_perf_trace) {
            static auto s_prev_frame = std::chrono::steady_clock::now();
            static auto s_last_report = s_prev_frame;
            static uint64_t s_prev_ult = 0;
            static uint32_t s_frames = 0;
            static double s_ms_min = 1e9, s_ms_max = 0.0, s_ms_sum = 0.0;
            static float s_dt_min = 1e9f, s_dt_max = 0.0f, s_dt_sum = 0.0f;
            auto now = std::chrono::steady_clock::now();
            double fms = std::chrono::duration<double, std::milli>(now - s_prev_frame).count();
            s_prev_frame = now;
            float dt_frames = u32_to_float(mem.read32(0x81b609f0));
            s_frames++;
            if (fms < s_ms_min) s_ms_min = fms;
            if (fms > s_ms_max) s_ms_max = fms;
            s_ms_sum += fms;
            if (dt_frames < s_dt_min) s_dt_min = dt_frames;
            if (dt_frames > s_dt_max) s_dt_max = dt_frames;
            s_dt_sum += dt_frames;
            double rep_ms = std::chrono::duration<double, std::milli>(now - s_last_report).count();
            if (rep_ms >= 1000.0 && s_frames > 0) {
                uint64_t cur_ult = g_ult_jobs_submitted.load(std::memory_order_relaxed);
                uint32_t fps_mode = mem.read32(0x81b609d8);
                int32_t game_fps = static_cast<int32_t>(mem.read32(0x81b609dc));
                float scale = u32_to_float(mem.read32(0x81b609e0));
                std::cout << "[PERF] fps=" << s_frames
                          << " frame_ms(min/avg/max)=" << std::fixed << std::setprecision(1)
                          << s_ms_min << "/" << (s_ms_sum / s_frames) << "/" << s_ms_max
                          << " dt_frames(min/avg/max)=" << std::setprecision(2)
                          << s_dt_min << "/" << (s_dt_sum / s_frames) << "/" << s_dt_max
                          << " mode=" << fps_mode << " game_fps=" << game_fps << " scale=" << scale
                          << " ult_jobs/s=" << (cur_ult - s_prev_ult) << std::defaultfloat << "\n";
                s_prev_ult = cur_ult;
                s_frames = 0;
                s_ms_min = 1e9; s_ms_max = 0.0; s_ms_sum = 0.0;
                s_dt_min = 1e9f; s_dt_max = 0.0f; s_dt_sum = 0.0f;
                s_last_report = now;
            }
        }
        ctx->r[0] = 0;
    });

    register_handler(0xEC5C26B5, "SceGxm", "sceGxmDisplayQueueAddEntry", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t old_buf = ctx->r[0];
        uint32_t new_buf = ctx->r[1];
        uint32_t cb_data = ctx->r[2];
        static bool trace_gxm = (std::getenv("SK_TRACE_GXM") != nullptr && std::string(std::getenv("SK_TRACE_GXM")) == "1");
        if (trace_gxm) {
            std::cout << "[SceGxm] DisplayQueueAddEntry old=0x" << std::hex << old_buf
                      << " new=0x" << new_buf << " cbData=0x" << cb_data << std::dec << "\n";
        }

        if (g_display_queue_cb != 0) {
            // Sync the game engine's internal FPS mode (0x81b609d8: 1=30fps, 0=60fps, 4=unlocked)
            // with the user's configured FPS limit & VSync setting (F1 menu / F5 / sk_config.json).
            {
                uint32_t fps_cap = GPURenderer::instance().get_fps_limit();
                bool vsync_on = GPURenderer::instance().get_vsync();
                uint32_t engine_mode = 4u; // Unlocked (paced by GPURenderer or VSync)
                if (fps_cap == 30) {
                    engine_mode = 1u;      // Native 30 FPS (vcount=2 in sceDisplayWaitSetFrameBufMulti)
                } else if (fps_cap == 60 && !vsync_on) {
                    engine_mode = 0u;      // Native 60 FPS (vcount=1 in sceDisplayWaitSetFrameBufMulti)
                }
                mem.write32(0x81b609d8, engine_mode);
            }
            uint32_t guest_cb_data = cb_data;
            if (g_display_queue_cb_size > 0 && cb_data != 0) {
                static uint32_t s_cb_buf = 0;
                static uint32_t s_cb_buf_size = 0;
                if (s_cb_buf == 0 || s_cb_buf_size < g_display_queue_cb_size) {
                    s_cb_buf = guest_alloc(g_display_queue_cb_size, 16, mem);
                    s_cb_buf_size = g_display_queue_cb_size;
                }
                guest_cb_data = s_cb_buf;
                std::vector<uint8_t> cbuf(g_display_queue_cb_size);
                mem.read_bytes(cb_data, cbuf.data(), g_display_queue_cb_size);
                mem.write_bytes(guest_cb_data, cbuf.data(), g_display_queue_cb_size);
            }
            auto fn_ptr = lookup_lifted_function(g_display_queue_cb & ~1u);
            if (fn_ptr) {
                CPUContext cb_ctx = *ctx;
                cb_ctx.r[0] = guest_cb_data;
                fn_ptr(&cb_ctx, mem);
            }
        }
        ctx->r[0] = 0;
    });

    register_handler(0xC61E34FC, "SceGxm", "sceGxmMapMemory", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x008402C6, "SceGxm", "sceGxmMapFragmentUsseMemory", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t usse_ptr = ctx->r[2];
        if (usse_ptr != 0) {
            mem.write32(usse_ptr, 0x10000);
        }
        ctx->r[0] = 0;
    });

    register_handler(0xB291C959, "SceGxm", "sceGxmGetRenderTargetMemSize", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t hostMemSize_ptr = ctx->r[1];
        if (hostMemSize_ptr != 0) {
            mem.write32(hostMemSize_ptr, 0x20000);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x9423560C, "SceDisplay", "sceDisplayWaitSetFrameBuf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });
    register_handler(0x7D9864A8, "SceDisplay", "sceDisplayWaitSetFrameBufMulti", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t vcount = ctx->r[0];
        if (vcount == 0) vcount = 1;
        if (vcount > 4) vcount = 4;
        // Pace presentation BEFORE sceDisplaySetFrameBuf (swap_buffers) so every frame hits the
        // screen at a rock-steady cadence (e.g. 33.334ms for vcount=2 / 30 FPS) regardless of
        // variable enemy draw times, AND so GpuFunc's post-swap limiter (0x812260be) exits immediately!
        static bool s_vblank_init = false;
        static std::chrono::steady_clock::time_point s_next_vblank;
        auto period = std::chrono::microseconds(static_cast<int64_t>(vcount) * 16667);
        auto now = std::chrono::steady_clock::now();
        if (!s_vblank_init) {
            s_next_vblank = now + period;
            s_vblank_init = true;
        } else if (now < s_next_vblank) {
            auto sleep_margin = std::chrono::microseconds(1500);
            if (s_next_vblank - now > sleep_margin) {
                std::this_thread::sleep_until(s_next_vblank - sleep_margin);
            }
            while (std::chrono::steady_clock::now() < s_next_vblank) {
                std::this_thread::yield();
            }
            s_next_vblank += period;
        } else {
            // Missed target (heavy spike): re-anchor to now so the next frame aligns with 0x812260be
            s_next_vblank = now + period;
        }
        ctx->r[0] = 0;
    });

    static uint32_t g_ctrl_buttons = 0;

    register_handler(0xA497B150, "SceCtrl", "sceCtrlSetSamplingMode", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x67E7AB83, "SceCtrl", "sceCtrlReadBufferPositive", [](CPUContext* ctx, PALMemory& mem) {
        GxmCtrlState ctrl_st;
        GPURenderer::instance().poll_ctrl_state(ctrl_st);
        static bool s_auto_press = (std::getenv("SK_AUTO_PRESS") != nullptr && std::string(std::getenv("SK_AUTO_PRESS")) == "1");
        static std::atomic<uint32_t> s_ctrl_poll_cnt{0};
        static std::atomic<bool> s_boot_skip_done{false};
        uint32_t poll_n = ++s_ctrl_poll_cnt;
        uint32_t buttons = ctrl_st.buttons;
        if (!s_boot_skip_done.load(std::memory_order_relaxed)) {
            if (buttons != 0 || poll_n >= 400 || GPURenderer::instance().is_title_reached()) {
                s_boot_skip_done.store(true, std::memory_order_release);
            } else if (poll_n >= 4 && (poll_n % 6) < 2) {
                // Skip startup brand logos automatically until the title screen renders
                buttons |= 0x00004008u; // SCE_CTRL_CROSS | SCE_CTRL_START
            }
        }
        if (s_auto_press && ((poll_n >= 140 && poll_n <= 148) ||
                             (poll_n >= 210 && poll_n <= 218) ||
                             (poll_n >= 280 && poll_n <= 288) ||
                             (poll_n >= 420 && (poll_n % 90) < 6))) {
            buttons |= 0x00004008u; // SCE_CTRL_CROSS | SCE_CTRL_START
        }
        uint32_t pad_ptr = ctx->r[1];
        uint32_t count = ctx->r[2];
        if (count == 0) count = 1;
        if (pad_ptr != 0) {
            uint64_t ts = g_vclock.get();
            for (uint32_t i = 0; i < count; ++i) {
                uint32_t entry = pad_ptr + i * 32;
                mem.write32(entry + 0, static_cast<uint32_t>(ts & 0xFFFFFFFF));
                mem.write32(entry + 4, static_cast<uint32_t>(ts >> 32));
                mem.write32(entry + 8, buttons);
                mem.write8(entry + 12, ctrl_st.lx); // lx
                mem.write8(entry + 13, ctrl_st.ly); // ly
                mem.write8(entry + 14, ctrl_st.rx); // rx
                mem.write8(entry + 15, ctrl_st.ry); // ry
                mem.write32(entry + 16, 0);
                mem.write32(entry + 20, 0);
                mem.write32(entry + 24, 0);
                mem.write32(entry + 28, 0);
            }
        }
        ctx->r[0] = count;
    });

    // SceAudio (SDL2 Audio Device 48kHz stereo S16)
    struct AudioPortState {
        SDL_AudioDeviceID dev = 0;
        uint32_t len = 256;
        uint32_t freq = 48000;
        int channels = 2;
    };
    static std::unordered_map<int, AudioPortState> g_audio_ports;
    static std::mutex g_audio_mtx;
    static int g_next_audio_port = 1;

    register_handler(0x5BC341E4, "SceAudio", "sceAudioOutOpenPort", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t type = ctx->r[0];
        uint32_t len = ctx->r[1];
        uint32_t freq = ctx->r[2];
        uint32_t mode = ctx->r[3];
        if (freq == 0) freq = 48000;
        if (len == 0) len = 256;
        int channels = (mode == 0) ? 1 : 2; // SCE_AUDIO_OUT_MODE_MONO=0, STEREO=1

        if ((SDL_WasInit(SDL_INIT_AUDIO) & SDL_INIT_AUDIO) == 0) {
            SDL_InitSubSystem(SDL_INIT_AUDIO);
        }

        SDL_AudioSpec want{}, have{};
        want.freq = static_cast<int>(freq);
        want.format = AUDIO_S16LSB;
        want.channels = static_cast<Uint8>(channels);
        want.samples = 1024;
        want.callback = nullptr;

        SDL_AudioDeviceID dev = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (dev != 0) {
            SDL_PauseAudioDevice(dev, 0);
        }
        std::lock_guard<std::mutex> lk(g_audio_mtx);
        int port = g_next_audio_port++;
        g_audio_ports[port] = AudioPortState{dev, len, freq, channels};
        std::cout << "[SceAudio] OpenPort type=" << type << " len=" << len << " freq=" << freq
                  << " ch=" << channels << " -> port=" << port << " (sdl_dev=" << dev << ")\n";
        ctx->r[0] = port;
    });

    register_handler(0x02DB3F5F, "SceAudio", "sceAudioOutOutput", [](CPUContext* ctx, PALMemory& mem) {
        int port = static_cast<int>(ctx->r[0]);
        uint32_t buf_va = ctx->r[1];
        AudioPortState st;
        {
            std::lock_guard<std::mutex> lk(g_audio_mtx);
            if (!g_audio_ports.count(port)) {
                ctx->r[0] = -1;
                return;
            }
            st = g_audio_ports[port];
        }
        if (st.dev != 0 && buf_va != 0) {
            uint32_t byte_size = st.len * st.channels * sizeof(int16_t);
            uint32_t target_queued = st.freq * st.channels * sizeof(int16_t) / 16; // ~62ms latency target
            uint32_t max_queued = st.freq * st.channels * sizeof(int16_t) / 4;     // max ~250ms
            // Pace guest audio thread like real PS Vita hardware (blocks until buffer drains)
            int waits = 0;
            while (SDL_GetQueuedAudioSize(st.dev) > target_queued && waits < 12) {
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
                waits++;
            }
            if (SDL_GetQueuedAudioSize(st.dev) < max_queued) {
                const int16_t* samples = reinterpret_cast<const int16_t*>(mem.get_base() + buf_va);
                static uint64_t s_audio_calls = 0;
                static int s_nonzero_logged = 0;
                s_audio_calls++;
                if (s_nonzero_logged < 3 && (s_audio_calls % 100 == 0 || s_audio_calls < 20)) {
                    int peak = 0;
                    for (uint32_t i = 0; i < st.len * st.channels; ++i) {
                        int v = std::abs(static_cast<int>(samples[i]));
                        if (v > peak) peak = v;
                    }
                    if (peak > 0 || s_audio_calls == 200) {
                        std::cout << "[SceAudio] Output call#" << s_audio_calls << " peak=" << peak
                                  << " queued=" << SDL_GetQueuedAudioSize(st.dev) << "\n";
                        if (peak > 0) s_nonzero_logged++;
                    }
                }
                SDL_QueueAudio(st.dev, samples, byte_size);
            }
        }
        ctx->r[0] = 0;
    });

    register_handler(0x64167F11, "SceAudio", "sceAudioOutSetVolume", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x69E2E6B5, "SceAudio", "sceAudioOutReleasePort", [](CPUContext* ctx, PALMemory& mem) {
        int port = static_cast<int>(ctx->r[0]);
        std::lock_guard<std::mutex> lk(g_audio_mtx);
        if (g_audio_ports.count(port)) {
            if (g_audio_ports[port].dev != 0) {
                SDL_CloseAudioDevice(g_audio_ports[port].dev);
            }
            g_audio_ports.erase(port);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x12FB1767, "SceAudio", "sceAudioOutGetAdopt", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 1;
    });

    // SceAudioIn (microphone checks in Dressing Room View / Intimacy mode)
    register_handler(0x566AC433, "SceAudioIn", "sceAudioInGetAdopt", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0; // No microphone adopted
    });
    register_handler(0x2F940377, "SceAudioIn", "sceAudioInGetStatus", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 1; // SCE_AUDIO_IN_GETSTATUS_MUTE
    });
    register_handler(0x10B5765F, "SceAppMgrUser", "sceAppMgrReceiveSystemEvent", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000 && !mem.is_invalid_range(ctx->r[0], 4)) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0x80800018; // SCE_APPMGR_ERROR_NO_EVENT
    });
    register_handler(0xE352B29C, "SceAppMgrUser", "sceAppMgrSetNetworkDisconnectionWarningDialogState", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });

    // VFS I/O
    register_handler(0x6C60AC61, "SceLibKernel", "sceIoOpen", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t path_ptr = ctx->r[0];
        int flags = ctx->r[1];
        std::string vita_path = read_guest_string(mem, path_ptr);
        std::string host_path = resolve_vfs_path(vita_path);

        const char* mode = "rb";
        bool is_app0 = (vita_path.rfind("app0:", 0) == 0);
        if (!is_app0) {
            int acc = flags & 3;
            bool trunc = (flags & 0x0400) != 0; // SCE_O_TRUNC
            bool creat = (flags & 0x0200) != 0; // SCE_O_CREAT
            if (acc == 2) { // SCE_O_WRONLY
                mode = (trunc || creat) ? "wb" : "r+b";
            } else if (acc == 3) { // SCE_O_RDWR
                mode = trunc ? "w+b" : "r+b";
            }
        }

        FILE* f = std::fopen(host_path.c_str(), mode);
        int fd = -1;
        if (f) {
            std::lock_guard<std::mutex> lk(g_vfs_mtx);
            fd = g_next_fd++;
            g_open_files[fd] = f;
            std::cout << "[SceIo] Open \"" << vita_path << "\" -> \"" << host_path << "\" (uid=0x" << std::hex << fd << std::dec << ")\n";
        } else {
            std::cout << "[SceIo] Failed to open \"" << vita_path << "\" -> \"" << host_path << "\"\n";
        }
        ctx->r[0] = fd;
    });

    register_handler(0xFDB32293, "SceIofilemgr", "sceIoRead", [](CPUContext* ctx, PALMemory& mem) {
        int fd = ctx->r[0];
        uint32_t buf_ptr = ctx->r[1];
        size_t nbytes = ctx->r[2];
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::vector<uint8_t> tmp(nbytes);
            size_t nread = std::fread(tmp.data(), 1, nbytes, g_open_files[fd]);
            if (nread > 0) {
                mem.write_bytes(buf_ptr, tmp.data(), nread);
            }
            ctx->r[0] = nread;
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0x52315AD7, "SceLibKernel", "sceIoPread", [](CPUContext* ctx, PALMemory& mem) {
        int fd = ctx->r[0];
        uint32_t buf_ptr = ctx->r[1];
        size_t nbytes = ctx->r[2];
        uint64_t off_lo = mem.read32(ctx->r[13]);
        uint64_t off_hi = mem.read32(ctx->r[13] + 4);
        int64_t offset = static_cast<int64_t>((off_hi << 32) | off_lo);
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            FILE* f = g_open_files[fd];
            long prev = std::ftell(f);
            std::fseek(f, static_cast<long>(offset), SEEK_SET);
            std::vector<uint8_t> tmp(nbytes);
            size_t nread = std::fread(tmp.data(), 1, nbytes, f);
            if (nread > 0) {
                mem.write_bytes(buf_ptr, tmp.data(), nread);
            }
            std::fseek(f, prev, SEEK_SET);
            ctx->r[0] = nread;
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0xC70B8886, "SceIofilemgr", "sceIoClose", [](CPUContext* ctx, PALMemory& mem) {
        int fd = ctx->r[0];
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::fclose(g_open_files[fd]);
            g_open_files.erase(fd);
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0x49252B9B, "SceIofilemgr", "sceIoLseek32", [](CPUContext* ctx, PALMemory& mem) {
        int fd = ctx->r[0];
        long offset = static_cast<long>(static_cast<int32_t>(ctx->r[1]));
        int whence = ctx->r[2];
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::fseek(g_open_files[fd], offset, whence);
            ctx->r[0] = std::ftell(g_open_files[fd]);
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0x99BA173E, "SceLibKernel", "sceIoLseek", [](CPUContext* ctx, PALMemory& mem) {
        int fd = ctx->r[0];
        int64_t offset = static_cast<int64_t>((static_cast<uint64_t>(ctx->r[3]) << 32) | ctx->r[2]);
        int whence = static_cast<int>(mem.read32(ctx->r[13]));
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::fseek(g_open_files[fd], static_cast<long>(offset), whence);
            uint64_t pos = static_cast<uint64_t>(std::ftell(g_open_files[fd]));
            ctx->r[0] = static_cast<uint32_t>(pos & 0xFFFFFFFF);
            ctx->r[1] = static_cast<uint32_t>(pos >> 32);
        } else {
            ctx->r[0] = 0xFFFFFFFF;
            ctx->r[1] = 0xFFFFFFFF;
        }
    });

    register_handler(0xBCA5B623, "SceLibKernel", "sceIoGetstat", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t path_ptr = ctx->r[0];
        uint32_t stat_ptr = ctx->r[1];
        std::string vita_path = read_guest_string(mem, path_ptr);
        std::string host_path = resolve_vfs_path(vita_path);
        std::error_code ec;
        if (!std::filesystem::exists(host_path, ec)) {
            std::cout << "[SceIo] Getstat NOT FOUND \"" << vita_path << "\" -> \"" << host_path << "\"\n";
            ctx->r[0] = 0x80010002; // SCE_ERROR_ERRNO_ENOENT
            return;
        }
        bool is_dir = std::filesystem::is_directory(host_path, ec);
        uint64_t fsize = is_dir ? 0 : std::filesystem::file_size(host_path, ec);
        if (stat_ptr != 0) {
            std::vector<uint8_t> zero(0x58, 0);
            mem.write_bytes(stat_ptr, zero.data(), zero.size());
            mem.write32(stat_ptr + 0, is_dir ? 0x1000 : 0x2000); // st_mode
            mem.write32(stat_ptr + 4, 0); // st_attr
            mem.write32(stat_ptr + 8, static_cast<uint32_t>(fsize & 0xFFFFFFFF)); // st_size lo
            mem.write32(stat_ptr + 12, static_cast<uint32_t>(fsize >> 32)); // st_size hi
        }
        std::cout << "[SceIo] Getstat \"" << vita_path << "\" -> size=" << fsize << "\n";
        ctx->r[0] = 0;
    });

    // SceLibc FILE* I/O
    register_handler(0xFFFBE239, "SceLibc", "fopen", [](CPUContext* ctx, PALMemory& mem) {
        std::string vita_path = read_guest_string(mem, ctx->r[0]);
        std::string mode = read_guest_string(mem, ctx->r[1]);
        if (mode.empty()) mode = "rb";
        if (vita_path.empty()) {
            ctx->r[0] = 0;
            return;
        }
        std::string host_path = resolve_vfs_path(vita_path);
        std::error_code ec;
        if (std::filesystem::is_directory(host_path, ec)) {
            ctx->r[0] = 0;
            return;
        }
        FILE* f = std::fopen(host_path.c_str(), mode.c_str());
        uint32_t handle = 0;
        if (f) {
            std::lock_guard<std::mutex> lk(g_vfs_mtx);
            handle = static_cast<uint32_t>(g_next_fd++);
            g_open_files[static_cast<int>(handle)] = f;
            std::cout << "[SceLibc] fopen \"" << vita_path << "\" -> \"" << host_path << "\" (handle=0x" << std::hex << handle << std::dec << ")\n";
        } else {
            std::cout << "[SceLibc] fopen FAILED \"" << vita_path << "\" -> \"" << host_path << "\"\n";
        }
        ctx->r[0] = handle;
    });

    // SceScreenShot
    register_handler(0x05DB59C7, "SceScreenShot", "sceScreenShotSetParam", [](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = 0; });
    register_handler(0x50AE9FF9, "SceScreenShot", "sceScreenShotDisable", [](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = 0; });
    register_handler(0x7061665B, "SceScreenShot", "sceScreenShotSetOverlayImage", [](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = 0; });
    register_handler(0x76E674D1, "SceScreenShot", "sceScreenShotEnable", [](CPUContext* ctx, PALMemory& mem) { ctx->r[0] = 0; });

    register_handler(0xEC97321C, "SceLibc", "fclose", [](CPUContext* ctx, PALMemory& mem) {
        int fd = static_cast<int>(ctx->r[0]);
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::fclose(g_open_files[fd]);
            g_open_files.erase(fd);
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0xB31C73A9, "SceLibc", "fread", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ptr_va = ctx->r[0];
        size_t size = ctx->r[1];
        size_t count = ctx->r[2];
        int fd = static_cast<int>(ctx->r[3]);
        size_t total = size * count;
        if (total == 0 || ptr_va < 0x10000) {
            ctx->r[0] = 0;
            return;
        }
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            std::vector<uint8_t> tmp(total);
            size_t nread = std::fread(tmp.data(), size, count, g_open_files[fd]);
            if (nread > 0) {
                mem.write_bytes(ptr_va, tmp.data(), nread * size);
                static std::unordered_map<int, std::pair<uint64_t, uint64_t>> s_fread_stats;
                auto& st = s_fread_stats[fd];
                st.first++;
                st.second += nread * size;
                if (st.first == 1 || (st.first % 500) == 0) {
                    std::cout << "[SceLibc] fread handle=0x" << std::hex << fd << std::dec
                              << " reads=" << st.first << " total_bytes=" << st.second << "\n";
                }
            }
            ctx->r[0] = static_cast<uint32_t>(nread);
        } else {
            ctx->r[0] = 0;
        }
    });

    register_handler(0xC3A7CDE1, "SceLibc", "fseek", [](CPUContext* ctx, PALMemory& mem) {
        int fd = static_cast<int>(ctx->r[0]);
        long offset = static_cast<long>(static_cast<int32_t>(ctx->r[1]));
        int origin = static_cast<int>(ctx->r[2]);
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            ctx->r[0] = std::fseek(g_open_files[fd], offset, origin);
        } else {
            ctx->r[0] = -1;
        }
    });

    register_handler(0x41C2AF95, "SceLibc", "ftell", [](CPUContext* ctx, PALMemory& mem) {
        int fd = static_cast<int>(ctx->r[0]);
        std::lock_guard<std::mutex> lk(g_vfs_mtx);
        if (g_open_files.count(fd)) {
            ctx->r[0] = static_cast<uint32_t>(std::ftell(g_open_files[fd]));
        } else {
            ctx->r[0] = 0xFFFFFFFF;
        }
    });

    // Kernel thread / sync stubs
    register_handler(0xC5C11EE7, "SceLibKernel", "sceKernelCreateThread", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t name_ptr = ctx->r[0];
        uint32_t entry_va = ctx->r[1];
        int priority = (int)ctx->r[2];
        size_t stack_size = (size_t)ctx->r[3];
        if (stack_size < 0x2000) stack_size = 0x2000;

        std::string tname = read_guest_string(mem, name_ptr);
        uint32_t uid;
        {
            std::lock_guard<std::mutex> lk(g_threads_mtx);
            uid = g_next_thread_uid++;
            g_guest_threads[uid] = GuestThread{
                uid, tname, entry_va, priority, stack_size, false, false, 0
            };
        }
        std::cout << "[SceThread] CreateThread \"" << tname << "\" entry=0x" << std::hex << entry_va
                  << " stack=0x" << stack_size << " prio=" << std::dec << priority << " -> uid=0x" << std::hex << uid << std::dec << "\n";
        if (tname.find("CpuFunc") != std::string::npos) {
            g_cpu_thread_uid.store(uid, std::memory_order_release);
        } else if (tname.find("GpuFunc") != std::string::npos) {
            g_gpu_thread_uid.store(uid, std::memory_order_release);
        }
        ctx->r[0] = uid;
    });

    register_handler(0xF08DE149, "SceLibKernel", "sceKernelStartThread", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        size_t arglen = ctx->r[1];
        uint32_t argp = ctx->r[2];

        GuestThread t;
        bool found = false;
        {
            std::lock_guard<std::mutex> lk(g_threads_mtx);
            if (g_guest_threads.count(uid)) {
                g_guest_threads[uid].started = true;
                t = g_guest_threads[uid];
                found = true;
            }
        }

        if (found) {
            uint32_t stack_va = guest_alloc(t.stack_size, 4096, mem);
            {
                std::lock_guard<std::mutex> lk(g_threads_mtx);
                g_guest_threads[uid].stack_va = stack_va;
            }
            uint32_t sp_thread = stack_va + t.stack_size - 64;

            uint32_t guest_arg_ptr = 0;
            if (arglen > 0 && argp != 0) {
                sp_thread -= ((arglen + 15) & ~15u);
                guest_arg_ptr = sp_thread;
                std::vector<uint8_t> abuf(arglen);
                mem.read_bytes(argp, abuf.data(), arglen);
                mem.write_bytes(guest_arg_ptr, abuf.data(), arglen);
            }

            std::cout << "[SceThread] StartThread (HOST std::thread) uid=0x" << std::hex << uid << " entry=0x" << t.entry_va
                      << " stack_va=0x" << stack_va << " sp=0x" << sp_thread << std::dec << "\n";
            if (uid == 0x1009) g_np_thread_started.store(true);

            uint32_t entry_func_va = t.entry_va & ~1u;

            spawn_detached_thread([&mem, uid, entry_func_va, arglen, guest_arg_ptr, sp_thread]() {
#if defined(__SWITCH__)
                // Keep GpuFunc/CpuFunc on Core 0 (with Core 1 spillover for CpuFunc), and offload
                // auxiliary guest threads (audio, loader, timers) onto Core 1/2 so Core 0 stays free.
                if (uid == g_gpu_thread_uid.load(std::memory_order_acquire)) {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 0, 1u << 0);
                } else if (uid == g_cpu_thread_uid.load(std::memory_order_acquire)) {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, (1u << 0) | (1u << 1));
                } else {
                    svcSetThreadCoreMask(CUR_THREAD_HANDLE, 1, (1u << 1) | (1u << 2));
                }
#endif
                CPUContext thread_ctx;
                thread_ctx.mem_base = mem.get_base();
                thread_ctx.thread_id = uid;
                thread_ctx.r[0] = arglen;
                thread_ctx.r[1] = guest_arg_ptr;
                thread_ctx.r[13] = sp_thread;
                thread_ctx.r[14] = 0xDEADBEEF;

                auto fn_ptr = lookup_lifted_function(entry_func_va);
                if (fn_ptr) {
                    fn_ptr(&thread_ctx, mem);
                } else {
                    fatal_unmapped_target(&thread_ctx, entry_func_va, entry_func_va, 0xDEADBEEF);
                }
                {
                    std::lock_guard<std::mutex> lk(g_threads_mtx);
                    g_guest_threads[uid].finished = true;
                }
                g_threads_cv.notify_all();
            }, 1024 * 1024);

            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80020001;
        }
    });

    register_handler(0x1BBDE3D9, "SceThreadmgr", "sceKernelDeleteThread", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x0FB972F9, "SceLibKernel", "sceKernelGetThreadId", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = ctx->thread_id;
    });

    register_handler(0xC53A9848, "SceLibKernel", "sceKernelGetThreadCurrentPriority", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0x40;
    });

    register_handler(0xBD0139F2, "SceThreadmgr", "sceKernelChangeThreadPriority", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x15129174, "SceThreadmgr", "sceKernelChangeThreadCpuAffinityMask", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xD5DC26C4, "SceLibKernel", "sceKernelGetThreadExitStatus", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t status_ptr = ctx->r[1];
        if (status_ptr != 0) {
            mem.write32(status_ptr, 0);
        }
        ctx->r[0] = 0;
    });

    register_handler(0xDDB395A9, "SceLibKernel", "sceKernelWaitThreadEnd", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        uint32_t stat_ptr = ctx->r[1];
        uint32_t timeout_ptr = ctx->r[2];
        std::unique_lock<std::mutex> lk(g_threads_mtx);
        if (g_guest_threads.count(uid)) {
            if (timeout_ptr != 0) {
                uint32_t us = mem.read32(timeout_ptr);
                g_threads_cv.wait_for(lk, std::chrono::microseconds(us), [&]() {
                    return !g_guest_threads.count(uid) || g_guest_threads[uid].finished;
                });
            } else {
                g_threads_cv.wait_for(lk, std::chrono::milliseconds(500), [&]() {
                    return !g_guest_threads.count(uid) || g_guest_threads[uid].finished;
                });
            }
        }
        if (stat_ptr != 0) mem.write32(stat_ptr, 0);
        ctx->r[0] = 0;
    });

    register_handler(0x4B675D05, "SceThreadmgr", "ksceKernelDelayThread", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t delay_us = ctx->r[0];
        if (delay_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
        }
        ctx->r[0] = 0;
    });

    register_handler(0x9C0180E1, "SceThreadmgr", "ksceKernelDelayThreadCB", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t delay_us = ctx->r[0];
        if (delay_us > 0) {
            std::this_thread::sleep_for(std::chrono::microseconds(delay_us));
        }
        ctx->r[0] = 0;
    });

    register_handler(0x0C8A38E1, "SceThreadmgrCoredumpTime", "ksceKernelExitThread", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x1D17DECF, "SceThreadmgr", "ksceKernelExitDeleteThread", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    static std::mutex g_sync_map_mtx;
    static std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>> g_mutex_map;
    static std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>> g_lwmutex_map;
    struct LwCondObj {
        uint32_t lwmutex_va = 0;
        std::string name;
        std::mutex internal_mtx;
        std::condition_variable cv;
        uint64_t seq = 0;
    };
    static std::unordered_map<uint32_t, std::shared_ptr<LwCondObj>> g_lwcond_map;

    auto get_mutex = [](std::unordered_map<uint32_t, std::shared_ptr<std::recursive_mutex>>& mp, uint32_t key) -> std::shared_ptr<std::recursive_mutex> {
        struct MtxCacheEntry {
            const void* map_id = nullptr;
            uint32_t key = 0;
            std::shared_ptr<std::recursive_mutex> mtx;
        };
        static thread_local MtxCacheEntry tl_cache[8];
        const void* mid = static_cast<const void*>(&mp);
        uint32_t slot = (key ^ (key >> 4) ^ (key >> 11)) & 7u;
        if (tl_cache[slot].map_id == mid && tl_cache[slot].key == key && tl_cache[slot].mtx) {
            return tl_cache[slot].mtx;
        }
        std::shared_ptr<std::recursive_mutex> p;
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            auto& ref = mp[key];
            if (!ref) ref = std::make_shared<std::recursive_mutex>();
            p = ref;
        }
        tl_cache[slot].map_id = mid;
        tl_cache[slot].key = key;
        tl_cache[slot].mtx = p;
        return p;
    };

    register_handler(0xED53334A, "SceLibKernel", "sceKernelCreateMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid;
        {
            std::lock_guard<std::mutex> lk(g_alloc_mtx);
            uid = g_next_uid++;
        }
        get_mutex(g_mutex_map, uid);
        ctx->r[0] = uid;
    });

    register_handler(0x1D8D7945, "SceLibKernel", "sceKernelLockMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        auto m = get_mutex(g_mutex_map, uid);
        m->lock();
        ctx->r[0] = 0;
    });

    register_handler(0x1A372EC8, "SceThreadmgr", "sceKernelUnlockMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        auto m = get_mutex(g_mutex_map, uid);
        m->unlock();
        ctx->r[0] = 0;
    });

    register_handler(0x72FC1F54, "SceThreadmgr", "sceKernelTryLockMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        auto m = get_mutex(g_mutex_map, uid);
        ctx->r[0] = m->try_lock() ? 0 : 0x800281A2; // SCE_KERNEL_ERROR_MUTEX_FAILED_TO_OWN
    });

    register_handler(0xCB78710D, "SceThreadmgr", "sceKernelDeleteMutex", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xDA6EC8EF, "SceLibKernel", "sceKernelCreateLwMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        get_mutex(g_lwmutex_map, workarea);
        ctx->r[0] = 0;
    });

    register_handler(0x46E7BE7B, "SceLibKernel", "sceKernelLockLwMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        auto m = get_mutex(g_lwmutex_map, workarea);
        m->lock();
        ctx->r[0] = 0;
    });

    register_handler(0x3148C6B6, "SceLibKernel", "sceKernelLockLwMutexCB", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        auto m = get_mutex(g_lwmutex_map, workarea);
        m->lock();
        ctx->r[0] = 0;
    });

    register_handler(0x91FA6614, "SceLibKernel", "sceKernelUnlockLwMutex", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        auto m = get_mutex(g_lwmutex_map, workarea);
        m->unlock();
        ctx->r[0] = 0;
    });

    register_handler(0x244E76D2, "SceLibKernel", "sceKernelDeleteLwMutex", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x48C7EAE6, "SceLibKernel", "sceKernelCreateLwCond", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        uint32_t name_va = ctx->r[1];
        uint32_t lwmutex_va = ctx->r[3];
        std::string cname = (name_va >= 0x10000) ? read_guest_string(mem, name_va) : "";
        std::lock_guard<std::mutex> lk(g_sync_map_mtx);
        auto c = std::make_shared<LwCondObj>();
        c->lwmutex_va = lwmutex_va;
        c->name = cname;
        g_lwcond_map[workarea] = c;
        ctx->r[0] = 0;
    });

    register_handler(0xE1878282, "SceLibKernel", "sceKernelWaitLwCond", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        uint32_t timeout_ptr = ctx->r[1];
        std::shared_ptr<LwCondObj> c;
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            auto it = g_lwcond_map.find(workarea);
            if (it != g_lwcond_map.end()) c = it->second;
        }
        if (c && c->lwmutex_va != 0) {
            auto m = get_mutex(g_lwmutex_map, c->lwmutex_va);
            std::unique_lock<std::mutex> ilk(c->internal_mtx);
            uint64_t cur_seq = c->seq;
            m->unlock();
            bool signaled = true;
            if (timeout_ptr >= 0x10000 && !mem.is_invalid_range(timeout_ptr, 4)) {
                uint32_t timeout_us = mem.read32(timeout_ptr);
                signaled = c->cv.wait_for(ilk, std::chrono::microseconds(timeout_us), [&]() { return c->seq != cur_seq; });
            } else {
                c->cv.wait(ilk, [&]() { return c->seq != cur_seq; });
            }
            ilk.unlock();
            m->lock();
            ctx->r[0] = signaled ? 0u : 0x80028005u; // SCE_KERNEL_ERROR_WAIT_TIMEOUT
        } else {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
            ctx->r[0] = 0;
        }
    });

    register_handler(0x3AC63B9A, "SceLibKernel", "sceKernelSignalLwCond", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        std::shared_ptr<LwCondObj> c;
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            auto it = g_lwcond_map.find(workarea);
            if (it != g_lwcond_map.end()) c = it->second;
        }
        if (c) {
            {
                std::lock_guard<std::mutex> ilk(c->internal_mtx);
                c->seq++;
            }
            c->cv.notify_one();
        }
        ctx->r[0] = 0;
    });

    register_handler(0xE5241A0C, "SceLibKernel", "sceKernelSignalLwCondAll", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t workarea = ctx->r[0];
        std::shared_ptr<LwCondObj> c;
        {
            std::lock_guard<std::mutex> lk(g_sync_map_mtx);
            auto it = g_lwcond_map.find(workarea);
            if (it != g_lwcond_map.end()) c = it->second;
        }
        if (c) {
            {
                std::lock_guard<std::mutex> ilk(c->internal_mtx);
                c->seq++;
            }
            c->cv.notify_all();
        }
        ctx->r[0] = 0;
    });

    register_handler(0x721F6CB3, "SceLibKernel", "sceKernelDeleteLwCond", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x8516D040, "SceLibKernel", "sceKernelCreateEventFlag", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t name_ptr = ctx->r[0];
        int attr = (int)ctx->r[1];
        uint32_t init_pat = ctx->r[2];
        std::string name = read_guest_string(mem, name_ptr);

        uint32_t uid = g_next_uid++;
        auto ef = std::make_shared<EventFlagState>();
        ef->uid = uid;
        ef->name = name;
        ef->current_pattern = init_pat;
        ef->init_pattern = init_pat;
        ef->attr = attr;

        {
            std::lock_guard<std::mutex> lock(g_event_flags_mtx);
            g_event_flags[uid] = ef;
        }
        if (uid < 0x1010) {
            std::cout << "[EventFlag] Create \"" << name << "\" init=0x" << std::hex << init_pat << " -> uid=0x" << uid << std::dec << "\n";
        }
        ctx->r[0] = uid;
    });

    register_handler(0xEC94DFF7, "SceThreadmgr", "sceKernelSetEventFlag", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        uint32_t pattern = ctx->r[1];

        std::shared_ptr<EventFlagState> ef;
        {
            std::lock_guard<std::mutex> lock(g_event_flags_mtx);
            if (g_event_flags.count(uid)) {
                ef = g_event_flags[uid];
            }
        }
        if (ef) {
            uint32_t gpu_tid = g_gpu_thread_uid.load(std::memory_order_acquire);
            uint32_t cpu_tid = g_cpu_thread_uid.load(std::memory_order_acquire);
            // When GpuFunc finishes a frame (sets bit 0x10), flush any deferred CpuFunc wake (safety net)
            if (gpu_tid != 0 && ctx->thread_id == gpu_tid && (pattern & 0x10u) != 0) {
                flush_deferred_cpu_wake();
            }
            // When main thread wakes both CpuFunc (bit 0x2) and GpuFunc (bit 0x4) on their sync EventFlag,
            // let GpuFunc run first and defer bit 0x2 until GpuFunc completes its OpenGL draws (sceDisplaySetFrameBuf)
            // so CpuFunc can never overwrite bone/world/camera matrices mid-frame!
            if (gpu_tid != 0 && cpu_tid != 0 && ctx->thread_id == 0x1000 && (pattern & 0x2u) != 0 &&
                ef->name == "CEventFlag::Init") {
                static bool s_logged_defer = false;
                if (!s_logged_defer) {
                    s_logged_defer = true;
                    std::cout << "[Sync] Coherent CpuFunc/GpuFunc frame pacing active (uid=0x" << std::hex << uid
                              << " pat=0x" << pattern << std::dec << ")\n";
                }
                {
                    std::lock_guard<std::mutex> dlk(g_deferred_wake_mtx);
                    g_deferred_wake_ef = ef;
                    g_deferred_wake_pat |= 0x2u;
                }
                pattern &= ~0x2u;
                if (pattern == 0) {
                    ctx->r[0] = 0;
                    return;
                }
            }
            {
                std::lock_guard<std::mutex> lk(ef->mtx);
                ef->current_pattern |= pattern;
            }
            ef->cv.notify_all();
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80020001;
        }
    });

    register_handler(0x4CB87CA7, "SceThreadmgr", "sceKernelClearEventFlag", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        uint32_t pattern = ctx->r[1];

        std::shared_ptr<EventFlagState> ef;
        {
            std::lock_guard<std::mutex> lock(g_event_flags_mtx);
            if (g_event_flags.count(uid)) {
                ef = g_event_flags[uid];
            }
        }
        if (ef) {
            std::lock_guard<std::mutex> lk(ef->mtx);
            ef->current_pattern &= pattern;
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80020001;
        }
    });

    register_handler(0x2A12D9B7, "SceLibKernel", "sceKernelCancelEventFlag", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x5840162C, "SceThreadmgr", "sceKernelDeleteEventFlag", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        std::lock_guard<std::mutex> lock(g_event_flags_mtx);
        g_event_flags.erase(uid);
        ctx->r[0] = 0;
    });

    auto do_wait_event_flag = [](CPUContext* ctx, PALMemory& mem, bool is_cb) {
        uint32_t uid = ctx->r[0];
        uint32_t pat = ctx->r[1];
        uint32_t mode = ctx->r[2];
        uint32_t res_ptr = ctx->r[3];
        uint32_t timeout_ptr = mem.read32(ctx->r[13]);

        std::shared_ptr<EventFlagState> ef;
        {
            std::lock_guard<std::mutex> lock(g_event_flags_mtx);
            if (g_event_flags.count(uid)) {
                ef = g_event_flags[uid];
            }
        }
        if (!ef) {
            ctx->r[0] = 0x80020001;
            return;
        }

        bool is_or = (mode & 0x01) != 0;        // SCE_EVENT_WAITOR
        bool is_clear = (mode & 0x02) != 0;     // SCE_EVENT_WAITCLEAR
        bool is_clear_pat = (mode & 0x04) != 0; // SCE_EVENT_WAITCLEAR_PAT

        auto check_cond = [&](uint32_t current) -> bool {
            if (is_or) {
                return (current & pat) != 0;
            } else {
                return (current & pat) == pat;
            }
        };

        // Safety net: if GpuFunc enters any EventFlag wait without having called sceDisplaySetFrameBuf,
        // flush any deferred wake to CpuFunc immediately so deadlock is mathematically impossible.
        uint32_t gpu_tid = g_gpu_thread_uid.load(std::memory_order_acquire);
        if (gpu_tid != 0 && ctx->thread_id == gpu_tid) {
            flush_deferred_cpu_wake();
        }
        std::unique_lock<std::mutex> lk(ef->mtx);

        bool matched = false;
        if (timeout_ptr != 0) {
            uint32_t timeout_us = mem.read32(timeout_ptr);
            if (timeout_us == 0) {
                matched = check_cond(ef->current_pattern);
            } else {
                matched = ef->cv.wait_for(lk, std::chrono::microseconds(timeout_us), [&]() {
                    return check_cond(ef->current_pattern);
                });
            }
        } else {
            ef->cv.wait(lk, [&]() {
                return check_cond(ef->current_pattern);
            });
            matched = true;
        }

        if (matched) {
            uint32_t matched_pat = ef->current_pattern;
            if (res_ptr != 0) {
                mem.write32(res_ptr, matched_pat);
            }
            if (is_clear) {
                ef->current_pattern = 0;
            } else if (is_clear_pat) {
                ef->current_pattern &= ~pat;
            }
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80028005; // SCE_KERNEL_ERROR_WAIT_TIMEOUT
        }
    };

    register_handler(0x83C0E2AF, "SceLibKernel", "sceKernelWaitEventFlag", [=](CPUContext* ctx, PALMemory& mem) {
        do_wait_event_flag(ctx, mem, false);
    });

    register_handler(0xE737B1DF, "SceLibKernel", "sceKernelWaitEventFlagCB", [=](CPUContext* ctx, PALMemory& mem) {
        do_wait_event_flag(ctx, mem, true);
    });



    register_handler(0xE9F973B1, "SceLibKernel", "sceKernelGetProcessTimeLow", [](CPUContext* ctx, PALMemory& mem) {
        static thread_local uint64_t tl_last_us = 0;
        static thread_local uint32_t tl_spin_cnt = 0;
        uint64_t us = g_vclock.get();
        // Detect tight busy-wait polling (e.g., GpuFunc frame limiter at 0x812260be) so it doesn't
        // burn 100% of a CPU core or starve OS/SceUlt worker threads.
        if (us - tl_last_us < 250) {
            if (++tl_spin_cnt >= 16) {
                std::this_thread::sleep_for(std::chrono::microseconds(200));
                us = g_vclock.get();
                tl_spin_cnt = 0;
            }
        } else {
            tl_spin_cnt = 0;
        }
        tl_last_us = us;
        ctx->r[0] = static_cast<uint32_t>(us & 0xFFFFFFFF);
    });

    register_handler(0xB110C123, "SceLibKernel", "sceKernelGetProcessTimeWide", [](CPUContext* ctx, PALMemory& mem) {
        uint64_t us = g_vclock.get();
        ctx->r[0] = static_cast<uint32_t>(us & 0xFFFFFFFF);
        ctx->r[1] = static_cast<uint32_t>(us >> 32);
    });

    // SceLibm math handlers (PS Vita AAPCS-VFP hard-float ABI)
    register_handler(0x93FC85ED, "SceLibm", "_FSinx", [](CPUContext* ctx, PALMemory& mem) {
        float x = ctx->vfp.s[0];
        uint32_t qoff = ctx->r[0] & 3u;
        float res = 0.0f;
        switch (qoff) {
            case 0: res = std::sin(x); break;
            case 1: res = std::cos(x); break;
            case 2: res = -std::sin(x); break;
            case 3: res = -std::cos(x); break;
        }
        ctx->vfp.s[0] = res;
    });
    register_handler(0x603CAA93, "SceLibm", "_Sinx", [](CPUContext* ctx, PALMemory& mem) {
        double x = ctx->vfp.d[0];
        uint32_t qoff = ctx->r[0] & 3u;
        double res = 0.0;
        switch (qoff) {
            case 0: res = std::sin(x); break;
            case 1: res = std::cos(x); break;
            case 2: res = -std::sin(x); break;
            case 3: res = -std::cos(x); break;
        }
        ctx->vfp.d[0] = res;
    });
    register_handler(0x4E09DD53, "SceLibm", "atan2f", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::atan2(ctx->vfp.s[0], ctx->vfp.s[1]);
    });
    register_handler(0x516D9970, "SceLibm", "atan", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.d[0] = std::atan(ctx->vfp.d[0]);
    });
    register_handler(0x27EAB8C1, "SceLibm", "acosf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::acos(ctx->vfp.s[0]);
    });
    register_handler(0x3A3E5424, "SceLibm", "asinf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::asin(ctx->vfp.s[0]);
    });
    register_handler(0xA98E941B, "SceLibm", "tanf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::tan(ctx->vfp.s[0]);
    });
    register_handler(0x6DEA815A, "SceLibm", "powf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::pow(ctx->vfp.s[0], ctx->vfp.s[1]);
    });
    register_handler(0x75348906, "SceLibm", "fabsf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::fabs(ctx->vfp.s[0]);
    });
    register_handler(0xBA3F6937, "SceLibm", "sqrtf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::sqrt(ctx->vfp.s[0]);
    });
    register_handler(0xCD7C05BD, "SceLibm", "floorf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::floor(ctx->vfp.s[0]);
    });
    register_handler(0xA397B929, "SceLibm", "hypotf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::hypot(ctx->vfp.s[0], ctx->vfp.s[1]);
    });
    register_handler(0x56473BC7, "SceLibm", "expf", [](CPUContext* ctx, PALMemory& mem) {
        ctx->vfp.s[0] = std::exp(ctx->vfp.s[0]);
    });
    register_handler(0xC5B9C8D8, "SceLibm", "_FDtest", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t px = ctx->r[0];
        if (px < 0x10000) { ctx->r[0] = 0; return; }
        uint32_t bits = mem.read32(px);
        float v = u32_to_float(bits);
        if (std::isnan(v)) ctx->r[0] = 2;       // _NANCODE
        else if (std::isinf(v)) ctx->r[0] = 1;  // _INFCODE
        else if (v == 0.0f) ctx->r[0] = 0;      // zero
        else ctx->r[0] = static_cast<uint32_t>(-1); // _FINITE
    });
    register_handler(0xD5BD8D5C, "SceLibm", "_FLog", [](CPUContext* ctx, PALMemory& mem) {
        float x = ctx->vfp.s[0];
        int base_flag = static_cast<int>(ctx->r[0]);
        if (base_flag > 0) ctx->vfp.s[0] = std::log10(x);
        else if (base_flag < 0) ctx->vfp.s[0] = std::log2(x);
        else ctx->vfp.s[0] = std::log(x);
    });

    // Libc helpers
    register_handler(0x7205BFDB, "SceLibc", "memcpy", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0];
        uint32_t src = ctx->r[1];
        uint32_t n = ctx->r[2];
        if (n > 0 && dest >= 0x10000 && src >= 0x10000) {
            std::memcpy(mem.get_base() + dest, mem.get_base() + src, n);
        }
        ctx->r[0] = dest;
    });

    register_handler(0x6DC1F0D8, "SceLibc", "memset", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0];
        int c = ctx->r[1];
        uint32_t n = ctx->r[2];
        if (n > 0 && dest >= 0x10000) {
            std::memset(mem.get_base() + dest, c, n);
        }
        ctx->r[0] = dest;
    });

    register_handler(0x775A0CB2, "SceLibc", "malloc", [=](CPUContext* ctx, PALMemory& mem) {
        size_t size = ctx->r[0];
        ctx->r[0] = guest_alloc(size, 16, mem);
    });

    register_handler(0x5B9BB802, "SceLibc", "free", [=](CPUContext* ctx, PALMemory& mem) {
        guest_free(ctx->r[0]);
        ctx->r[0] = 0;
    });

    register_handler(0xA9363E6B, "SceLibc", "memalign", [=](CPUContext* ctx, PALMemory& mem) {
        size_t alignment = ctx->r[0];
        size_t size = ctx->r[1];
        ctx->r[0] = guest_alloc(size, alignment, mem);
    });

    auto guest_vsnprintf_core = [](PALMemory& mem, char* out, size_t maxlen, const char* fmt,
                                   std::function<uint32_t()> next_u32, std::function<uint64_t()> next_u64) -> int {
        std::string res;
        for (const char* p = fmt; *p; ++p) {
            if (*p != '%') {
                res.push_back(*p);
                continue;
            }
            ++p;
            if (*p == '%') { res.push_back('%'); continue; }
            std::string sub_fmt = "%";
            while (*p && std::strchr("-+ #0", *p)) { sub_fmt.push_back(*p++); }
            if (*p == '*') {
                int w = static_cast<int>(next_u32());
                sub_fmt += std::to_string(w);
                ++p;
            } else {
                while (*p >= '0' && *p <= '9') { sub_fmt.push_back(*p++); }
            }
            if (*p == '.') {
                sub_fmt.push_back(*p++);
                if (*p == '*') {
                    int pr = static_cast<int>(next_u32());
                    sub_fmt += std::to_string(pr);
                    ++p;
                } else {
                    while (*p >= '0' && *p <= '9') { sub_fmt.push_back(*p++); }
                }
            }
            int len_mod = 0;
            if (*p == 'l') {
                ++p;
                len_mod = 1; // 32-bit long on ARM32 -> strip single 'l' for x86_64 host snprintf
                if (*p == 'l') { ++p; len_mod = 2; sub_fmt += "ll"; }
            } else if (*p == 'h') {
                sub_fmt.push_back(*p++);
                if (*p == 'h') { sub_fmt.push_back(*p++); }
            } else if (*p == 'z') {
                ++p; // 32-bit size_t on ARM32
            }
            char spec = *p;
            if (!spec) break;
            sub_fmt.push_back(spec);
            char buf[512];
            if (spec == 's') {
                uint32_t gptr = next_u32();
                const char* s = (gptr >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + gptr) : "(null)";
                std::snprintf(buf, sizeof(buf), sub_fmt.c_str(), s);
                res += buf;
            } else if (spec == 'f' || spec == 'F' || spec == 'e' || spec == 'E' || spec == 'g' || spec == 'G') {
                uint64_t bits = next_u64();
                double d;
                std::memcpy(&d, &bits, sizeof(d));
                std::snprintf(buf, sizeof(buf), sub_fmt.c_str(), d);
                res += buf;
            } else if (len_mod == 2) {
                uint64_t v = next_u64();
                std::snprintf(buf, sizeof(buf), sub_fmt.c_str(), v);
                res += buf;
            } else if (spec == 'p') {
                uint32_t v = next_u32();
                std::snprintf(buf, sizeof(buf), sub_fmt.c_str(), reinterpret_cast<void*>(static_cast<uintptr_t>(v)));
                res += buf;
            } else if (spec == 'n') {
                uint32_t gptr = next_u32();
                if (gptr >= 0x10000) mem.write32(gptr, static_cast<uint32_t>(res.size()));
            } else {
                uint32_t v = next_u32();
                std::snprintf(buf, sizeof(buf), sub_fmt.c_str(), v);
                res += buf;
            }
        }
        if (out && maxlen > 0) {
            size_t copy_len = std::min(res.size(), maxlen - 1);
            std::memcpy(out, res.data(), copy_len);
            out[copy_len] = '\0';
        }
        return static_cast<int>(res.size());
    };

    auto guest_vsnprintf = [=](PALMemory& mem, char* out, size_t maxlen, const char* fmt, CPUContext* ctx, int reg_idx) -> int {
        uint32_t sp = ctx->r[13];
        int stack_off = 0;
        int cur_reg = reg_idx;
        auto next_u32 = [&]() -> uint32_t {
            if (cur_reg < 4) return ctx->r[cur_reg++];
            uint32_t v = mem.read32(sp + stack_off);
            stack_off += 4;
            return v;
        };
        auto next_u64 = [&]() -> uint64_t {
            if (cur_reg < 4) {
                if (cur_reg & 1) cur_reg++;
                if (cur_reg <= 2) {
                    uint64_t lo = ctx->r[cur_reg++];
                    uint64_t hi = ctx->r[cur_reg++];
                    return lo | (hi << 32);
                }
                cur_reg = 4;
            }
            if ((sp + stack_off) & 7) stack_off += 4;
            uint64_t lo = mem.read32(sp + stack_off);
            uint64_t hi = mem.read32(sp + stack_off + 4);
            stack_off += 8;
            return lo | (hi << 32);
        };
        return guest_vsnprintf_core(mem, out, maxlen, fmt, next_u32, next_u64);
    };

    register_handler(0xFE83F2E4, "SceLibc", "vsnprintf", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t s_ptr = ctx->r[0];
        size_t maxlen = ctx->r[1];
        uint32_t fmt_ptr = ctx->r[2];
        uint32_t ap = ctx->r[3];
        const char* src_fmt = (fmt_ptr >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + fmt_ptr) : "";
        char* dest = (s_ptr >= 0x10000) ? reinterpret_cast<char*>(mem.get_base() + s_ptr) : nullptr;
        auto next_u32 = [&]() -> uint32_t {
            if (ap < 0x10000) return 0;
            uint32_t v = mem.read32(ap);
            ap += 4;
            return v;
        };
        auto next_u64 = [&]() -> uint64_t {
            if (ap < 0x10000) return 0;
            if (ap & 7) ap += 4;
            uint64_t lo = mem.read32(ap);
            uint64_t hi = mem.read32(ap + 4);
            ap += 8;
            return lo | (hi << 32);
        };
        ctx->r[0] = static_cast<uint32_t>(guest_vsnprintf_core(mem, dest, maxlen, src_fmt, next_u32, next_u64));
    });

    register_handler(0x7449B359, "SceLibc", "sprintf", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t s_ptr = ctx->r[0];
        uint32_t fmt_ptr = ctx->r[1];
        const char* src_fmt = (fmt_ptr >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + fmt_ptr) : "";
        char* dest = (s_ptr >= 0x10000) ? reinterpret_cast<char*>(mem.get_base() + s_ptr) : nullptr;
        ctx->r[0] = static_cast<uint32_t>(guest_vsnprintf(mem, dest, 4096, src_fmt, ctx, 2));
    });

    register_handler(0x9A004680, "SceLibc", "printf", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t fmt_ptr = ctx->r[0];
        const char* src_fmt = (fmt_ptr >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + fmt_ptr) : "";
        char buf[1024];
        int written = guest_vsnprintf(mem, buf, sizeof(buf), src_fmt, ctx, 1);
        std::cout << buf;
        ctx->r[0] = static_cast<uint32_t>(written);
    });

    register_handler(0xA1BFF606, "SceLibc", "snprintf", [=](CPUContext* ctx, PALMemory& mem) {
        uint32_t s_ptr = ctx->r[0];
        size_t maxlen = ctx->r[1];
        uint32_t fmt_ptr = ctx->r[2];
        const char* src_fmt = (fmt_ptr >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + fmt_ptr) : "";
        char* dest = (s_ptr >= 0x10000) ? reinterpret_cast<char*>(mem.get_base() + s_ptr) : nullptr;
        ctx->r[0] = static_cast<uint32_t>(guest_vsnprintf(mem, dest, maxlen, src_fmt, ctx, 3));
    });

    // SceRtc
    register_handler(0x0572EDDC, "SceRtcUser", "sceRtcGetCurrentClockLocalTime", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t time_ptr = ctx->r[0];
        if (time_ptr >= 0x10000) {
            auto now = std::chrono::system_clock::now();
            auto us = std::chrono::duration_cast<std::chrono::microseconds>(now.time_since_epoch()).count();
            std::time_t tt = static_cast<std::time_t>(us / 1000000);
            std::tm tm_buf{};
            localtime_r(&tt, &tm_buf);
            mem.write16(time_ptr + 0, static_cast<uint16_t>(tm_buf.tm_year + 1900));
            mem.write16(time_ptr + 2, static_cast<uint16_t>(tm_buf.tm_mon + 1));
            mem.write16(time_ptr + 4, static_cast<uint16_t>(tm_buf.tm_mday));
            mem.write16(time_ptr + 6, static_cast<uint16_t>(tm_buf.tm_hour));
            mem.write16(time_ptr + 8, static_cast<uint16_t>(tm_buf.tm_min));
            mem.write16(time_ptr + 10, static_cast<uint16_t>(tm_buf.tm_sec));
            mem.write32(time_ptr + 12, static_cast<uint32_t>(us % 1000000));
        }
        ctx->r[0] = 0;
    });

    register_handler(0x23F79274, "SceRtcUser", "sceRtcGetCurrentTick", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tick_ptr = ctx->r[0];
        if (tick_ptr >= 0x10000) {
            auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            // Microseconds from 0001-01-01 to 1970-01-01 = 62135596800000000ULL
            mem.write64(tick_ptr, 62135596800000000ULL + us);
        }
        ctx->r[0] = 0;
    });

    register_handler(0xCDDD25FE, "SceRtcUser", "sceRtcGetCurrentNetworkTick", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t tick_ptr = ctx->r[0];
        if (tick_ptr >= 0x10000) {
            auto us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::system_clock::now().time_since_epoch()).count());
            mem.write64(tick_ptr, 62135596800000000ULL + us);
        }
        ctx->r[0] = 0;
    });

    register_handler(0x3AAD41B0, "SceLibc", "srand", [](CPUContext* ctx, PALMemory& mem) {
        std::srand(ctx->r[0]);
    });

    register_handler(0xC0883865, "SceLibc", "rand", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = std::rand();
    });

    register_handler(0x8AECC873, "SceLibc", "strlen", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t str_ptr = ctx->r[0];
        const char* s = reinterpret_cast<const char*>(mem.get_base() + str_ptr);
        ctx->r[0] = std::strlen(s);
    });

    register_handler(0x85B924B7, "SceLibc", "strcpy", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0];
        uint32_t src = ctx->r[1];
        char* d = reinterpret_cast<char*>(mem.get_base() + dest);
        const char* s = reinterpret_cast<const char*>(mem.get_base() + src);
        std::strcpy(d, s);
        ctx->r[0] = dest;
    });

    register_handler(0xD72ED3E9, "SceLibstdcxx", "_ZSt14_Random_devicev", [](CPUContext* ctx, PALMemory&) {
        static std::random_device rd;
        ctx->r[0] = rd();
    });
    register_handler(0xFBA69BC2, "SceLibc", "strncat", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0];
        uint32_t src = ctx->r[1];
        uint32_t n = ctx->r[2];
        if (dest >= 0x10000 && src >= 0x10000) {
            char* d = reinterpret_cast<char*>(mem.get_base() + dest);
            const char* s = reinterpret_cast<const char*>(mem.get_base() + src);
            std::strncat(d, s, n);
        }
        ctx->r[0] = dest;
    });
    register_handler(0x158FD052, "SceLibc", "strncat_s", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], destsz = ctx->r[1], src = ctx->r[2], count = ctx->r[3];
        if (dest < 0x10000 || src < 0x10000 || destsz == 0) { ctx->r[0] = 22; return; }
        char* d = reinterpret_cast<char*>(mem.get_base() + dest);
        const char* s = reinterpret_cast<const char*>(mem.get_base() + src);
        size_t dlen = strnlen(d, destsz);
        if (dlen >= destsz) { ctx->r[0] = 22; return; }
        size_t avail = destsz - dlen - 1;
        size_t to_copy = std::min<size_t>(strnlen(s, count), avail);
        std::memcpy(d + dlen, s, to_copy);
        d[dlen + to_copy] = '\0';
        ctx->r[0] = 0;
    });
    register_handler(0x1A1B1D71, "SceLibc", "strncpy_s", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], destsz = ctx->r[1], src = ctx->r[2], count = ctx->r[3];
        if (dest < 0x10000 || src < 0x10000 || destsz == 0) { ctx->r[0] = 22; return; }
        char* d = reinterpret_cast<char*>(mem.get_base() + dest);
        const char* s = reinterpret_cast<const char*>(mem.get_base() + src);
        size_t to_copy = std::min<size_t>(strnlen(s, count), destsz - 1);
        std::memcpy(d, s, to_copy);
        d[to_copy] = '\0';
        ctx->r[0] = 0;
    });
    register_handler(0xC4A0D730, "SceLibc", "strcpy_s", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], destsz = ctx->r[1], src = ctx->r[2];
        if (dest < 0x10000 || src < 0x10000 || destsz == 0) { ctx->r[0] = 22; return; }
        char* d = reinterpret_cast<char*>(mem.get_base() + dest);
        const char* s = reinterpret_cast<const char*>(mem.get_base() + src);
        size_t to_copy = std::min<size_t>(strnlen(s, destsz - 1), destsz - 1);
        std::memcpy(d, s, to_copy);
        d[to_copy] = '\0';
        ctx->r[0] = 0;
    });
    register_handler(0xE71C5CDE, "SceLibc", "_Stoul", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s_va = ctx->r[0];
        uint32_t endptr_va = ctx->r[1];
        int base = static_cast<int>(ctx->r[2]);
        if (s_va < 0x10000) { ctx->r[0] = 0; return; }
        const char* s = reinterpret_cast<const char*>(mem.get_base() + s_va);
        char* end = nullptr;
        unsigned long val = std::strtoul(s, &end, base);
        if (endptr_va >= 0x10000) {
            uint32_t end_va = end ? static_cast<uint32_t>(s_va + (end - s)) : s_va;
            mem.write32(endptr_va, end_va);
        }
        ctx->r[0] = static_cast<uint32_t>(val);
    });
    register_handler(0xBF94193B, "SceLibc", "_Stod", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s_va = ctx->r[0];
        uint32_t endptr_va = ctx->r[1];
        int32_t pten = static_cast<int32_t>(ctx->r[2]);
        double val = 0.0;
        if (s_va >= 0x10000) {
            const char* s = reinterpret_cast<const char*>(mem.get_base() + s_va);
            char* end = nullptr;
            val = std::strtod(s, &end);
            if (pten != 0) val *= std::pow(10.0, static_cast<double>(pten));
            if (endptr_va >= 0x10000) {
                uint32_t end_va = end ? static_cast<uint32_t>(s_va + (end - s)) : s_va;
                mem.write32(endptr_va, end_va);
            }
        }
        ctx->vfp.d[0] = val;
        uint64_t bits = 0;
        std::memcpy(&bits, &val, 8);
        ctx->r[0] = static_cast<uint32_t>(bits & 0xFFFFFFFFu);
        ctx->r[1] = static_cast<uint32_t>(bits >> 32);
    });
    register_handler(0x2F3E5B16, "SceLibc", "memchr", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ptr_va = ctx->r[0];
        int c = static_cast<int>(ctx->r[1] & 0xFFu);
        uint32_t n = ctx->r[2];
        if (ptr_va < 0x10000 || n == 0) { ctx->r[0] = 0; return; }
        const void* base = mem.get_base() + ptr_va;
        const void* found = std::memchr(base, c, n);
        ctx->r[0] = found ? static_cast<uint32_t>(ptr_va + (static_cast<const uint8_t*>(found) - static_cast<const uint8_t*>(base))) : 0;
    });
    register_handler(0x8E5A06C5, "SceLibc", "abs", [](CPUContext* ctx, PALMemory&) {
        int32_t v = static_cast<int32_t>(ctx->r[0]);
        ctx->r[0] = static_cast<uint32_t>(v < 0 ? -v : v);
    });
    register_handler(0x826BBBAF, "SceLibc", "exit", [](CPUContext* ctx, PALMemory&) {
        std::cout << "[SceLibc] exit(" << static_cast<int32_t>(ctx->r[0]) << ")\n";
        std::_Exit(static_cast<int>(ctx->r[0]));
    });
    register_handler(0xE0C79764, "SceLibc", "fprintf", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) {
            std::cout << "[SceLibc::fprintf] " << reinterpret_cast<const char*>(mem.get_base() + ctx->r[1]) << "\n";
        }
        ctx->r[0] = 0;
    });
    register_handler(0xF7915685, "SceLibc", "vfprintf", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) {
            std::cout << "[SceLibc::vfprintf] " << reinterpret_cast<const char*>(mem.get_base() + ctx->r[1]) << "\n";
        }
        ctx->r[0] = 0;
    });
    register_handler(0xFA26BC62, "SceLibKernel", "sceClibPrintf", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) {
            std::cout << "[SceClib] " << reinterpret_cast<const char*>(mem.get_base() + ctx->r[0]);
        }
        ctx->r[0] = 0;
    });
    register_handler(0x4C4672BF, "SceLibKernel", "sceKernelGetProcessTime", [](CPUContext* ctx, PALMemory& mem) {
        // int sceKernelGetProcessTime(SceKernelSysClock *pSysClock)
        uint32_t clock_ptr = ctx->r[0];
        uint64_t us = g_vclock.get();
        if (clock_ptr >= 0x10000) mem.write64(clock_ptr, us);
        ctx->r[0] = 0;
    });
    register_handler(0xE4531F85, "SceLibc", "_Assert", [](CPUContext* ctx, PALMemory& mem) {
        const char* expr = (ctx->r[0] >= 0x10000) ? reinterpret_cast<const char*>(mem.get_base() + ctx->r[0]) : "?";
        std::cerr << "[SceLibc::_Assert] " << expr << "\n";
        ctx->r[0] = 0;
    });
    register_handler(0x64B34449, "SceLibc", "memcpy_s", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], destsz = ctx->r[1], src = ctx->r[2], count = ctx->r[3];
        if (dest < 0x10000 || src < 0x10000 || count > destsz) { ctx->r[0] = 22; return; }
        if (count > 0) std::memcpy(mem.get_base() + dest, mem.get_base() + src, count);
        ctx->r[0] = 0;
    });
    register_handler(0xB6DA8C56, "SceLibc", "strnlen_s", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s = ctx->r[0], maxsz = ctx->r[1];
        if (s < 0x10000 || maxsz == 0) { ctx->r[0] = 0; return; }
        ctx->r[0] = static_cast<uint32_t>(strnlen(reinterpret_cast<const char*>(mem.get_base() + s), maxsz));
    });
    register_handler(0x1B58FA3B, "SceLibc", "strcmp", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s1 = ctx->r[0], s2 = ctx->r[1];
        if (s1 < 0x10000 || s2 < 0x10000) { ctx->r[0] = (s1 == s2) ? 0 : (s1 < s2 ? -1 : 1); return; }
        ctx->r[0] = static_cast<uint32_t>(std::strcmp(
            reinterpret_cast<const char*>(mem.get_base() + s1),
            reinterpret_cast<const char*>(mem.get_base() + s2)));
    });
    register_handler(0x1434FA46, "SceLibc", "strcat", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], src = ctx->r[1];
        if (dest >= 0x10000 && src >= 0x10000) {
            std::strcat(reinterpret_cast<char*>(mem.get_base() + dest),
                        reinterpret_cast<const char*>(mem.get_base() + src));
        }
        ctx->r[0] = dest;
    });
    register_handler(0x9F87712D, "SceLibc", "strncpy", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dest = ctx->r[0], src = ctx->r[1], n = ctx->r[2];
        if (dest >= 0x10000 && src >= 0x10000) {
            std::strncpy(reinterpret_cast<char*>(mem.get_base() + dest),
                         reinterpret_cast<const char*>(mem.get_base() + src), n);
        }
        ctx->r[0] = dest;
    });
    register_handler(0xB9336E16, "SceLibc", "strchr", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s = ctx->r[0]; int c = static_cast<int>(ctx->r[1]);
        if (s < 0x10000) { ctx->r[0] = 0; return; }
        const char* base = reinterpret_cast<const char*>(mem.get_base() + s);
        const char* p = std::strchr(base, c);
        ctx->r[0] = p ? (s + static_cast<uint32_t>(p - base)) : 0;
    });
    register_handler(0xCEFDD143, "SceLibc", "strrchr", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s = ctx->r[0]; int c = static_cast<int>(ctx->r[1]);
        if (s < 0x10000) { ctx->r[0] = 0; return; }
        const char* base = reinterpret_cast<const char*>(mem.get_base() + s);
        const char* p = std::strrchr(base, c);
        ctx->r[0] = p ? (s + static_cast<uint32_t>(p - base)) : 0;
    });
    register_handler(0x7747F6D7, "SceLibc", "memcmp", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s1 = ctx->r[0], s2 = ctx->r[1], n = ctx->r[2];
        if (n == 0) { ctx->r[0] = 0; return; }
        if (s1 < 0x10000 || s2 < 0x10000) { ctx->r[0] = (s1 == s2) ? 0 : (s1 < s2 ? -1 : 1); return; }
        ctx->r[0] = static_cast<uint32_t>(std::memcmp(mem.get_base() + s1, mem.get_base() + s2, n));
    });
    register_handler(0xAF5C218D, "SceLibc", "memmove", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t dst = ctx->r[0], src = ctx->r[1], n = ctx->r[2];
        if (n > 0 && dst >= 0x10000 && src >= 0x10000) {
            std::memmove(mem.get_base() + dst, mem.get_base() + src, n);
        }
        ctx->r[0] = dst;
    });

    // SceVideodecUser (Criware Mana H.264 / AVC decoder)
    // SceVideodecUser (Criware Mana H.264 / AVC decoder backed by FFmpeg libavcodec)
    struct AvcDecState {
        AVCodecContext* ctx = nullptr;
        AVFrame* frame = nullptr;
        AVPacket* pkt = nullptr;
        SwsContext* sws = nullptr;
        int sws_w = 0, sws_h = 0, sws_dst_w = 0, sws_dst_h = 0;
        AVPixelFormat sws_dst_fmt = AV_PIX_FMT_NONE;
        uint32_t max_w = 960, max_h = 544;
        uint32_t decoded_frames = 0;
        std::mutex mtx;
        ~AvcDecState() {
            if (sws) sws_freeContext(sws);
            if (frame) av_frame_free(&frame);
            if (pkt) av_packet_free(&pkt);
            if (ctx) avcodec_free_context(&ctx);
        }
    };
    static std::unordered_map<uint32_t, std::shared_ptr<AvcDecState>> g_avc_decoders;
    static std::mutex g_avc_mtx;
    static uint32_t g_next_avc_handle = 0x56440001u;

    auto avc_decode_common = [](uint32_t ctrl_ptr, uint32_t au_ptr, uint32_t arr_pic_ptr, PALMemory& mem) -> int {
        if (ctrl_ptr < 0x10000 || arr_pic_ptr < 0x10000) return 0;
        uint32_t handle = mem.read32(ctrl_ptr);
        std::shared_ptr<AvcDecState> dec;
        {
            std::lock_guard<std::mutex> lk(g_avc_mtx);
            auto it = g_avc_decoders.find(handle);
            if (it != g_avc_decoders.end()) dec = it->second;
        }
        if (!dec || !dec->ctx) {
            mem.write32(arr_pic_ptr, 0);
            return 0;
        }
        std::lock_guard<std::mutex> dlk(dec->mtx);
        if (au_ptr >= 0x10000) {
            uint32_t pts_hi = mem.read32(au_ptr + 0x00);
            uint32_t pts_lo = mem.read32(au_ptr + 0x04);
            uint32_t es_va  = mem.read32(au_ptr + 0x10);
            uint32_t es_sz  = mem.read32(au_ptr + 0x14);
            if (es_va >= 0x10000 && es_sz > 0 && es_sz < 0x400000) {
                av_packet_unref(dec->pkt);
                if (av_new_packet(dec->pkt, static_cast<int>(es_sz)) == 0) {
                    std::memcpy(dec->pkt->data, mem.get_base() + es_va, es_sz);
                    dec->pkt->pts = (static_cast<int64_t>(pts_hi) << 32) | pts_lo;
                    avcodec_send_packet(dec->ctx, dec->pkt);
                }
            }
        }
        int r = avcodec_receive_frame(dec->ctx, dec->frame);
        if (r == 0) {
            uint32_t pic_arr_va = mem.read32(arr_pic_ptr + 0x08);
            uint32_t pic_va = (pic_arr_va >= 0x10000) ? mem.read32(pic_arr_va) : 0;
            if (pic_va >= 0x10000) {
                uint32_t pix_type = mem.read32(pic_va + 0x04);
                uint32_t pitch    = mem.read32(pic_va + 0x08);
                uint32_t dst_w    = mem.read32(pic_va + 0x0C);
                uint32_t dst_h    = mem.read32(pic_va + 0x10);
                uint32_t out_va   = mem.read32(pic_va + 0x3C);
                if (dst_w == 0) dst_w = static_cast<uint32_t>(dec->frame->width);
                if (dst_h == 0) dst_h = static_cast<uint32_t>(dec->frame->height);
                if (pitch == 0) pitch = dst_w;

                mem.write32(pic_va + 0x14, static_cast<uint32_t>(dec->frame->width));
                mem.write32(pic_va + 0x18, static_cast<uint32_t>(dec->frame->height));
                int64_t fpts = dec->frame->pts;
                if (fpts != AV_NOPTS_VALUE) {
                    mem.write32(pic_va + 0x5C, static_cast<uint32_t>((static_cast<uint64_t>(fpts) >> 32) & 0xFFFFFFFFu));
                    mem.write32(pic_va + 0x60, static_cast<uint32_t>(static_cast<uint64_t>(fpts) & 0xFFFFFFFFu));
                }

                if (out_va >= 0x10000 && out_va < 0xF0000000u) {
                    AVPixelFormat dst_fmt = AV_PIX_FMT_RGBA;
                    if (pix_type == 0x08u) dst_fmt = AV_PIX_FMT_BGRA;
                    else if (pix_type & 0x10u) dst_fmt = AV_PIX_FMT_YUV420P;
                    else if (pix_type & 0x20u) dst_fmt = AV_PIX_FMT_NV12;

                    if (!dec->sws || dec->sws_w != dec->frame->width || dec->sws_h != dec->frame->height ||
                        dec->sws_dst_w != static_cast<int>(dst_w) || dec->sws_dst_h != static_cast<int>(dst_h) ||
                        dec->sws_dst_fmt != dst_fmt) {
                        if (dec->sws) sws_freeContext(dec->sws);
                        dec->sws = sws_getContext(
                            dec->frame->width, dec->frame->height, static_cast<AVPixelFormat>(dec->frame->format),
                            static_cast<int>(dst_w), static_cast<int>(dst_h), dst_fmt,
                            SWS_FAST_BILINEAR, nullptr, nullptr, nullptr);
                        dec->sws_w = dec->frame->width;
                        dec->sws_h = dec->frame->height;
                        dec->sws_dst_w = static_cast<int>(dst_w);
                        dec->sws_dst_h = static_cast<int>(dst_h);
                        dec->sws_dst_fmt = dst_fmt;
                    }
                    if (dec->sws) {
                        uint8_t* dst_base = mem.get_base() + out_va;
                        uint8_t* dst_data[4] = {};
                        int dst_linesize[4] = {};
                        if (dst_fmt == AV_PIX_FMT_RGBA || dst_fmt == AV_PIX_FMT_BGRA) {
                            dst_data[0] = dst_base;
                            dst_linesize[0] = static_cast<int>(pitch * 4);
                        } else if (dst_fmt == AV_PIX_FMT_YUV420P) {
                            uint32_t y_sz = pitch * dst_h;
                            uint32_t uv_sz = (pitch / 2) * (dst_h / 2);
                            dst_data[0] = dst_base;
                            dst_data[1] = dst_base + y_sz;
                            dst_data[2] = dst_base + y_sz + uv_sz;
                            dst_linesize[0] = static_cast<int>(pitch);
                            dst_linesize[1] = static_cast<int>(pitch / 2);
                            dst_linesize[2] = static_cast<int>(pitch / 2);
                        } else { // NV12
                            dst_data[0] = dst_base;
                            dst_data[1] = dst_base + pitch * dst_h;
                            dst_linesize[0] = static_cast<int>(pitch);
                            dst_linesize[1] = static_cast<int>(pitch);
                        }
                        sws_scale(dec->sws, dec->frame->data, dec->frame->linesize, 0, dec->frame->height, dst_data, dst_linesize);
                        GPURenderer::instance().invalidate_texture_data(out_va);
                    }
                }
                dec->decoded_frames++;
                if (dec->decoded_frames == 1) {
                    std::cout << "[SceVideodec] First H.264 frame decoded! " << dec->frame->width << "x" << dec->frame->height
                              << " pix_type=0x" << std::hex << pix_type << " out_va=0x" << out_va << std::dec << "\n";
                }
                uint32_t cur_out = mem.read32(arr_pic_ptr);
                mem.write32(arr_pic_ptr, cur_out + 1);
            }
        }
        return 0;
    };

    register_handler(0xF1AF65A3, "SceVideodecUser", "sceVideodecInitLibrary", [](CPUContext* ctx, PALMemory&) {
        std::cout << "[SceVideodec] InitLibrary codec=0x" << std::hex << ctx->r[0] << std::dec << "\n";
        ctx->r[0] = 0;
    });
    register_handler(0x3A5F4924, "SceVideodecUser", "sceVideodecTermLibrary", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x6731BB2D, "SceVideodecUser", "sceVideodecQueryMemSize", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t size_out = ctx->r[2];
        if (size_out >= 0x10000) mem.write32(size_out, 0x400000);
        ctx->r[0] = 0;
    });
    register_handler(0x97E95EDB, "SceVideodecUser", "sceAvcdecQueryDecoderMemSize", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t info_ptr = ctx->r[2];
        if (info_ptr >= 0x10000) mem.write32(info_ptr, 0x400000);
        ctx->r[0] = 0;
    });
    register_handler(0xE82BB69B, "SceVideodecUser", "sceAvcdecCreateDecoder", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ctrl_ptr = ctx->r[1];
        uint32_t query_ptr = ctx->r[2];
        auto dec = std::make_shared<AvcDecState>();
        if (query_ptr >= 0x10000) {
            dec->max_w = mem.read32(query_ptr + 0);
            dec->max_h = mem.read32(query_ptr + 4);
        }
        const AVCodec* codec = avcodec_find_decoder(AV_CODEC_ID_H264);
        if (codec) {
            dec->ctx = avcodec_alloc_context3(codec);
            if (dec->ctx) {
                dec->ctx->thread_count = 2;
                if (avcodec_open2(dec->ctx, codec, nullptr) == 0) {
                    dec->frame = av_frame_alloc();
                    dec->pkt = av_packet_alloc();
                } else {
                    avcodec_free_context(&dec->ctx);
                }
            }
        }
        uint32_t handle = 0;
        {
            std::lock_guard<std::mutex> lk(g_avc_mtx);
            handle = g_next_avc_handle++;
            g_avc_decoders[handle] = dec;
        }
        if (ctrl_ptr >= 0x10000) mem.write32(ctrl_ptr, handle);
        std::cout << "[SceVideodec] CreateDecoder " << dec->max_w << "x" << dec->max_h
                  << " -> handle=0x" << std::hex << handle << std::dec
                  << (dec->ctx ? " (FFmpeg H.264 OK)\n" : " (FFmpeg FAILED)\n");
        ctx->r[0] = 0;
    });
    register_handler(0x8A0E359E, "SceVideodecUser", "sceAvcdecDeleteDecoder", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ctrl_ptr = ctx->r[0];
        if (ctrl_ptr >= 0x10000) {
            uint32_t handle = mem.read32(ctrl_ptr);
            std::lock_guard<std::mutex> lk(g_avc_mtx);
            g_avc_decoders.erase(handle);
        }
        ctx->r[0] = 0;
    });
    register_handler(0xD6190A06, "SceVideodecUser", "sceAvcdecDecode", [=](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = avc_decode_common(ctx->r[0], ctx->r[1], ctx->r[2], mem);
    });
    register_handler(0x6C68A38F, "SceVideodecUser", "sceAvcdecDecodeNalAu", [=](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = avc_decode_common(ctx->r[0], ctx->r[1], ctx->r[2], mem);
    });
    register_handler(0xBA5A009B, "SceVideodecUser", "sceAvcdecDecodeWithWorkPicture", [=](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = avc_decode_common(ctx->r[0], ctx->r[1], ctx->r[2], mem);
    });
    register_handler(0xDDF41798, "SceVideodecUser", "sceAvcdecDecodeNalAuWithWorkPicture", [=](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = avc_decode_common(ctx->r[0], ctx->r[1], ctx->r[2], mem);
    });
    register_handler(0x25F31020, "SceVideodecUser", "sceAvcdecDecodeFlush", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t ctrl_ptr = ctx->r[0];
        if (ctrl_ptr >= 0x10000) {
            uint32_t handle = mem.read32(ctrl_ptr);
            std::lock_guard<std::mutex> lk(g_avc_mtx);
            auto it = g_avc_decoders.find(handle);
            if (it != g_avc_decoders.end() && it->second->ctx) {
                std::lock_guard<std::mutex> dlk(it->second->mtx);
                avcodec_flush_buffers(it->second->ctx);
            }
        }
        ctx->r[0] = 0;
    });
    register_handler(0x9648D853, "SceVideodecUser", "sceAvcdecDecodeStop", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t arr_pic_ptr = ctx->r[1];
        if (arr_pic_ptr >= 0x10000) mem.write32(arr_pic_ptr, 0);
        ctx->r[0] = 0;
    });
    register_handler(0x67AD42C3, "SceVideodecUser", "sceAvcdecDecodeStopWithWorkPicture", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t arr_pic_ptr = ctx->r[1];
        if (arr_pic_ptr >= 0x10000) mem.write32(arr_pic_ptr, 0);
        ctx->r[0] = 0;
    });
    register_handler(0x441673E3, "SceVideodecUser", "sceAvcdecDecodeAvailableSize", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0x100000;
    });
    register_handler(0xB2A428DB, "SceVideodecUser", "sceAvcdecCsc", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });
    register_handler(0x75803C83, "SceVideodecUser", "sceAvcdecSetDecodeMode", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0;
    });

    // SceNpTus (Title User Storage)
    register_handler(0xB2141F8D, "SceNpTus", "sceNpTusInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x7EDC33B3, "SceNpTus", "sceNpTusTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xF1D9529E, "SceNpTus", "sceNpTusCreateTitleCtx", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xD53D3692, "SceNpTus", "sceNpTusDeleteTitleCtx", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x99DC7420, "SceNpTus", "sceNpTusCreateRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xB46B5D7F, "SceNpTus", "sceNpTusDeleteRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x2C5F1162, "SceNpTus", "sceNpTusAbortRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xC003C588, "SceNpTus", "sceNpTusPollAsync", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x3907A8BC, "SceNpTus", "sceNpTusWaitAsync", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xC4BB64A7, "SceNpTus", "sceNpTusSetTimeout", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x88A2D551, "SceNpTus", "sceNpTusChangeModeForOtherSaveDataOwners", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });

    // SceNpManager extras
    register_handler(0x3C94B4B4, "SceNpManager", "sceNpManagerGetNpId", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t npid_ptr = ctx->r[0];
        if (npid_ptr >= 0x10000) {
            std::vector<uint8_t> z(36, 0);
            std::memcpy(z.data(), "Player", 6);
            mem.write_bytes(npid_ptr, z.data(), z.size());
        }
        ctx->r[0] = 0;
    });
    register_handler(0xFE835967, "SceNpManager", "sceNpManagerGetAccountRegion", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) { mem.write_bytes(ctx->r[0], "us\0\0", 4); }
        ctx->r[0] = 0;
    });
    register_handler(0x43DC48A1, "SceNpManager", "sceNpManagerGetCachedParam", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x60C575B1, "SceNpManager", "sceNpManagerGetChatRestrictionFlag", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0;
    });
    register_handler(0xAF0073B2, "SceNpManager", "sceNpManagerGetContentRatingFlag", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0);
        if (ctx->r[1] >= 0x10000) mem.write32(ctx->r[1], 18);
        ctx->r[0] = 0;
    });
    register_handler(0x54060DF6, "SceNpManager", "sceNpGetServiceState", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 1); // SCE_NP_SERVICE_STATE_SIGNED_OUT (0=UNKNOWN, 1=SIGNED_OUT, 2=SIGNED_IN, 3=ONLINE)
        ctx->r[0] = 0;
    });
    register_handler(0x44239C35, "SceNpManager", "sceNpRegisterServiceStateCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xD9E6E56C, "SceNpManager", "sceNpUnregisterServiceStateCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x19E40AE1, "SceNpManager", "sceNpTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xEA3CC286, "SceNet", "sceNetTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x0158B61B, "SceNpUtility", "sceNpLookupTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x7D140F70, "SceNpUtility", "sceNpWordFilterTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xB99958AE, "SceNpCommerce2", "sceNpCommerce2Term", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x380230A1, "SceNpMessage", "sceNpMessageTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x001254C2, "SceNpWebApi", "sceNpWebApiTerminate", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xA71E6847, "SceNpSnsFacebook", "sceNpSnsFacebookTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x6E195CD1, "SceNetAdhocMatching", "sceNetAdhocMatchingTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });

    // SceNetCtl
    register_handler(0x495CA1DB, "SceNetCtl", "sceNetCtlInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xCD188648, "SceNetCtl", "sceNetCtlTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xDFFC3ED4, "SceNetCtl", "sceNetCtlCheckCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x6D26AC68, "SceNetCtl", "sceNetCtlInetGetState", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0); // DISCONNECTED
        ctx->r[0] = 0;
    });
    register_handler(0xB26D07F3, "SceNetCtl", "sceNetCtlInetGetInfo", [](CPUContext* ctx, PALMemory&) {
        ctx->r[0] = 0x80412104; // SCE_NET_CTL_ERROR_NOT_AVAIL
    });
    register_handler(0x6B20EC02, "SceNetCtl", "sceNetCtlInetGetResult", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[1] >= 0x10000) mem.write32(ctx->r[1], 0);
        ctx->r[0] = 0;
    });
    register_handler(0xEAEE6185, "SceNetCtl", "sceNetCtlInetRegisterCallback", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[2] >= 0x10000) mem.write32(ctx->r[2], 1);
        ctx->r[0] = 0;
    });
    register_handler(0xD0C3BF3F, "SceNetCtl", "sceNetCtlInetUnregisterCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x0961A561, "SceNetCtl", "sceNetCtlAdhocGetState", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0;
    });
    register_handler(0x4DDD6149, "SceNetCtl", "sceNetCtlGetNatInfo", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0x80412104; });

    // SceHttp & SceSsl
    register_handler(0x214926D9, "SceHttp", "sceHttpInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xC9076666, "SceHttp", "sceHttpTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x62241DAB, "SceHttp", "sceHttpCreateTemplate", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xEC85ECFB, "SceHttp", "sceHttpDeleteTemplate", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xAEB3307E, "SceHttp", "sceHttpCreateConnection", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xC616C200, "SceHttp", "sceHttpCreateConnectionWithURL", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xF0F65C15, "SceHttp", "sceHttpDeleteConnection", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xB0284270, "SceHttp", "sceHttpCreateRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xBD5DA1D0, "SceHttp", "sceHttpCreateRequestWithURL", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0x3D3D29AD, "SceHttp", "sceHttpDeleteRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x3C733316, "SceSsl", "sceSslInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x03CE6E3A, "SceSsl", "sceSslTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });

    // SceNpBasic, SceNpScore, SceNpMatching2, SceNpSignaling, SceNpAuth
    register_handler(0xEFB91A99, "SceNpBasic", "sceNpBasicInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x389BCB3B, "SceNpBasic", "sceNpBasicTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x20146AEC, "SceNpBasic", "sceNpBasicCheckCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x26E6E048, "SceNpBasic", "sceNpBasicRegisterHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x050AE072, "SceNpBasic", "sceNpBasicUnregisterHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x3ADE3628, "SceNpBasic", "sceNpBasicRegisterInGameDataMessageHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x363FF161, "SceNpBasic", "sceNpBasicUnregisterInGameDataMessageHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xE02A445C, "SceNpBasic", "sceNpBasicRegisterJoinGameAckHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x2A764628, "SceNpBasic", "sceNpBasicUnregisterJoinGameAckHandler", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x51D75562, "SceNpBasic", "sceNpBasicSetInGamePresence", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xDF41F308, "SceNpBasic", "sceNpBasicGetFriendListEntryCount", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0;
    });
    register_handler(0x407E1E6F, "SceNpBasic", "sceNpBasicGetBlockListEntryCount", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[0] >= 0x10000) mem.write32(ctx->r[0], 0);
        ctx->r[0] = 0;
    });
    register_handler(0x0433069F, "SceNpScore", "sceNpScoreInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x2050F98F, "SceNpScore", "sceNpScoreTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x5685F225, "SceNpScore", "sceNpScoreCreateTitleCtx", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0xF52EA88A, "SceNpScore", "sceNpScoreDeleteTitleCtx", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xD30D1993, "SceNpScore", "sceNpScoreCreateRequest", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 1; });
    register_handler(0x5EF44841, "SceNpScore", "sceNpScoreSetTimeout", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xEBB1FE74, "SceNpMatching2", "sceNpMatching2Init", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x0124641C, "SceNpMatching2", "sceNpMatching2Term", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xADF578E1, "SceNpMatching2", "sceNpMatching2CreateContext", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[3] >= 0x10000) mem.write16(ctx->r[3], 1);
        ctx->r[0] = 0;
    });
    register_handler(0x368AA759, "SceNpMatching2", "sceNpMatching2DestroyContext", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xBB2E7559, "SceNpMatching2", "sceNpMatching2ContextStart", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xF9E35566, "SceNpMatching2", "sceNpMatching2RegisterContextCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x1C60BC5B, "SceNpMatching2", "sceNpMatching2RegisterSignalingCallback", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x4B6ACF47, "SceNpSignaling", "sceNpSignalingInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xBC892D18, "SceNpSignaling", "sceNpSignalingTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0xF77EF683, "SceNpSignaling", "sceNpSignalingCreateCtx", [](CPUContext* ctx, PALMemory& mem) {
        if (ctx->r[3] >= 0x10000) mem.write32(ctx->r[3], 1);
        ctx->r[0] = 0;
    });
    register_handler(0xEAA4B1F3, "SceNpSignaling", "sceNpSignalingDestroyCtx", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x441D8B4E, "SceNpCommon", "sceNpAuthInit", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });
    register_handler(0x6093B689, "SceNpCommon", "sceNpAuthTerm", [](CPUContext* ctx, PALMemory&) { ctx->r[0] = 0; });

    register_handler(0x0D5200CB, "SceLibc", "strstr", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t hay_va = ctx->r[0];
        uint32_t needle_va = ctx->r[1];
        if (hay_va < 0x10000 || needle_va < 0x10000) {
            ctx->r[0] = 0;
            return;
        }
        const char* hay = reinterpret_cast<const char*>(mem.get_base() + hay_va);
        const char* needle = reinterpret_cast<const char*>(mem.get_base() + needle_va);
        const char* found = std::strstr(hay, needle);
        ctx->r[0] = found ? (hay_va + static_cast<uint32_t>(found - hay)) : 0;
    });

    register_handler(0xE4299DCB, "SceLibc", "strncmp", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t s1_va = ctx->r[0];
        uint32_t s2_va = ctx->r[1];
        size_t n = ctx->r[2];
        if (n == 0 || s1_va < 0x10000 || s2_va < 0x10000) {
            ctx->r[0] = 0;
            return;
        }
        const char* s1 = reinterpret_cast<const char*>(mem.get_base() + s1_va);
        const char* s2 = reinterpret_cast<const char*>(mem.get_base() + s2_va);
        ctx->r[0] = static_cast<uint32_t>(std::strncmp(s1, s2, n));
    });

    // SceSysmem
    register_handler(0xB9D5EBDE, "SceSysmem", "sceKernelAllocMemBlock", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t name_ptr = ctx->r[0];
        uint32_t type = ctx->r[1];
        uint32_t size = ctx->r[2];
        std::string name = read_guest_string(mem, name_ptr);

        uint32_t uid;
        uint32_t base = 0;
        size_t aligned_size = (size + 0xFFF) & ~0xFFF;
        size_t alloc_step = (type == 0x09408060) ? ((aligned_size + 0xFFFF) & ~0xFFFF)
                                                 : ((aligned_size + 0xFFFFF) & ~0xFFFFF);
        bool reused = false;
        {
            std::lock_guard<std::mutex> lk(g_alloc_mtx);
            uid = g_next_uid++;
            // Best-fit reuse from freed blocks (prevents CDRAM/LPDDR bump allocator from overflowing
            // across level transitions in the 896 MB Switch window!)
            size_t best_idx = g_free_mem_blocks.size();
            size_t best_sz = ~size_t(0);
            for (size_t i = 0; i < g_free_mem_blocks.size(); ++i) {
                const auto& fb = g_free_mem_blocks[i];
                if (fb.type == type && fb.size >= alloc_step && fb.size < best_sz) {
                    best_sz = fb.size;
                    best_idx = i;
                }
            }
            if (best_idx < g_free_mem_blocks.size()) {
                base = g_free_mem_blocks[best_idx].va;
                alloc_step = g_free_mem_blocks[best_idx].size;
                g_free_mem_blocks.erase(g_free_mem_blocks.begin() + best_idx);
                reused = true;
            } else if (type == 0x09408060) {
                base = g_next_cdram_va;
                g_next_cdram_va += alloc_step;
            } else {
                if (g_next_alloc_va + aligned_size >= 0x88400000 && g_next_alloc_va < 0x90000000) {
                    g_next_alloc_va = 0x90000000;
                }
                base = g_next_alloc_va;
                g_next_alloc_va += alloc_step;
            }
            mem.commit(base, aligned_size, MemoryProt::ReadWrite);
            if (reused && !mem.is_invalid_range(base, aligned_size)) {
                std::memset(mem.get_base() + base, 0, aligned_size);
            }
            g_mem_blocks[uid] = MemBlock{base, alloc_step, type, name};
        }

        std::cout << "[SceSysmem] Alloc \"" << name << "\" type=0x" << std::hex << type
                  << " size=0x" << size << " -> base=0x" << base << " uid=0x" << uid
                  << (reused ? " (reused)" : "") << std::dec << "\n";

        ctx->r[0] = uid;
    });

    register_handler(0xB8EF5818, "SceSysmem", "sceKernelGetMemBlockBase", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        uint32_t basep_ptr = ctx->r[1];
        std::lock_guard<std::mutex> lk(g_alloc_mtx);
        auto it = g_mem_blocks.find(uid);
        if (it != g_mem_blocks.end() && basep_ptr != 0) {
            mem.write32(basep_ptr, it->second.va);
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80020001;
        }
    });

    register_handler(0xA91E15EE, "SceSysmem", "sceKernelFreeMemBlock", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t uid = ctx->r[0];
        std::lock_guard<std::mutex> lk(g_alloc_mtx);
        auto it = g_mem_blocks.find(uid);
        if (it != g_mem_blocks.end()) {
            uint32_t va = it->second.va;
            size_t sz = it->second.size;
            uint32_t ty = it->second.type;
#if !defined(__SWITCH__)
            mem.uncommit(va, sz);
#endif
            g_free_mem_blocks.push_back(FreeMemBlock{va, sz, ty});
            g_mem_blocks.erase(it);
            ctx->r[0] = 0;
        } else {
            ctx->r[0] = 0x80020001;
        }
    });

    register_handler(0x87CC580B, "SceSysmem", "sceKernelGetFreeMemorySize", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0x10000000;
    });

    // ScePower
    register_handler(0x3CE187B6, "ScePower", "scePowerSetConfigurationMode", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    // SceAppMgr
    register_handler(0xAFCEAB96, "SceAppMgr", "sceAppMgrAcquireBgmPort", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0xF3717E37, "SceAppMgr", "sceAppMgrReleaseBgmPort", [](CPUContext* ctx, PALMemory& mem) {
        ctx->r[0] = 0;
    });

    register_handler(0x5E86319A, "SceAppMgrUser", "_sceAppMgrGetAppState", [](CPUContext* ctx, PALMemory& mem) {
        uint32_t state_ptr = ctx->r[0];
        uint32_t state_sz = ctx->r[1];
        if (state_sz == 0 || state_sz > 0x400) state_sz = 0x80;
        if (state_ptr >= 0x10000) {
            std::vector<uint8_t> zeros(state_sz, 0);
            mem.write_bytes(state_ptr, zeros.data(), state_sz);
        }
        ctx->r[0] = 0;
    });

    seal_fast_table();
}

static std::mutex g_registry_mtx;

void HLERegistry::seal_fast_table() {
    std::lock_guard<std::mutex> lock(g_registry_mtx);
    m_flat_table.fill(FlatSlot{0, nullptr});
    if (m_handlers.size() >= (kFlatTableSize * 3) / 4) {
        m_sealed.store(false, std::memory_order_release);
        return;
    }
    for (const auto& kv : m_handlers) {
        uint32_t idx = (kv.first * 2654435761u) >> 21;
        while (m_flat_table[idx].fn != nullptr) {
            idx = (idx + 1u) & kFlatTableMask;
        }
        m_flat_table[idx].nid = kv.first;
        m_flat_table[idx].fn = &kv.second;
    }
    m_sealed.store(true, std::memory_order_release);
}

void HLERegistry::register_handler(uint32_t nid, const std::string& lib, const std::string& name, HleHandlerFn fn) {
    std::lock_guard<std::mutex> lock(g_registry_mtx);
    m_sealed.store(false, std::memory_order_release);
    m_handlers[nid] = std::move(fn);
    m_info[nid] = HleInfo{nid, lib, name};
}

void HLERegistry::dispatch(CPUContext* ctx, PALMemory& mem, uint32_t nid, uint32_t stub_va) {
    HleHandlerFn fn_copy;
    const HleHandlerFn* fn_ptr = nullptr;
    if (__builtin_expect(m_sealed.load(std::memory_order_acquire), 1)) {
        uint32_t idx = (nid * 2654435761u) >> 21;
        for (;;) {
            const FlatSlot& slot = m_flat_table[idx];
            if (__builtin_expect(slot.fn == nullptr, 0)) break;
            if (__builtin_expect(slot.nid == nid, 1)) {
                fn_ptr = slot.fn;
                break;
            }
            idx = (idx + 1u) & kFlatTableMask;
        }
    } else {
        std::lock_guard<std::mutex> lock(g_registry_mtx);
        auto it = m_handlers.find(nid);
        if (it != m_handlers.end()) { fn_copy = it->second; fn_ptr = &fn_copy; }
    }

    static const bool trace_hle  = (std::getenv("SK_TRACE_HLE")  != nullptr && std::string(std::getenv("SK_TRACE_HLE"))  == "1");
    static const bool trace_main = (std::getenv("SK_TRACE_MAIN") != nullptr && std::string(std::getenv("SK_TRACE_MAIN")) == "1");
    static const bool trace_np   = (std::getenv("SK_TRACE_NP")   != nullptr && std::string(std::getenv("SK_TRACE_NP"))   == "1");

    if (__builtin_expect(trace_hle || trace_main || trace_np, 0)) {
        uint64_t call_id = ++m_call_count;
        std::string lib = "UnknownLib", name = "UnknownFunc";
        {
            std::lock_guard<std::mutex> lock(g_registry_mtx);
            auto iit = m_info.find(nid);
            if (iit != m_info.end()) { lib = iit->second.library; name = iit->second.name; }
        }
        HLETracker::last_hle_name() = lib + "::" + name;
        HLETracker::last_hle_id() = call_id;
        HLETracker::current_ctx() = ctx;

        static std::atomic<int> s_post_np_trace{0};
        bool is_noisy = (nid == 0x6DC1F0D8 || nid == 0x9F87712D || nid == 0xF99ED5AC || nid == 0x72293931 ||
                         nid == 0x46E7BE7B || nid == 0x91FA6614 || nid == 0x67E7AB83 || nid == 0x10A2CA25 ||
                         nid == 0x169A1D58 || nid == 0xBDB32767 || nid == 0xEC94DFF7 || nid == 0x83C0E2AF ||
                         nid == 0x4CB87CA7 || nid == 0x5E86319A || nid == 0x3B0AE9A9 || nid == 0xEE0DBED9);
        bool trace_post_np = (trace_np && g_np_thread_started.load() && !is_noisy &&
                              (ctx->thread_id == 0x1005 || ctx->thread_id == 0x1000) &&
                              s_post_np_trace.fetch_add(1) < 50);

        if (trace_hle || (trace_main && ctx->thread_id == 0x1000) || trace_post_np) {
            static std::mutex g_dispatch_mtx;
            std::lock_guard<std::mutex> lock(g_dispatch_mtx);
            std::cout << "[HLE #" << call_id << " tid=0x" << std::hex << ctx->thread_id << "] " << lib << "::" << name
                      << " (0x" << std::uppercase << std::setfill('0') << std::setw(8) << nid << ") "
                      << "LR=0x" << ctx->r[14]
                      << " r0=0x" << ctx->r[0]
                      << " r1=0x" << ctx->r[1]
                      << " r2=0x" << ctx->r[2]
                      << " r3=0x" << ctx->r[3] << std::dec << "\n";
        }
    }

    if (__builtin_expect(fn_ptr != nullptr, 1)) {
        (*fn_ptr)(ctx, mem);
    } else {
        std::string lib = "UnknownLib", name = "UnknownFunc";
        {
            std::lock_guard<std::mutex> lock(g_registry_mtx);
            auto iit = m_info.find(nid);
            if (iit != m_info.end()) { lib = iit->second.library; name = iit->second.name; }
        }
        std::cerr << "\n[-] ERREUR : NID non implémenté !\n";
        std::cerr << "   Bibliothèque : " << lib << "\n";
        std::cerr << "   Fonction     : " << name << "\n";
        std::cerr << "   NID          : 0x" << std::hex << std::uppercase << nid << std::dec << "\n";
        std::exit(2);
    }
}

extern "C" void hle_dispatch_nid(CPUContext* ctx, PALMemory& mem, uint32_t nid, uint32_t stub_va) {
    HLERegistry::instance().dispatch(ctx, mem, nid, stub_va);
}
