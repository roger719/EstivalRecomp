#include <iostream>
#include <fstream>
#include <vector>
#include <map>
#include <iomanip>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <atomic>
#include <chrono>
#include "cpu_context.h"
#include "pal/pal_memory.h"
#include "hle/hle_registry.h"
#include "hle/mod_manager.h"
#include "gpu/gpu_renderer.h"
#include "nlohmann/json.hpp"
#include "recomp_decls.h"
#include "stub_map.h"

using json = nlohmann::json;

extern void sub_811d0970(CPUContext* ctx, PALMemory& mem);

static std::map<uint32_t, std::string> g_nid_names;
static PALMemory* g_main_mem = nullptr;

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
}

extern "C" void lifter_unimplemented_opcode(uint32_t pc, uint32_t raw_op, const char* mnem, const char* op_str) {
    std::cerr << "\n[FATAL UNIMPLEMENTED OPCODE] Opcode non implémenté : pc=0x" << std::hex << pc
              << ", raw=0x" << raw_op << ", mnem=" << mnem << ", op_str=" << op_str << "\n";
    std::abort();
}

int main(int argc, char** argv) {
    std::cout << "=================================================================\n";
    std::cout << "   Senran Kagura: Estival Versus - Recompilation Statique (1D)\n";
    std::cout << "=================================================================\n\n";

    // Step 1: Réserver l'arène 4 Go via PALMemory
    ModManager::instance().scan_and_load("mods");
    PALMemory mem;
    g_main_mem = &mem;
    if (!mem.reserve_arena()) {
        std::cerr << "[-] Échec de réservation de l'arène PALMemory !\n";
        return 1;
    }

    // Step 2: Charger eboot_metadata.json pour connaître les segments et les NIDs
    std::ifstream meta_f("game_data/elfs/eboot_metadata.json");
    if (!meta_f) {
        std::cerr << "[-] Impossible d'ouvrir game_data/elfs/eboot_metadata.json\n";
        return 1;
    }
    json metadata;
    meta_f >> metadata;

    for (const auto& imp : metadata["imports"]) {
        std::string nid_str = imp["nid"].get<std::string>();
        uint32_t nid_val = std::stoul(nid_str, nullptr, 16);
        std::string name = imp["name"].get<std::string>();
        std::string lib = imp["library"].get<std::string>();
        g_nid_names[nid_val] = lib + " :: " + name;
    }

    // Step 3: Charger les vrais segments PT_LOAD de eboot_relocated.elf dans l'arène
    std::ifstream elf_f("game_data/elfs/eboot_relocated.elf", std::ios::binary);
    if (!elf_f) {
        std::cerr << "[-] Impossible d'ouvrir game_data/elfs/eboot_relocated.elf\n";
        return 1;
    }
    std::vector<uint8_t> elf_bytes((std::istreambuf_iterator<char>(elf_f)), std::istreambuf_iterator<char>());

    const uint8_t* phdrs_raw = elf_bytes.data() + 52;
    for (int i = 0; i < 5; ++i) {
        uint32_t p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz, p_flags, p_align;
        std::memcpy(&p_type, phdrs_raw + i*32, 4);
        std::memcpy(&p_offset, phdrs_raw + i*32 + 4, 4);
        std::memcpy(&p_vaddr, phdrs_raw + i*32 + 8, 4);
        std::memcpy(&p_filesz, phdrs_raw + i*32 + 16, 4);
        std::memcpy(&p_memsz, phdrs_raw + i*32 + 20, 4);

        if (p_type == 1) { // PT_LOAD
            std::cout << "[+] Chargement segment PT_LOAD " << i << " @ VA 0x" << std::hex << p_vaddr
                      << " (filesz=0x" << p_filesz << ", memsz=0x" << p_memsz << ")" << std::dec << "\n";

            mem.commit(p_vaddr, p_memsz, MemoryProt::ReadWriteExec);
            mem.write_bytes(p_vaddr, elf_bytes.data() + p_offset, p_filesz);

            if (p_memsz > p_filesz) {
                std::vector<uint8_t> bss_zero(p_memsz - p_filesz, 0);
                mem.write_bytes(p_vaddr + p_filesz, bss_zero.data(), bss_zero.size());
            }
        }
    }

    // Commit CDRAM / VRAM physical memory mapping (0x0A000000..0x0C000000)
    mem.commit(0x0A000000, 0x2000000, MemoryProt::ReadWrite);

    // Step 4: Allouer la pile guest (2 Mo à 0x8F000000, SP initialisé à 0x8F200000)
    uint32_t stack_base = 0x8F000000;
    size_t stack_size = 0x200000; // 2 MB
    mem.commit(stack_base, stack_size, MemoryProt::ReadWrite);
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

    std::cout << "\n[+] Initialisation des 356 constructeurs statiques (.init_array 0x814256d4..0x81425c64)...\n";
    for (uint32_t va = 0x814256d4; va < 0x81425c64; va += 4) {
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

    std::cout << "\n[+] Initialisation de la fenêtre SDL2/OpenGL sur le thread principal OS...\n";
    GPURenderer::instance().init(cfg.win_width, cfg.win_height, cfg.fullscreen, cfg.fps_limit, cfg.vsync, cfg.render_scale);

    std::cout << "\n[+] Démarrage de l'exécution liftée au VRAI module_start (0x811d0970)...\n";

    std::atomic<bool> guest_done{false};
    std::thread guest_main_thread([&]() {
        sub_811d0970(&ctx, mem);
        guest_done.store(true, std::memory_order_release);
    });

    // Keep the OS main thread responsive to window manager pings (_NET_WM_PING) & SDL_QUIT
    while (!guest_done.load(std::memory_order_acquire)) {
        GPURenderer::instance().pump_events();
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }

    if (guest_main_thread.joinable()) {
        guest_main_thread.join();
    }

    std::cout << "\n[+] Fin normale d'exécution de module_start.\n";
    std::cout.flush();
    std::_Exit(0);
}
