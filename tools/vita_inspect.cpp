#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <iomanip>
#include <cstring>
#include <cstdint>
#include <algorithm>
#include <filesystem>
#include <zlib.h>
#include <capstone/capstone.h>

#include "nlohmann/json.hpp"

namespace fs = std::filesystem;
using json = nlohmann::json;

static std::vector<uint8_t> unpack_decrypted_fself(const std::vector<uint8_t>& fself) {
    if (fself.size() < 0x80 || fself[0] != 'S' || fself[1] != 'C' || fself[2] != 'E' || fself[3] != 0) {
        return {};
    }
    auto rd64 = [&](size_t off) -> uint64_t {
        uint64_t v = 0;
        std::memcpy(&v, fself.data() + off, 8);
        return v;
    };
    auto rd32 = [&](size_t off) -> uint32_t {
        uint32_t v = 0;
        std::memcpy(&v, fself.data() + off, 4);
        return v;
    };
    auto rd16 = [&](size_t off) -> uint16_t {
        uint16_t v = 0;
        std::memcpy(&v, fself.data() + off, 2);
        return v;
    };

    uint64_t elf_offset = rd64(0x40);
    uint64_t phdr_offset = rd64(0x48);
    uint64_t section_info_offset = rd64(0x58);
    if (elf_offset + 52 > fself.size() || phdr_offset >= fself.size() || section_info_offset >= fself.size()) {
        return {};
    }
    if (fself[elf_offset] != 0x7F || fself[elf_offset + 1] != 'E' ||
        fself[elf_offset + 2] != 'L' || fself[elf_offset + 3] != 'F') {
        return {};
    }

    uint32_t e_phoff = rd32(elf_offset + 28);
    uint16_t e_phnum = rd16(elf_offset + 44);
    size_t min_hdr = std::max<size_t>(0x1000, static_cast<size_t>(e_phoff) + e_phnum * 32);
    std::vector<uint8_t> elf_buf(min_hdr, 0);
    std::memcpy(elf_buf.data(), fself.data() + elf_offset, 52);
    if (phdr_offset + e_phnum * 32 <= fself.size()) {
        std::memcpy(elf_buf.data() + e_phoff, fself.data() + phdr_offset, e_phnum * 32);
    }

    for (uint16_t i = 0; i < e_phnum; ++i) {
        size_t p_off = phdr_offset + i * 32;
        size_t s_off = section_info_offset + i * 32;
        if (p_off + 32 > fself.size() || s_off + 32 > fself.size()) break;

        uint32_t p_offset = rd32(p_off + 4);
        uint32_t p_filesz = rd32(p_off + 16);
        uint64_t seg_offset = rd64(s_off + 0);
        uint64_t seg_length = rd64(s_off + 8);
        uint64_t seg_comp   = rd64(s_off + 16); // 1 = uncompressed, 2 = zlib
        uint64_t seg_enc    = rd64(s_off + 24); // 1 = encrypted, 2 = decrypted (or vice versa)

        if (p_filesz == 0 || seg_length == 0 || seg_offset + seg_length > fself.size()) continue;

        std::vector<uint8_t> seg_data;
        if (seg_comp == 2) {
            uLongf dst_len = std::max<uLongf>(p_filesz, 0x10000);
            seg_data.resize(dst_len);
            int zret = uncompress(seg_data.data(), &dst_len, fself.data() + seg_offset, static_cast<uLong>(seg_length));
            if (zret != Z_OK) {
                std::cerr << "[-] Échec de décompression zlib du segment " << i
                          << " (code=" << zret << ", enc=" << seg_enc
                          << "). Vérifiez que votre dump eboot.bin est bien déchiffré (VitaShell/FAGDec/NoNpDrm).\n";
                return {};
            }
            seg_data.resize(dst_len);
        } else {
            size_t cp = std::min<size_t>(p_filesz, seg_length);
            seg_data.assign(fself.begin() + seg_offset, fself.begin() + seg_offset + cp);
        }

        if (elf_buf.size() < static_cast<size_t>(p_offset) + seg_data.size()) {
            elf_buf.resize(static_cast<size_t>(p_offset) + seg_data.size(), 0);
        }
        std::memcpy(elf_buf.data() + p_offset, seg_data.data(), seg_data.size());
    }
    return elf_buf;
}

