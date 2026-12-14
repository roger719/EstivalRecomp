#include <iostream>
#include <fstream>
#include <vector>
#include <map>
#include <deque>
#include <mutex>
#include <exception>
#include <iomanip>
#include <cstdlib>
#include <cstring>
#include <cstdarg>
#include <thread>
#include <atomic>
#include <chrono>
#include <filesystem>
#if defined(__SWITCH__)
#include <switch.h>
#include <unistd.h>
#include <pthread.h>
#include <cstdio>
#endif
#include "cpu_context.h"
#include "pal/pal_memory.h"
#include "hle/hle_registry.h"
#include "hle/mod_manager.h"
#include "gpu/gpu_renderer.h"
#include "nlohmann/json.hpp"
#include "recomp_decls.h"
#include "stub_map.h"

using json = nlohmann::json;

ExclusiveMonitor g_exclusive_monitor;

extern void sub_811d0970(CPUContext* ctx, PALMemory& mem);
extern const char* pal_memory_last_error();

static std::map<uint32_t, std::string> g_nid_names;
static PALMemory* g_main_mem = nullptr;

#if defined(__SWITCH__)
class SwitchNullBuf : public std::streambuf {
protected:
    int overflow(int c) override { return c; }
    std::streamsize xsputn(const char*, std::streamsize n) override { return n; }
};

class SwitchLogBuf : public std::streambuf {
    std::ofstream m_file;
    std::string m_cur;
    std::mutex m_mtx;
    std::deque<std::string> m_recent;
public:
    void open(const std::string& path) {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (m_file.is_open()) m_file.close();
        m_file.open(path, std::ios::out | std::ios::trunc);
    }
    void push_line(const std::string& line) {
        std::lock_guard<std::mutex> lk(m_mtx);
        if (m_file.is_open()) { m_file << line << '\n'; m_file.flush(); }
        if (!line.empty()) {
            m_recent.push_back(line);
            if (m_recent.size() > 16) m_recent.pop_front();
        }
    }
    std::vector<std::string> recent_lines() {
        std::lock_guard<std::mutex> lk(m_mtx);
        return {m_recent.begin(), m_recent.end()};
    }
protected:
    std::streamsize xsputn(const char* s, std::streamsize n) override {
        std::lock_guard<std::mutex> lk(m_mtx);
        for (std::streamsize i = 0; i < n; ++i) {
            char c = s[i];
            if (c == '\n') {
                if (m_file.is_open()) { m_file << m_cur << '\n'; m_file.flush(); }
                if (!m_cur.empty()) {
                    m_recent.push_back(m_cur);
                    if (m_recent.size() > 16) m_recent.pop_front();
                    m_cur.clear();
                }
            } else if (c != '\r') {
                m_cur.push_back(c);
            }
        }
        return n;
    }
    int overflow(int c) override {
        if (c == EOF) return 0;
        char ch = static_cast<char>(c);
        xsputn(&ch, 1);
        return c;
    }
};

static SwitchLogBuf g_switch_log_buf;
static SwitchNullBuf g_switch_null_buf;
static bool g_switch_console_active = false;
static std::atomic<bool> g_switch_fatal{false};
static std::mutex g_switch_fatal_mtx;
static std::string g_switch_fatal_title;
static std::string g_switch_fatal_detail;
static std::thread::id g_switch_main_tid;
static const char* volatile g_boot_stage = "[0/6] Demarrage";
static uint32_t volatile g_init_array_idx = 0;

// 16 MB NV transfer memory for Mesa nouveau OpenGL on real Switch Tegra X1 hardware
extern "C" {
    u32 __nx_nv_transfermem_size = 0x1000000;
    alignas(16) u8 __nx_exception_stack[0x10000];
    u64 __nx_exception_stack_size = sizeof(__nx_exception_stack);
}

void switch_set_boot_stage(const char* stage) {
    g_boot_stage = stage;
    g_switch_log_buf.push_line(stage);
}

static void switch_console_start() {
    if (!g_switch_console_active) {
        consoleInit(nullptr);
        g_switch_console_active = true;
    }
}

static void switch_console_stop() {
    if (g_switch_console_active) {
        consoleExit(nullptr);
        g_switch_console_active = false;
    }
}

static void switch_boot_print(const char* fmt, ...) {
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    g_switch_log_buf.push_line(buf);
    if (g_switch_console_active) {
        std::printf("%s\n", buf);
        consoleUpdate(nullptr);
    }
}