#pragma pack(push, 1)
struct Elf32_Ehdr_Raw {
    unsigned char e_ident[16];
    uint16_t e_type;
    uint16_t e_machine;
    uint32_t e_version;
    uint32_t e_entry;
    uint32_t e_phoff;
    uint32_t e_shoff;
    uint32_t e_flags;
    uint16_t e_ehsize;
    uint16_t e_phentsize;
    uint16_t e_phnum;
    uint16_t e_shentsize;
    uint16_t e_shnum;
    uint16_t e_shstrndx;
};

struct Elf32_Phdr_Raw {
    uint32_t p_type;
    uint32_t p_offset;
    uint32_t p_vaddr;
    uint32_t p_paddr;
    uint32_t p_filesz;
    uint32_t p_memsz;
    uint32_t p_flags;
    uint32_t p_align;
};

struct SceModuleInfoRaw {
    uint16_t modattribute;
    uint8_t modversion[2];
    char modname[27];
    uint8_t type;
    uint32_t gp_value;
    uint32_t ent_top;
    uint32_t ent_end;
    uint32_t stub_top;
    uint32_t stub_end;
    uint32_t module_nid;
    uint32_t field_38;
    uint32_t field_3C;
    uint32_t field_40;
    uint32_t module_start;
    uint32_t module_stop;
    uint32_t exidx_top;
    uint32_t exidx_end;
    uint32_t extab_top;
    uint32_t extab_end;
};

struct SceModuleExportsRaw {
    uint16_t size;
    uint16_t version;
    uint16_t flags;
    uint16_t num_syms_funcs;
    uint32_t num_syms_vars;
    uint32_t num_syms_tls_vars;
    uint32_t library_nid;
    uint32_t library_name;
    uint32_t nid_table;
    uint32_t entry_table;
};

struct SceModuleImportsRaw {
    uint16_t size;
    uint16_t version;
    uint16_t flags;
    uint16_t num_syms_funcs;
    uint16_t num_syms_vars;
    uint16_t num_syms_tls_vars;
    uint32_t reserved1;
    uint32_t library_nid;
    uint32_t library_name;
    uint32_t reserved2;
    uint32_t func_nid_table;
    uint32_t func_entry_table;
    uint32_t var_nid_table;
    uint32_t var_entry_table;
    uint32_t tls_var_nid_table;
    uint32_t tls_var_entry_table;
};
#pragma pack(pop)

struct RelocSegment {
    uint32_t guest_vaddr;
    uint8_t* host_ptr;
    size_t size;
};

struct RelocEntryFormatUnknown {
    uint32_t format : 4;
};

struct RelocEntryFormat0 {
    uint32_t format : 4;
    uint32_t symbol_segment : 4;
    uint32_t code : 8;
    uint32_t patch_segment : 4;
    uint32_t code2 : 8;
    uint32_t dist2 : 4;
    uint32_t addend;
    uint32_t offset;
};

struct RelocEntryFormat1 {
    uint32_t format : 4;
    uint32_t symbol_segment : 4;
    uint32_t code : 8;
    uint32_t patch_segment : 4;
    uint32_t offset_lo : 12;
    uint32_t offset_hi : 10;
    uint32_t addend : 22;
};

struct RelocEntryFormat2 {
    uint32_t format : 4;
    uint32_t symbol_segment : 4;
    uint32_t code : 8;
    uint32_t offset : 16;
    uint32_t addend;
};

static void write_u32(uint8_t* ptr, uint32_t val) {
    std::memcpy(ptr, &val, sizeof(val));
}

static uint32_t read_u32(const uint8_t* ptr) {
    uint32_t val;
    std::memcpy(&val, ptr, sizeof(val));
    return val;
}

static void write_call(uint8_t* ptr, uint32_t symbol) {
    struct Instruction {
        uint32_t imm24 : 24;
        uint32_t insn : 8;
    };
    Instruction* insn = reinterpret_cast<Instruction*>(ptr);
    insn->imm24 = symbol;
}