static const char* switch_exc_desc_name(u32 desc) {
    switch (desc) {
        case ThreadExceptionDesc_InstructionAbort: return "InstructionAbort (0x100)";
        case ThreadExceptionDesc_Other:            return "DataAbort / SIGSEGV (0x101)";
        case ThreadExceptionDesc_MisalignedPC:     return "MisalignedPC (0x102)";
        case ThreadExceptionDesc_MisalignedSP:     return "MisalignedSP (0x103)";
        case ThreadExceptionDesc_Trap:             return "Trap / IllegalInst (0x104)";
        case ThreadExceptionDesc_SError:           return "SError (0x106)";
        case ThreadExceptionDesc_BadSVC:           return "BadSVC (0x301)";
        default:                                   return "Exception inconnue";
    }
}

extern "C" void __libnx_exception_handler(ThreadExceptionDump* ctx) {
    // Save crash dump to SD card first (best effort)
    const char* stage = g_boot_stage ? g_boot_stage : "(inconnu)";
    u64 pc  = ctx ? ctx->pc.x  : 0;
    u64 lr  = ctx ? ctx->lr.x  : 0;
    u64 sp  = ctx ? ctx->sp.x  : 0;
    u64 far = ctx ? ctx->far.x : 0;
    u32 desc = ctx ? ctx->error_desc : 0;
    u32 esr  = ctx ? ctx->esr : 0;
    u64 x0 = ctx ? ctx->cpu_gprs[0].x : 0;
    u64 x1 = ctx ? ctx->cpu_gprs[1].x : 0;
    u64 x2 = ctx ? ctx->cpu_gprs[2].x : 0;
    u64 x3 = ctx ? ctx->cpu_gprs[3].x : 0;

    u64 guest_far = 0;
    bool far_in_guest = false;
    if (g_main_mem && g_main_mem->get_base()) {
        u64 base = reinterpret_cast<u64>(g_main_mem->get_base());
        if (far >= base && (far - base) < 0x100000000ULL) {
            guest_far = far - base;
            far_in_guest = true;
        }
    }

    FILE* cf = std::fopen("sk_crash.log", "w");
    if (!cf) cf = std::fopen("sdmc:/switch/sk_estival_versus/sk_crash.log", "w");
    if (cf) {
        std::fprintf(cf, "=== SK-Recomp Switch CRASH ===\n");
        std::fprintf(cf, "Stage : %s (init_array=%u)\n", stage, (unsigned)g_init_array_idx);
        std::fprintf(cf, "Type  : %s (desc=0x%x, esr=0x%08x)\n", switch_exc_desc_name(desc), desc, esr);
        std::fprintf(cf, "PC    : 0x%016llx\n", (unsigned long long)pc);
        std::fprintf(cf, "LR    : 0x%016llx\n", (unsigned long long)lr);
        std::fprintf(cf, "EH    : 0x%016llx\n", (unsigned long long)(uintptr_t)&__libnx_exception_handler);
        std::fprintf(cf, "SP    : 0x%016llx\n", (unsigned long long)sp);
        std::fprintf(cf, "FAR   : 0x%016llx%s\n", (unsigned long long)far, far_in_guest ? " (GUEST)" : "");
        if (far_in_guest) std::fprintf(cf, "GuestVA: 0x%08llx\n", (unsigned long long)guest_far);
        std::fprintf(cf, "X0..3 : 0x%llx 0x%llx 0x%llx 0x%llx\n",
                     (unsigned long long)x0, (unsigned long long)x1,
                     (unsigned long long)x2, (unsigned long long)x3);
        std::fclose(cf);
    }

    // Reclaim NWindow for text console so the crash is ALWAYS visible on screen
    if (!g_switch_console_active) {
        NWindow* nw = nwindowGetDefault();
        if (nw) nwindowReleaseBuffers(nw);
        consoleInit(nullptr);
        g_switch_console_active = true;
    }

    std::printf(CONSOLE_ESC(2J) CONSOLE_ESC(H));
    std::printf(CONSOLE_RED "========================================================================\n");
    std::printf("  SENRAN KAGURA: ESTIVAL VERSUS - CRASH MATERIEL INTERCEPTE\n");
    std::printf("========================================================================\n" CONSOLE_RESET);
    std::printf(CONSOLE_YELLOW "\n  Etape : %s (init_array=%u)\n" CONSOLE_RESET, stage, (unsigned)g_init_array_idx);
    std::printf("  Type  : %s\n", switch_exc_desc_name(desc));
    std::printf("  ESR   : 0x%08x\n", esr);
    std::printf("  PC    : 0x%016llx\n", (unsigned long long)pc);
    std::printf("  LR    : 0x%016llx\n", (unsigned long long)lr);
    std::printf("  SP    : 0x%016llx\n", (unsigned long long)sp);
    std::printf("  FAR   : 0x%016llx\n", (unsigned long long)far);
    if (far_in_guest) {
        std::printf(CONSOLE_YELLOW "  Guest : 0x%08llx\n" CONSOLE_RESET, (unsigned long long)guest_far);
    }
    std::printf("  X0-X3 : 0x%llx  0x%llx\n          0x%llx  0x%llx\n",
                (unsigned long long)x0, (unsigned long long)x1,
                (unsigned long long)x2, (unsigned long long)x3);

    auto recent = g_switch_log_buf.recent_lines();
    if (!recent.empty()) {
        std::printf("\n" CONSOLE_CYAN "  --- Journal recent ---\n" CONSOLE_RESET);
        size_t start = (recent.size() > 8) ? (recent.size() - 8) : 0;
        for (size_t i = start; i < recent.size(); ++i) {
            std::string line = recent[i];
            if (line.size() > 74) line.resize(74);
            std::printf("  %s\n", line.c_str());
        }
    }
    std::printf("\n" CONSOLE_GREEN "  Sauvegarde dans sk_crash.log - Appuyez sur (+) pour quitter.\n" CONSOLE_RESET);
    consoleUpdate(nullptr);

    PadState crash_pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&crash_pad);
    while (appletMainLoop()) {
        padUpdate(&crash_pad);
        if (padGetButtonsDown(&crash_pad) & (HidNpadButton_Plus | HidNpadButton_B)) break;
        consoleUpdate(nullptr);
    }
    consoleExit(nullptr);
    svcExitProcess();
}

static const char* switch_applet_type_name(AppletType t) {
    switch (t) {
        case AppletType_Application:        return "Application (Full RAM)";
        case AppletType_SystemApplication:  return "SystemApplication (Full RAM)";
        case AppletType_LibraryApplet:      return "LibraryApplet (Album / RAM limitee!)";
        case AppletType_OverlayApplet:      return "OverlayApplet (RAM limitee!)";
        case AppletType_SystemApplet:       return "SystemApplet (RAM limitee!)";
        default:                            return "Inconnu";
    }
}

static void switch_show_fatal_screen(const std::string& title, const std::string& detail) {
    if (GPURenderer::instance().is_initialized()) {
        GPURenderer::instance().shutdown();
    }
    switch_console_start();

    AppletType atype = appletGetAppletType();
    u64 total_mem = 0, used_mem = 0, stack_reg = 0;
    svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
    svcGetInfo(&stack_reg, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
    char cwd[512] = {};
    if (!getcwd(cwd, sizeof(cwd))) std::strcpy(cwd, "(inconnu)");

    std::printf(CONSOLE_ESC(2J) CONSOLE_ESC(H));
    std::printf(CONSOLE_RED "========================================================================\n");
    std::printf("  SENRAN KAGURA: ESTIVAL VERSUS (Switch Recomp) - ERREUR\n");
    std::printf("========================================================================\n" CONSOLE_RESET);
    std::printf(CONSOLE_YELLOW "\n  [ERREUR] %s\n" CONSOLE_RESET, title.c_str());
    if (!detail.empty()) {
        std::printf("  %s\n", detail.c_str());
    }
    std::printf("\n" CONSOLE_CYAN "  --- Diagnostic systeme ---\n" CONSOLE_RESET);
    std::printf("  Mode      : %s\n", switch_applet_type_name(atype));
    if (atype != AppletType_Application && atype != AppletType_SystemApplication) {
        std::printf(CONSOLE_RED "  ATTENTION : Lancez via Title Override (maintenir R sur un jeu)!\n" CONSOLE_RESET);
    }
    std::printf("  Memoire   : %llu Mo libres / %llu Mo total (StackRegion: %llu Mo)\n",
                (unsigned long long)((total_mem > used_mem ? total_mem - used_mem : 0) >> 20),
                (unsigned long long)(total_mem >> 20),
                (unsigned long long)(stack_reg >> 20));
    std::error_code fs_ec;
    std::printf("  Dossier   : %s\n", cwd);
    std::printf("  metadata  : %s\n", std::filesystem::exists("game_data/elfs/eboot_metadata.json", fs_ec) ? "OK" : "MANQUANT");
    std::printf("  eboot.elf : %s\n", std::filesystem::exists("game_data/elfs/eboot_relocated.elf", fs_ec) ? "OK" : "MANQUANT");
    std::printf("  decrypted : %s\n", std::filesystem::is_directory("game_data/decrypted", fs_ec) ? "OK" : "MANQUANT");

    auto recent = g_switch_log_buf.recent_lines();
    if (!recent.empty()) {
        std::printf("\n" CONSOLE_CYAN "  --- Dernieres lignes du journal (sk_switch.log) ---\n" CONSOLE_RESET);
        size_t start = (recent.size() > 10) ? (recent.size() - 10) : 0;
        for (size_t i = start; i < recent.size(); ++i) {
            std::string line = recent[i];
            if (line.size() > 74) line.resize(74);
            std::printf("  %s\n", line.c_str());
        }
    }

    std::printf("\n" CONSOLE_GREEN "  Emplacement attendu sur la carte SD :\n" CONSOLE_RESET);
    std::printf("    sdmc:/switch/sk_estival_versus/game_data/decrypted/\n");
    std::printf("    sdmc:/switch/sk_estival_versus/game_data/elfs/eboot_metadata.json\n");
    std::printf("    sdmc:/switch/sk_estival_versus/game_data/elfs/eboot_relocated.elf\n");
    std::printf("\n" CONSOLE_YELLOW "  Appuyez sur (+) pour quitter.\n" CONSOLE_RESET);
    consoleUpdate(nullptr);

    PadState err_pad;
    padConfigureInput(1, HidNpadStyleSet_NpadStandard);
    padInitializeDefault(&err_pad);
    while (appletMainLoop()) {
        padUpdate(&err_pad);
        if (padGetButtonsDown(&err_pad) & (HidNpadButton_Plus | HidNpadButton_B)) break;
        consoleUpdate(nullptr);
    }
    switch_console_stop();
}

static void switch_trigger_fatal(const std::string& title, const std::string& detail) {
    {
        std::lock_guard<std::mutex> lk(g_switch_fatal_mtx);
        if (!g_switch_fatal.load(std::memory_order_acquire)) {
            g_switch_fatal_title = title;
            g_switch_fatal_detail = detail;
            g_switch_fatal.store(true, std::memory_order_release);
        }
    }
    if (std::this_thread::get_id() == g_switch_main_tid) {
        switch_show_fatal_screen(title, detail);
        std::exit(1);
    }
    // Park worker thread so main thread safely shuts down EGL and displays the error screen
    while (true) {
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
#endif

extern "C" void fatal_unmapped_target(CPUContext* ctx, uint32_t target, uint32_t pc, uint32_t lr) {
    static const auto s_stubs = get_stub_map();
    uint32_t target_even = target & ~1u;
    if (ctx && g_main_mem) {
        auto it = s_stubs.find(target_even);
        if (it != s_stubs.end()) {
            HLERegistry::instance().dispatch(ctx, *g_main_mem, it->second.first, target_even);
            return;
        }
    }
    uint32_t sp = ctx ? ctx->r[13] : 0;
    uint32_t saved_lr = (ctx && ctx->mem_base && sp >= 0x10000) ? *reinterpret_cast<uint32_t*>(ctx->mem_base + sp + 20) : 0;
    uint32_t r5 = ctx ? ctx->r[5] : 0;
    uint32_t r5_vt = (ctx && ctx->mem_base && r5 >= 0x10000) ? *reinterpret_cast<uint32_t*>(ctx->mem_base + r5) : 0;
    std::cerr << "\n[FATAL UNMAPPED TARGET] Cible non cartographiée atteinte : target=0x" << std::hex << target
              << ", pc=0x" << pc << ", lr=0x" << lr
              << " tid=0x" << (ctx ? ctx->thread_id : 0)
              << " r0=0x" << (ctx ? ctx->r[0] : 0)
              << " r1=0x" << (ctx ? ctx->r[1] : 0)
              << " r2=0x" << (ctx ? ctx->r[2] : 0)
              << " r4=0x" << (ctx ? ctx->r[4] : 0)
              << " r5=0x" << r5 << " *r5=0x" << r5_vt
              << " r8=0x" << (ctx ? ctx->r[8] : 0)
              << " r9=0x" << (ctx ? ctx->r[9] : 0)
              << " sp=0x" << sp << " [sp+20]=0x" << saved_lr << "\n";
#if defined(__SWITCH__)
    char err_detail[256];
    std::snprintf(err_detail, sizeof(err_detail),
                  "target=0x%08x pc=0x%08x lr=0x%08x sp=0x%08x r0=0x%08x",
                  target, pc, lr, sp, ctx ? ctx->r[0] : 0u);
    switch_trigger_fatal("Cible fonctionnelle non cartographiee (fatal_unmapped_target)", err_detail);
#else
    if (ctx && ctx->mem_base && ctx->r[0] >= 0x10000 && ctx->r[0] < 0xF0000000u) {
        std::cerr << "  [obj=0x" << ctx->r[0] << "]";
        for (uint32_t off = 0; off < 0x30; off += 4) {
            std::cerr << " +" << std::hex << off << "=0x" << *reinterpret_cast<uint32_t*>(ctx->mem_base + ctx->r[0] + off);
        }
        std::cerr << "\n";
        uint32_t vt = *reinterpret_cast<uint32_t*>(ctx->mem_base + ctx->r[0]);
        if (vt >= 0x10000 && vt < 0xF0000000u) {
            std::cerr << "  [vt=0x" << vt << "]";
            for (uint32_t off = 0; off < 0x18; off += 4) {
                std::cerr << " +" << off << "=0x" << *reinterpret_cast<uint32_t*>(ctx->mem_base + vt + off);
            }
            std::cerr << "\n";
        }
    }
    std::abort();
#endif
}

extern "C" void lifter_unimplemented_opcode(uint32_t pc, uint32_t raw_op, const char* mnem, const char* op_str) {
    std::cerr << "\n[FATAL UNIMPLEMENTED OPCODE] Opcode non implémenté : pc=0x" << std::hex << pc
              << ", raw=0x" << raw_op << ", mnem=" << mnem << ", op_str=" << op_str << "\n";
#if defined(__SWITCH__)
    char err_detail[256];
    std::snprintf(err_detail, sizeof(err_detail),
                  "pc=0x%08x raw=0x%08x %s %s", pc, raw_op, mnem ? mnem : "?", op_str ? op_str : "");
    switch_trigger_fatal("Opcode ARM non implemente", err_detail);
#else
    std::abort();
#endif
}

int main(int argc, char** argv) {
#if defined(__SWITCH__)
    g_switch_main_tid = std::this_thread::get_id();
    // Boost Switch CPU (1020 -> 1785 MHz) during boot/ELF loading; restored to Normal before 3D GPU init
    appletSetCpuBoostMode(ApmCpuBoostMode_FastLoad);
    std::set_terminate([]() {
        std::string msg = "std::terminate() appele";
        if (auto ep = std::current_exception()) {
            try { std::rethrow_exception(ep); }
            catch (const std::exception& e) { msg = std::string("Exception non geree: ") + e.what(); }
            catch (...) { msg = "Exception C++ inconnue"; }
        }
        switch_trigger_fatal(msg, g_boot_stage ? g_boot_stage : "");
    });
    // Keep Switch boot silent (no text terminal on screen); console is only opened on fatal error/crash
    switch_set_boot_stage("[1/6] Initialisation systeme");
    {
        AppletType atype = appletGetAppletType();
        u64 total_mem = 0, used_mem = 0, stack_reg = 0;
        svcGetInfo(&total_mem, InfoType_TotalMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&used_mem, InfoType_UsedMemorySize, CUR_PROCESS_HANDLE, 0);
        svcGetInfo(&stack_reg, InfoType_StackRegionSize, CUR_PROCESS_HANDLE, 0);
        switch_boot_print("Mode: %s | RAM: %llu/%llu Mo (Stack: %llu Mo)",
                          switch_applet_type_name(atype),
                          (unsigned long long)((total_mem > used_mem ? total_mem - used_mem : 0) >> 20),
                          (unsigned long long)(total_mem >> 20),
                          (unsigned long long)(stack_reg >> 20));

        // Build candidate search list (including argv[0]'s parent directory)
        std::vector<std::string> candidates;
        if (argc > 0 && argv[0] && argv[0][0] != '\0') {
            std::error_code ec;
            auto p = std::filesystem::path(argv[0]).parent_path();
            if (!p.empty()) candidates.push_back(p.string());
        }
        candidates.push_back("sdmc:/switch/sk_estival_versus");
        candidates.push_back("sdmc:/sk_estival_versus");
        candidates.push_back("sdmc:/switch");
        candidates.push_back("sdmc:");
        candidates.push_back(".");

        std::string found_dir;
        for (const auto& dir : candidates) {
            std::string probe = dir + "/game_data/elfs/eboot_metadata.json";
            std::error_code ec;
            if (std::filesystem::exists(probe, ec)) {
                found_dir = dir;
                chdir(dir.c_str());
                break;
            }
        }
        // Route C++ std::cout/std::cerr to sk_switch.log without breaking C stdout/consoleInit
        std::error_code log_ec;
        std::string log_path = found_dir.empty() ? "sdmc:/switch/sk_estival_versus/sk_switch.log" : (found_dir + "/sk_switch.log");
        g_switch_log_buf.open(log_path);
        if (!std::filesystem::exists(log_path, log_ec)) {
            g_switch_log_buf.open("sk_switch.log");
        }
        std::cout.rdbuf(&g_switch_log_buf);
        std::cerr.rdbuf(&g_switch_log_buf);

        switch_boot_print("[1/6] Recherche game_data/ : %s",
                          found_dir.empty() ? "INTROUVABLE" : found_dir.c_str());
        if (found_dir.empty()) {
            std::string searched = "Dossiers verifies: ";
            for (size_t i = 0; i < candidates.size(); ++i) {
                if (i) searched += ", ";
                searched += candidates[i];
            }
            switch_show_fatal_screen("Fichiers du jeu introuvables (game_data/elfs/eboot_metadata.json)", searched);
            return 1;
        }
        if (!std::filesystem::is_directory("game_data/decrypted", log_ec)) {
            switch_show_fatal_screen("Dossier game_data/decrypted/ manquant !",
                                     "Copiez le dossier decrypted/ (3.1 Go) dans " + found_dir + "/game_data/decrypted/");
            return 1;
        }
        if (!std::filesystem::exists("game_data/elfs/eboot_relocated.elf", log_ec)) {
            switch_show_fatal_screen("Fichier game_data/elfs/eboot_relocated.elf manquant !",
                                     "Copiez eboot_relocated.elf dans " + found_dir + "/game_data/elfs/");
            return 1;
        }
    }
#endif

    std::cout << "=================================================================\n";
    std::cout << "   Senran Kagura: Estival Versus - Recompilation Statique (1D)\n";
    std::cout << "=================================================================\n\n";

    // Step 1: Réserver l'arène mémoire via PALMemory
    try { ModManager::instance().scan_and_load("mods"); } catch (...) {}
#if defined(__SWITCH__)
    switch_set_boot_stage("[2/6] PALMemory::reserve_arena");
    switch_boot_print("[2/6] Reservation memoire PALMemory (896 Mo)...");
#endif
    PALMemory mem;
    g_main_mem = &mem;
    if (!mem.reserve_arena()) {
        std::cerr << "[-] Échec de réservation de l'arène PALMemory !\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("Echec reservation memoire PALMemory::reserve_arena()", pal_memory_last_error());
#endif
        return 1;
    }

    // Step 2: Charger eboot_metadata.json pour connaître les segments et les NIDs
#if defined(__SWITCH__)
    switch_set_boot_stage("[3/6] Chargement eboot_metadata.json");
    switch_boot_print("[3/6] Chargement game_data/elfs/eboot_metadata.json...");
#endif
    std::ifstream meta_f("game_data/elfs/eboot_metadata.json");
    if (!meta_f) {
        std::cerr << "[-] Impossible d'ouvrir game_data/elfs/eboot_metadata.json\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("Impossible d'ouvrir game_data/elfs/eboot_metadata.json",
                                 "Verifiez que le fichier existe et est lisible sur la carte SD.");
#endif
        return 1;
    }
    json metadata;
    try {
        meta_f >> metadata;
        for (const auto& imp : metadata["imports"]) {
            std::string nid_str = imp["nid"].get<std::string>();
            uint32_t nid_val = std::stoul(nid_str, nullptr, 16);
            std::string name = imp["name"].get<std::string>();
            std::string lib = imp["library"].get<std::string>();
            g_nid_names[nid_val] = lib + " :: " + name;
        }
    } catch (const std::exception& e) {
        std::cerr << "[-] Erreur parsing eboot_metadata.json: " << e.what() << "\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("Erreur de lecture eboot_metadata.json", e.what());
#endif
        return 1;
    }

    // Step 3: Charger les vrais segments PT_LOAD de eboot_relocated.elf dans l'arène
#if defined(__SWITCH__)
    switch_set_boot_stage("[4/6] Chargement eboot_relocated.elf");
    switch_boot_print("[4/6] Chargement game_data/elfs/eboot_relocated.elf...");
#endif
    std::ifstream elf_f("game_data/elfs/eboot_relocated.elf", std::ios::binary);
    if (!elf_f) {
        std::cerr << "[-] Impossible d'ouvrir game_data/elfs/eboot_relocated.elf\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("Impossible d'ouvrir game_data/elfs/eboot_relocated.elf",
                                 "Copiez game_data/elfs/eboot_relocated.elf sur la carte SD.");
#endif
        return 1;
    }
    std::vector<uint8_t> elf_bytes((std::istreambuf_iterator<char>(elf_f)), std::istreambuf_iterator<char>());
    if (elf_bytes.size() < 52 + 5 * 32) {
        std::cerr << "[-] eboot_relocated.elf tronque (" << elf_bytes.size() << " octets)\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("eboot_relocated.elf invalide ou corrompu",
                                 "Taille trop petite (" + std::to_string(elf_bytes.size()) + " octets).");
#endif
        return 1;
    }

    const uint8_t* phdrs_raw = elf_bytes.data() + 52;
    for (int i = 0; i < 5; ++i) {
        uint32_t p_type, p_offset, p_vaddr, p_filesz, p_memsz;
        std::memcpy(&p_type, phdrs_raw + i*32, 4);
        std::memcpy(&p_offset, phdrs_raw + i*32 + 4, 4);
        std::memcpy(&p_vaddr, phdrs_raw + i*32 + 8, 4);
        std::memcpy(&p_filesz, phdrs_raw + i*32 + 16, 4);
        std::memcpy(&p_memsz, phdrs_raw + i*32 + 20, 4);

        if (p_type == 1) { // PT_LOAD
            std::cout << "[+] Chargement segment PT_LOAD " << i << " @ VA 0x" << std::hex << p_vaddr
                      << " (filesz=0x" << p_filesz << ", memsz=0x" << p_memsz << ")" << std::dec << "\n";

            if (!mem.commit(p_vaddr, p_memsz, MemoryProt::ReadWriteExec)) {
#if defined(__SWITCH__)
                char buf[192];
                std::snprintf(buf, sizeof(buf), "Segment PT_LOAD %d @ 0x%08x (memsz=0x%x) hors memoire / RAM insuffisante",
                              i, p_vaddr, p_memsz);
                switch_show_fatal_screen("Echec commit segment ELF", buf);
#endif
                return 1;
            }
            mem.write_bytes(p_vaddr, elf_bytes.data() + p_offset, p_filesz);

            if (p_memsz > p_filesz) {
                std::vector<uint8_t> bss_zero(p_memsz - p_filesz, 0);
                mem.write_bytes(p_vaddr + p_filesz, bss_zero.data(), bss_zero.size());
            }
        }
    }

    // Commit CDRAM / VRAM physical memory mapping (0x0A000000..0x0C000000 on PC)
    mem.commit(0x0A000000, 0x2000000, MemoryProt::ReadWrite);

    // Step 4: Allouer la pile guest (2 Mo à 0x8F000000, SP initialisé à 0x8F200000)
    uint32_t stack_base = 0x8F000000;
    size_t stack_size = 0x200000; // 2 MB
    if (!mem.commit(stack_base, stack_size, MemoryProt::ReadWrite)) {
#if defined(__SWITCH__)
        switch_show_fatal_screen("Echec allocation pile guest (0x8F000000, 2 Mo)",
                                 "Memoire insuffisante (lancez via Title Override / Full RAM).");
#endif
        return 1;
    }
    uint32_t sp_init = stack_base + stack_size;

    std::cout << "[+] Stack guest allouée et commitée @ 0x" << std::hex << stack_base
              << " -> SP initial = 0x" << sp_init << std::dec << "\n";

    // Step 5: Initialiser context guest
    CPUContext ctx;
    ctx.mem_base = mem.get_base();
    ctx.r[0] = 0;
    ctx.r[1] = 0;
    ctx.r[13] = sp_init;
    ctx.r[14] = 0xDEADBEEF;

#if defined(__SWITCH__)
    switch_set_boot_stage("[5/6] Constructeurs statiques (.init_array)");
    switch_boot_print("[5/6] Constructeurs statiques (.init_array: 356)...");
#endif
    std::cout << "\n[+] Initialisation des 356 constructeurs statiques (.init_array 0x814256d4..0x81425c64)...\n";
    for (uint32_t va = 0x814256d4; va < 0x81425c64; va += 4) {
#if defined(__SWITCH__)
        g_init_array_idx = (va - 0x814256d4u) / 4u;
#endif
        uint32_t fn_va = mem.read32(va) & ~1u;
        auto fn_ptr = lookup_lifted_function(fn_va);
        if (fn_ptr) {
            ctx.r[0] = 0; ctx.r[1] = 0; ctx.r[2] = 0; ctx.r[3] = 0;
            ctx.r[13] = sp_init;
            ctx.r[14] = 0xDEADBEEF;
            fn_ptr(&ctx, mem);
        } else {
            fatal_unmapped_target(&ctx, fn_va, va, 0xDEADBEEF);
        }
    }

    OverlaySettings cfg = OverlayMenu::load_config_file("sk_config.json");
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--width" && i + 1 < argc)  cfg.win_width = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (a == "--height" && i + 1 < argc) cfg.win_height = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (a == "--fps" && i + 1 < argc)    cfg.fps_limit = static_cast<uint32_t>(std::stoul(argv[++i]));
        else if (a == "--scale" && i + 1 < argc)  cfg.render_scale = std::stof(argv[++i]);
        else if (a == "--fullscreen")             cfg.fullscreen = true;
        else if (a == "--windowed")               cfg.fullscreen = false;
        else if (a == "--no-vsync")               cfg.vsync = false;
    }