static void write_thumb_call(uint8_t* ptr, uint32_t symbol) {
    struct Upper {
        uint16_t imm10 : 10;
        uint16_t sign : 1;
        uint16_t ignored : 5;
    };
    struct Lower {
        uint16_t imm11 : 11;
        uint16_t j2 : 1;
        uint16_t unknown : 1;
        uint16_t j1 : 1;
        uint16_t unknown2 : 2;
    };
    struct Pair { Upper upper; Lower lower; };
    Pair* pair = reinterpret_cast<Pair*>(ptr);
    pair->lower.imm11 = symbol >> 1;
    pair->upper.imm10 = symbol >> 12;
    pair->upper.sign = symbol >> 24;
    pair->lower.j2 = pair->upper.sign ^ ((~symbol) >> 22);
    pair->lower.j1 = pair->upper.sign ^ ((~symbol) >> 23);
}

static void write_mov_abs(uint8_t* ptr, uint16_t symbol) {
    struct Instruction {
        uint32_t imm12 : 12;
        uint32_t ignored1 : 4;
        uint32_t imm4 : 4;
        uint32_t ignored2 : 12;
    };
    Instruction* instruction = reinterpret_cast<Instruction*>(ptr);
    instruction->imm12 = symbol;
    instruction->imm4 = symbol >> 12;
}

static void write_thumb_mov_abs(uint8_t* ptr, uint16_t symbol) {
    struct Upper {
        uint16_t imm4 : 4;
        uint16_t ignored1 : 6;
        uint16_t i : 1;
        uint16_t ignored2 : 5;
    };
    struct Lower {
        uint16_t imm8 : 8;
        uint16_t ignored1 : 4;
        uint16_t imm3 : 3;
        uint16_t ignored2 : 1;
    };
    struct Pair { Upper upper; Lower lower; };
    Pair* pair = reinterpret_cast<Pair*>(ptr);
    pair->lower.imm8 = symbol;
    pair->lower.imm3 = symbol >> 8;
    pair->upper.i = symbol >> 11;
    pair->upper.imm4 = symbol >> 12;
}

static bool apply_reloc_entry(uint8_t* ptr, uint32_t code, uint32_t symval, uint32_t addend, uint32_t patch_va) {
    switch (code) {
        case 0:  // None
        case 40: // V4BX
        case 255:// RBase
            return true;
        case 2:  // Abs32
        case 38: // Target1
            write_u32(ptr, symval + addend);
            return true;
        case 3:  // Rel32
        case 41: // Target2
            write_u32(ptr, symval + addend - patch_va);
            return true;
        case 10: // ThumbCall
            write_thumb_call(ptr, symval + addend - patch_va);
            return true;
        case 28: // Call
        case 29: // Jump24
            write_call(ptr, (symval + addend - patch_va) >> 2);
            return true;
        case 43: // MovwAbsNc
            write_mov_abs(ptr, symval + addend);
            return true;
        case 44: // MovtAbs
            write_mov_abs(ptr, (symval + addend) >> 16);
            return true;
        case 47: // ThumbMovwAbsNc
            write_thumb_mov_abs(ptr, symval + addend);
            return true;
        case 48: // ThumbMovtAbs
            write_thumb_mov_abs(ptr, (symval + addend) >> 16);
            return true;
        default:
            std::cerr << "[-] Relocation code non supporté : " << code << " à l'adresse 0x" << std::hex << patch_va << std::dec << "\n";
            return false;
    }
}