#if defined(__SWITCH__)
    // Restore normal CPU/GPU clocks so Tegra X1 GPU runs at full handheld/docked speed (not FastLoad's 76 MHz GPU cap)
    appletSetCpuBoostMode(ApmCpuBoostMode_Normal);
    switch_set_boot_stage("[6/6] Arret console -> GPU init");
    switch_boot_print("[6/6] Initialisation GPU EGL/OpenGL + demarrage du jeu...");
    // Release libnx console framebuffer cleanly so EGL can bind NWindow without conflict
    switch_console_stop();
#endif

    std::cout << "\n[+] Initialisation de la fenêtre SDL2/OpenGL sur le thread principal OS...\n";
    if (!GPURenderer::instance().init(cfg.win_width, cfg.win_height, cfg.fullscreen, cfg.fps_limit, cfg.vsync, cfg.render_scale)) {
        std::cerr << "[-] Échec d'initialisation GPURenderer: " << GPURenderer::instance().last_error() << "\n";
#if defined(__SWITCH__)
        switch_show_fatal_screen("Echec d'initialisation GPU (EGL / OpenGL Core)",
                                 GPURenderer::instance().last_error());
#endif
        return 1;
    }

#if defined(__SWITCH__)
    switch_set_boot_stage("[RUN] Demarrage module_start (0x811d0970)");
    // Disable verbose std::cout SD-card flushing during gameplay for maximum FPS (std::cerr stays logged!)
    std::cout.rdbuf(&g_switch_null_buf);