int main(int argc, char** argv) {
    std::cout << "=================================================================\n";
    std::cout << "   vita_inspect - Analyse & Relocation Statique eboot.bin (1A/2)\n";
    std::cout << "=================================================================\n\n";

    std::string eboot_path = "game_data/decrypted/eboot.bin";
    if (argc > 1) eboot_path = argv[1];

    std::ifstream f(eboot_path, std::ios::binary);
    if (!f) {
        std::cerr << "[-] Impossible d'ouvrir " << eboot_path << "\n";
        return 1;
    }

    std::vector<uint8_t> input_bytes((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    std::cout << "[+] Fichier source chargé : " << input_bytes.size() << " octets.\n";

    std::vector<uint8_t> data;
    if (input_bytes.size() >= 4 && input_bytes[0] == 'S' && input_bytes[1] == 'C' && input_bytes[2] == 'E' && input_bytes[3] == 0) {
        std::cout << "[+] FSELF déchiffré détecté. Extraction des segments ELF (zlib)...\n";
        data = unpack_decrypted_fself(input_bytes);
        if (data.empty()) {
            std::cerr << "[-] Échec de l'extraction FSELF ! Fournissez un eboot.bin déchiffré ou un eboot.elf.\n";
            return 1;
        }
    } else {
        data = input_bytes;
    }

    size_t elf_offset = 0;
    if (data.size() >= 0x1000 + 4 && data[0x1000] == 0x7f && data[0x1001] == 'E' && data[0x1002] == 'L' && data[0x1003] == 'F') {
        elf_offset = 0x1000;
    } else {
        for (size_t i = 0; i < data.size() - 4; i++) {
            if (data[i] == 0x7f && data[i+1] == 'E' && data[i+2] == 'L' && data[i+3] == 'F') {
                elf_offset = i;
                break;
            }
        }
    }

    std::cout << "[+] En-tête ELF trouvé à l'offset 0x" << std::hex << elf_offset << std::dec << "\n";

    const Elf32_Ehdr_Raw* ehdr = reinterpret_cast<const Elf32_Ehdr_Raw*>(data.data() + elf_offset);
    uint32_t eff_phoff = ehdr->e_phoff;
    if (elf_offset + eff_phoff + 32 <= data.size()) {
        const Elf32_Phdr_Raw* test_ph = reinterpret_cast<const Elf32_Phdr_Raw*>(data.data() + elf_offset + eff_phoff);
        if (test_ph->p_type != 1 && eff_phoff == 0x34 && elf_offset + 0x40 + 32 <= data.size()) {
            const Elf32_Phdr_Raw* alt_ph = reinterpret_cast<const Elf32_Phdr_Raw*>(data.data() + elf_offset + 0x40);
            if (alt_ph->p_type == 1) eff_phoff = 0x40;
        }
    }
    const Elf32_Phdr_Raw* phdrs = reinterpret_cast<const Elf32_Phdr_Raw*>(data.data() + elf_offset + eff_phoff);

    std::cout << "[+] ELF Header: e_entry=0x" << std::hex << ehdr->e_entry
              << ", e_phoff=0x" << ehdr->e_phoff
              << ", phnum=" << std::dec << ehdr->e_phnum << "\n";

    // Step 1: Allouer les segments PT_LOAD en mémoire avec ALIGNEMENT 4 KB (0x1000) STRICT (Correction 2)
    std::map<uint16_t, RelocSegment> segments;
    std::vector<uint8_t*> segment_buffers;
    uint32_t current_vaddr = 0x81000000; // Base virtuelle Segment 0

    std::vector<json> json_segments;

    const uint8_t* rela_ptr = nullptr;
    uint32_t rela_size = 0;

    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        const auto& ph = phdrs[i];

        if (ph.p_type == 1) { // PT_LOAD
            // Alignement strict 4 KB (0x1000) entre les segments
            uint32_t align = 0x1000;
            current_vaddr = (current_vaddr + align - 1) & ~(align - 1);

            uint32_t mem_sz = (ph.p_memsz > ph.p_filesz) ? ph.p_memsz : ph.p_filesz;
            uint8_t* seg_buf = new uint8_t[mem_sz]();

            std::memcpy(seg_buf, data.data() + elf_offset + ph.p_offset, ph.p_filesz);

            segments[i] = RelocSegment{ current_vaddr, seg_buf, mem_sz };
            segment_buffers.push_back(seg_buf);

            std::cout << "[+] Segment PT_LOAD " << i << " : VA=0x" << std::hex << current_vaddr
                      << ", filesz=0x" << ph.p_filesz << ", memsz=0x" << mem_sz << std::dec << "\n";

            json_segments.push_back({
                {"index", i},
                {"vaddr", current_vaddr},
                {"filesz", ph.p_filesz},
                {"memsz", mem_sz},
                {"flags", ph.p_flags}
            });

            current_vaddr += mem_sz;
        } else if (ph.p_type == 0x60000000) { // PT_SCE_RELA
            rela_ptr = data.data() + elf_offset + ph.p_offset;
            rela_size = ph.p_filesz;
            std::cout << "[+] Segment PT_SCE_RELA trouvé : offset=0x" << std::hex << ph.p_offset << ", size=0x" << rela_size << std::dec << "\n";
        }
    }

    // Step 2: Appliquer les relocations PT_SCE_RELA
    uint32_t total_relocs = 0;
    if (rela_size > 0 && rela_ptr != nullptr) {
        std::cout << "[+] Application des relocations PT_SCE_RELA...\n";
        const uint8_t* r_ptr = rela_ptr;
        const uint8_t* r_end = rela_ptr + rela_size;

        uint32_t g_addr = 0, g_offset = 0, g_patchseg = 0;
        uint32_t g_saddr = 0, g_addend = 0, g_type = 0;

        while (r_ptr < r_end) {
            const RelocEntryFormatUnknown* entry = reinterpret_cast<const RelocEntryFormatUnknown*>(r_ptr);
            switch (entry->format) {
                case 0: {
                    const RelocEntryFormat0* f0 = reinterpret_cast<const RelocEntryFormat0*>(r_ptr);
                    uint32_t s = (f0->symbol_segment == 0xF) ? 0 : segments[f0->symbol_segment].guest_vaddr;
                    uint32_t patch_base = segments[f0->patch_segment].guest_vaddr;
                    uint32_t p_va = patch_base + f0->offset;
                    uint8_t* p_host = segments[f0->patch_segment].host_ptr + f0->offset;

                    if (!apply_reloc_entry(p_host, f0->code, s, f0->addend, p_va)) {
                        std::cerr << "[-] Échec de relocation Format 0 !\n";
                        return 1;
                    }
                    total_relocs++;

                    if (f0->code2 != 0) {
                        uint32_t p2_va = p_va + f0->dist2 * 2;
                        uint8_t* p2_host = p_host + f0->dist2 * 2;
                        if (!apply_reloc_entry(p2_host, f0->code2, s, f0->addend, p2_va)) {
                            std::cerr << "[-] Échec de relocation Format 0 Code 2 !\n";
                            return 1;
                        }
                        total_relocs++;
                    }

                    g_addr = patch_base;
                    g_offset = f0->offset;
                    g_patchseg = f0->patch_segment;
                    g_saddr = s;
                    g_addend = f0->addend;
                    g_type = f0->code;
                    r_ptr += sizeof(RelocEntryFormat0);
                    break;
                }
                case 1: {
                    const RelocEntryFormat1* f1 = reinterpret_cast<const RelocEntryFormat1*>(r_ptr);
                    uint32_t s = (f1->symbol_segment == 0xF) ? 0 : segments[f1->symbol_segment].guest_vaddr;
                    uint32_t patch_base = segments[f1->patch_segment].guest_vaddr;
                    uint32_t offset = f1->offset_lo | (f1->offset_hi << 12);
                    uint32_t p_va = patch_base + offset;
                    uint8_t* p_host = segments[f1->patch_segment].host_ptr + offset;

                    if (!apply_reloc_entry(p_host, f1->code, s, f1->addend, p_va)) {
                        std::cerr << "[-] Échec de relocation Format 1 !\n";
                        return 1;
                    }
                    total_relocs++;

                    g_addr = patch_base;
                    g_offset = offset;
                    g_patchseg = f1->patch_segment;
                    g_saddr = s;
                    g_addend = f1->addend;
                    g_type = f1->code;
                    r_ptr += sizeof(RelocEntryFormat1);
                    break;
                }
                case 2: {
                    const RelocEntryFormat2* f2 = reinterpret_cast<const RelocEntryFormat2*>(r_ptr);
                    uint32_t s = (f2->symbol_segment == 0xF) ? 0 : segments[f2->symbol_segment].guest_vaddr;
                    g_offset += f2->offset;
                    g_saddr = s;
                    g_addend = f2->addend;
                    g_type = f2->code;

                    uint32_t p_va = g_addr + g_offset;
                    uint8_t* p_host = segments[g_patchseg].host_ptr + g_offset;

                    if (!apply_reloc_entry(p_host, g_type, s, g_addend, p_va)) {
                        std::cerr << "[-] Échec de relocation Format 2 !\n";
                        return 1;
                    }
                    total_relocs++;
                    r_ptr += sizeof(RelocEntryFormat2);
                    break;
                }
                default:
                    std::cerr << "[-] Relocation Format " << entry->format << " non implémenté à l'offset " << (r_ptr - data.data()) << "\n";
                    return 1;
            }
        }
        std::cout << "[+] " << total_relocs << " relocations PT_SCE_RELA appliquées avec succès (0 relocation ignorée).\n";
    }

    // Step 3: Dump Hex brut de SceModuleInfo (92 octets) + résolution du VRAI module_start (Correction 3)
    uint32_t mod_seg_idx = (ehdr->e_entry >> 30) & 0x3;
    uint32_t mod_seg_off = ehdr->e_entry & 0x3FFFFFFF;
    uint32_t mod_info_va = segments[mod_seg_idx].guest_vaddr + mod_seg_off;
    const SceModuleInfoRaw* mod_info = reinterpret_cast<const SceModuleInfoRaw*>(segments[mod_seg_idx].host_ptr + mod_seg_off);

    std::cout << "\n=================================================================\n";
    std::cout << "[+] PREUVE 1 : Dump Hex brut SceModuleInfo (92 octets à 0x" << std::hex << mod_info_va << ") :\n";
    const uint8_t* mod_info_raw_bytes = reinterpret_cast<const uint8_t*>(mod_info);
    for (size_t i = 0; i < sizeof(SceModuleInfoRaw); ++i) {
        if (i % 16 == 0) std::cout << "  0x" << std::setfill('0') << std::setw(4) << std::hex << i << ": ";
        std::cout << std::setfill('0') << std::setw(2) << std::hex << (int)mod_info_raw_bytes[i] << " ";
        if ((i + 1) % 16 == 0 || i + 1 == sizeof(SceModuleInfoRaw)) std::cout << "\n";
    }

    std::string module_name(mod_info->modname);
    uint32_t ent_top_va = mod_info->ent_top;
    uint32_t ent_end_va = mod_info->ent_end;
    if (ent_top_va < 0x80000000) ent_top_va += segments[0].guest_vaddr;
    if (ent_end_va < 0x80000000) ent_end_va += segments[0].guest_vaddr;

    uint32_t stub_top_va = mod_info->stub_top;
    uint32_t stub_end_va = mod_info->stub_end;
    if (stub_top_va < 0x80000000) stub_top_va += segments[0].guest_vaddr;
    if (stub_end_va < 0x80000000) stub_end_va += segments[0].guest_vaddr;

    std::cout << "\n[+] SceModuleInfo Décodé :\n";
    std::cout << "    modattribute     : 0x" << std::hex << mod_info->modattribute << "\n";
    std::cout << "    modversion       : " << (int)mod_info->modversion[0] << "." << (int)mod_info->modversion[1] << "\n";
    std::cout << "    modname          : " << module_name << "\n";
    std::cout << "    export_top / end : 0x" << ent_top_va << " -> 0x" << ent_end_va << "\n";
    std::cout << "    stub_top / end   : 0x" << stub_top_va << " -> 0x" << stub_end_va << "\n";
    std::cout << "    module_nid       : 0x" << mod_info->module_nid << "\n";
    std::cout << "    module_start (raw): 0x" << mod_info->module_start << "\n";
    std::cout << "    module_stop  (raw): 0x" << mod_info->module_stop << std::dec << "\n";

    // Parser la table d'exports pour trouver le NID 0x935CD196 (module_start)
    uint32_t real_module_start_raw = 0;
    uint32_t exp_curr = ent_top_va;
    while (exp_curr < ent_end_va) {
        uint8_t* exp_host = segments[0].host_ptr + (exp_curr - segments[0].guest_vaddr);
        const SceModuleExportsRaw* exp = reinterpret_cast<const SceModuleExportsRaw*>(exp_host);
        if (exp->size == 0) break;

        uint32_t nid_table_va = exp->nid_table;
        uint32_t entry_table_va = exp->entry_table;
        if (nid_table_va < 0x80000000) nid_table_va += segments[0].guest_vaddr;
        if (entry_table_va < 0x80000000) entry_table_va += segments[0].guest_vaddr;

        for (uint16_t i = 0; i < exp->num_syms_funcs; ++i) {
            uint32_t nid = read_u32(segments[0].host_ptr + (nid_table_va + i*4 - segments[0].guest_vaddr));
            uint32_t entry_va = read_u32(segments[0].host_ptr + (entry_table_va + i*4 - segments[0].guest_vaddr));
            if (nid == 0x935CD196) { // NID module_start
                real_module_start_raw = entry_va;
                break;
            }
        }
        if (real_module_start_raw != 0) break;
        exp_curr += exp->size;
    }

    if (real_module_start_raw == 0) {
        real_module_start_raw = mod_info->module_start;
        if (real_module_start_raw < 0x80000000) real_module_start_raw += segments[0].guest_vaddr;
    }

    bool is_thumb = (real_module_start_raw & 1) != 0;
    uint32_t real_module_start_va = real_module_start_raw & ~1u;

    std::cout << "\n[+] Export NID 0x935CD196 résolu :\n";
    std::cout << "    VRAI module_start VA : 0x" << std::hex << real_module_start_va
              << " (Mode: " << (is_thumb ? "Thumb-2" : "ARM") << ", Bit 0: " << (real_module_start_raw & 1) << ")\n" << std::dec;

    // Désassemblage Capstone des 15 premières instructions au vrai module_start
    csh cs_mode_handle;
    cs_open(CS_ARCH_ARM, is_thumb ? CS_MODE_THUMB : CS_MODE_ARM, &cs_mode_handle);
    cs_option(cs_mode_handle, CS_OPT_DETAIL, CS_OPT_ON);

    std::cout << "\n--- Désassemblage Capstone (15 instructions au vrai module_start 0x" << std::hex << real_module_start_va << ") ---\n";
    const uint8_t* start_code_ptr = segments[0].host_ptr + (real_module_start_va - segments[0].guest_vaddr);
    cs_insn* insns = nullptr;
    size_t insn_count = cs_disasm(cs_mode_handle, start_code_ptr, 128, real_module_start_va, 15, &insns);
    for (size_t i = 0; i < insn_count; ++i) {
        std::cout << "  0x" << std::hex << insns[i].address << ": " << insns[i].mnemonic << " " << insns[i].op_str << std::dec << "\n";
    }
    if (insns) cs_free(insns, insn_count);
    cs_close(&cs_mode_handle);

    // Step 4: Déréférencer func_entry_table pour récupérer les vrais stub_va NID (Correction 1)
    json nids_db;
    std::ifstream nids_file("tools/nids_db.json");
    if (!nids_file) nids_file.open("game_data/nids_db.json");
    if (nids_file) nids_file >> nids_db;

    if (stub_top_va < segments[0].guest_vaddr || stub_end_va > segments[0].guest_vaddr + segments[0].size || stub_top_va >= stub_end_va) {
        std::cerr << "[-] Table SceModuleInfo/stubs invalide (0x" << std::hex << stub_top_va
                  << " - 0x" << stub_end_va << "). Verifiez que votre eboot.bin / eboot.elf est correctement dechiffre (FAGDec/VitaShell).\n";
        return 1;
    }

    std::vector<json> json_imports;
    uint32_t stub_curr = stub_top_va;

    while (stub_curr < stub_end_va) {
        uint8_t* stub_host_ptr = segments[0].host_ptr + (stub_curr - segments[0].guest_vaddr);
        const SceModuleImportsRaw* stub = reinterpret_cast<const SceModuleImportsRaw*>(stub_host_ptr);
        if (stub->size == 0) break;

        std::string lib_name = "UnknownLib";
        uint32_t libname_va = stub->library_name;
        if (libname_va != 0) {
            if (libname_va < 0x80000000) libname_va += segments[0].guest_vaddr;
            lib_name = reinterpret_cast<const char*>(segments[0].host_ptr + (libname_va - segments[0].guest_vaddr));
        }

        uint32_t nid_table_base = stub->func_nid_table;
        uint32_t entry_table_base = stub->func_entry_table;
        if (nid_table_base < 0x80000000) nid_table_base += segments[0].guest_vaddr;
        if (entry_table_base < 0x80000000) entry_table_base += segments[0].guest_vaddr;

        for (uint16_t i = 0; i < stub->num_syms_funcs; ++i) {
            uint32_t nid_va = nid_table_base + i * 4;
            uint32_t entry_table_entry_va = entry_table_base + i * 4;

            uint32_t nid_val = read_u32(segments[0].host_ptr + (nid_va - segments[0].guest_vaddr));
            // CORRECTION 1 : Déréférencer la table pour lire la VRAIE adresse de stub code
            uint32_t real_stub_code_va = read_u32(segments[0].host_ptr + (entry_table_entry_va - segments[0].guest_vaddr));

            std::stringstream ss;
            ss << "0x" << std::uppercase << std::hex << std::setfill('0') << std::setw(8) << nid_val;
            std::string hex_nid = ss.str();

            std::string resolved_name = "unknown_" + hex_nid;
            if (nids_db.contains(hex_nid)) {
                resolved_name = nids_db[hex_nid]["name"].get<std::string>();
            }

            json_imports.push_back({
                {"nid", hex_nid},
                {"name", resolved_name},
                {"library", lib_name},
                {"stub_va", real_stub_code_va}
            });
        }

        stub_curr += stub->size;
    }

    std::cout << "\n=================================================================\n";
    std::cout << "[+] PREUVE 2 : Échantillon de 10 NIDs avec VRAIS stub_va (espacés de 0x10) :\n";
    for (size_t i = 0; i < std::min<size_t>(10, json_imports.size()); ++i) {
        std::cout << "  [" << json_imports[i]["nid"].get<std::string>() << "] "
                  << json_imports[i]["library"].get<std::string>() << " :: "
                  << json_imports[i]["name"].get<std::string>()
                  << " @ VRAI stub_va=0x" << std::hex << json_imports[i]["stub_va"].get<uint32_t>() << std::dec << "\n";
    }

    // Désassemblage Capstone des 4 instructions ARM d'un stub NID
    if (!json_imports.empty()) {
        uint32_t sample_stub_va = json_imports[0]["stub_va"].get<uint32_t>();
        std::cout << "\n--- Désassemblage Capstone des 4 instructions ARM du Stub "
                  << json_imports[0]["name"].get<std::string>() << " (0x" << std::hex << sample_stub_va << ") ---\n";

        csh cs_arm;
        cs_open(CS_ARCH_ARM, CS_MODE_ARM, &cs_arm);
        const uint8_t* stub_code_ptr = segments[0].host_ptr + (sample_stub_va - segments[0].guest_vaddr);
        cs_insn* stub_insns = nullptr;
        size_t stub_count = cs_disasm(cs_arm, stub_code_ptr, 16, sample_stub_va, 4, &stub_insns);
        for (size_t k = 0; k < stub_count; ++k) {
            std::cout << "  0x" << std::hex << stub_insns[k].address << ": " << stub_insns[k].mnemonic << " " << stub_insns[k].op_str << std::dec << "\n";
        }
        if (stub_insns) cs_free(stub_insns, stub_count);
        cs_close(&cs_arm);
    }
    std::cout << "=================================================================\n\n";

    // Step 5: Écriture des artefacts
    fs::create_directories("game_data/elfs");

    json metadata = {
        {"module_name", module_name},
        {"module_start_va", real_module_start_va},
        {"is_thumb", is_thumb},
        {"total_relocations", total_relocs},
        {"total_imports", json_imports.size()},
        {"segments", json_segments},
        {"imports", json_imports}
    };

    std::ofstream meta_out("game_data/elfs/eboot_metadata.json");
    meta_out << metadata.dump(2);
    std::cout << "[+] eboot_metadata.json sauvegardé.\n";

    // Écrire eboot_relocated.elf
    Elf32_Ehdr_Raw out_ehdr = *ehdr;
    out_ehdr.e_type = 2; // ET_EXEC
    out_ehdr.e_entry = real_module_start_va;

    std::ofstream elf_out("game_data/elfs/eboot_relocated.elf", std::ios::binary);
    elf_out.write(reinterpret_cast<const char*>(&out_ehdr), sizeof(out_ehdr));

    for (uint16_t i = 0; i < ehdr->e_phnum; ++i) {
        Elf32_Phdr_Raw ph = phdrs[i];
        if (ph.p_type == 1 && segments.count(i)) {
            ph.p_vaddr = segments[i].guest_vaddr;
            ph.p_paddr = segments[i].guest_vaddr;
        }
        elf_out.write(reinterpret_cast<const char*>(&ph), sizeof(ph));
    }

    for (auto& [seg_idx, seg] : segments) {
        elf_out.seekp(phdrs[seg_idx].p_offset);
        elf_out.write(reinterpret_cast<const char*>(seg.host_ptr), seg.size);
    }

    std::cout << "[+] eboot_relocated.elf généré avec succès.\n";

    for (auto buf : segment_buffers) delete[] buf;

    return 0;
}