#endif

    std::cout << "\n[+] Démarrage de l'exécution liftée au VRAI module_start (0x811d0970)...\n";

    std::atomic<bool> guest_done{false};
#if defined(__SWITCH__)
    struct GuestStartArgs {
        CPUContext* ctx;
        PALMemory* mem;
        std::atomic<bool>* done;
    };
    GuestStartArgs gargs{&ctx, &mem, &guest_done};
    pthread_t guest_pth{};
    pthread_attr_t gattr{};
    pthread_attr_init(&gattr);
    pthread_attr_setstacksize(&gattr, 2 * 1024 * 1024); // 2 MB host stack for deep lifted calls
    int pth_rc = pthread_create(&guest_pth, &gattr, [](void* arg) -> void* {
        auto* a = static_cast<GuestStartArgs*>(arg);
        try {
            sub_811d0970(a->ctx, *a->mem);
        } catch (const std::exception& e) {
            switch_trigger_fatal("Exception C++ dans le thread du jeu", e.what());
        } catch (...) {
            switch_trigger_fatal("Exception inconnue dans le thread du jeu", "");
        }
        a->done->store(true, std::memory_order_release);
        return nullptr;
    }, &gargs);
    pthread_attr_destroy(&gattr);

    if (pth_rc != 0) {
        switch_show_fatal_screen("Echec creation thread principal du jeu (pthread_create)",
                                 "Code erreur: " + std::to_string(pth_rc));
        return 1;
    }

    while (appletMainLoop() && !guest_done.load(std::memory_order_acquire) && !g_switch_fatal.load(std::memory_order_acquire)) {
        GPURenderer::instance().pump_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(8));
    }

    if (g_switch_fatal.load(std::memory_order_acquire)) {
        std::string title, detail;
        {
            std::lock_guard<std::mutex> lk(g_switch_fatal_mtx);
            title = g_switch_fatal_title;
            detail = g_switch_fatal_detail;
        }
        switch_show_fatal_screen(title, detail);
        return 1;
    }

    GPURenderer::instance().shutdown();
    std::cout << "\n[+] Arrêt Switch.\n";
    std::cout.flush();
    return 0;
#else
    std::thread guest_main_thread([&]() {
        sub_811d0970(&ctx, mem);
        guest_done.store(true, std::memory_order_release);
    });

    // Keep the OS main thread responsive to window manager pings (_NET_WM_PING), inputs (250Hz) & SDL_QUIT
    while (!guest_done.load(std::memory_order_acquire)) {
        GPURenderer::instance().pump_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(4));
    }

    if (guest_main_thread.joinable()) {
        guest_main_thread.join();
    }

    std::cout << "\n[+] Fin normale d'exécution de module_start.\n";
    std::cout.flush();
    std::_Exit(0);
#endif
}
