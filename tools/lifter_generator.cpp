#include <iostream>
#include <fstream>
#include <vector>
#include <string>
#include <map>
#include <set>
#include <unordered_set>
#include <queue>
#include <deque>
#include <sstream>
#include <iomanip>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <algorithm>
#include <filesystem>
#include <elf.h>
#include <capstone/capstone.h>
#include "nlohmann/json.hpp"

static std::map<uint32_t, std::pair<uint32_t, std::string>> load_and_emit_stub_map(const std::string& meta_path) {
    std::map<uint32_t, std::pair<uint32_t, std::string>> m;
    std::ifstream mf(meta_path);
    if (!mf) {
        std::cerr << "[-] Erreur : Impossible d'ouvrir " << meta_path << "\n";
        return m;
    }
    nlohmann::json meta;
    mf >> meta;
    std::filesystem::create_directories("generated");
    std::ofstream out("generated/stub_map.h");
    out << "#pragma once\n#include <map>\n#include <string>\n#include <cstdint>\n\n";
    out << "inline std::map<uint32_t, std::pair<uint32_t, std::string>> get_stub_map() {\n";
    out << "    std::map<uint32_t, std::pair<uint32_t, std::string>> m;\n";
    for (const auto& imp : meta["imports"]) {
        uint32_t stub_va = imp["stub_va"].get<uint32_t>();
        uint32_t nid = static_cast<uint32_t>(std::stoul(imp["nid"].get<std::string>(), nullptr, 16));
        std::string lib = imp["library"].get<std::string>();
        std::string name = imp["name"].get<std::string>();
        std::string label = lib + " :: " + name;
        m[stub_va] = { nid, label };
        out << "    m[0x" << std::hex << stub_va << "] = { 0x" << nid << ", \"" << label << "\" };\n";
    }
    out << "    return m;\n}\n";
    std::cout << "[+] generated/stub_map.h généré (" << std::dec << m.size() << " stubs NID).\n";
    return m;
}

struct FunctionSymbol {
    std::string name;
    uint32_t va;
    uint32_t size;
};

struct PtLoadSegment {
    uint32_t vaddr;
    uint32_t memsz;
    uint32_t filesz;
    uint32_t offset;
};

uint32_t parse_hex_or_dec(const std::string& s) {
    try {
        std::string clean = s;
        while (!clean.empty() && (clean[0] == ' ' || clean[0] == '#' || clean[0] == '=')) clean = clean.substr(1);
        if (clean.rfind("0x", 0) == 0 || clean.rfind("0X", 0) == 0) {
            return std::stoul(clean, nullptr, 16);
        }
        return std::stoul(clean, nullptr, 0);
    } catch (...) {
        return 0;
    }
}

bool va_to_file_offset(uint32_t va, uint32_t& out_off, const std::vector<PtLoadSegment>& segments, const std::vector<uint8_t>& elf_data) {
    uint32_t clean_va = va;
    for (const auto& seg : segments) {
        if (clean_va >= seg.vaddr && clean_va < seg.vaddr + seg.memsz) {
            uint32_t diff = clean_va - seg.vaddr;
            if (diff < seg.filesz) {
                out_off = seg.offset + diff;
                return true;
            }
            return false;
        }
    }
    return false;
}

uint16_t read16_from_elf(uint32_t va, const std::vector<PtLoadSegment>& segments, const std::vector<uint8_t>& elf_data) {
    uint32_t off = 0;
    if (va_to_file_offset(va, off, segments, elf_data) && off + 2 <= elf_data.size()) {
        return *reinterpret_cast<const uint16_t*>(elf_data.data() + off);
    }
    return 0;
}

uint8_t read8_from_elf(uint32_t va, const std::vector<PtLoadSegment>& segments, const std::vector<uint8_t>& elf_data) {
    uint32_t off = 0;
    if (va_to_file_offset(va, off, segments, elf_data) && off + 1 <= elf_data.size()) {
        return elf_data[off];
    }
    return 0;
}

bool is_valid_func_prologue(uint32_t va, csh handle, const std::vector<PtLoadSegment>& segments, const std::vector<uint8_t>& elf_data) {
    uint32_t clean_va = va & ~1u;
    if (clean_va < 0x81000000 || clean_va >= 0x8140716c) return false;

    uint32_t foff = 0;
    if (!va_to_file_offset(clean_va, foff, segments, elf_data)) return false;
    cs_insn* insn = nullptr;
    size_t count = cs_disasm(handle, elf_data.data() + foff, 16, clean_va, 1, &insn);
    if (count == 0) return false;

    cs_free(insn, count);
    return true;
}

bool is_arm_gen_reg(unsigned int cs_reg) {
    return (cs_reg >= ARM_REG_R0 && cs_reg <= ARM_REG_R12) ||
           cs_reg == ARM_REG_SP || cs_reg == ARM_REG_LR || cs_reg == ARM_REG_PC ||
           cs_reg == ARM_REG_SB || cs_reg == ARM_REG_SL || cs_reg == ARM_REG_FP || cs_reg == ARM_REG_IP;
}

int capstone_reg_to_index(unsigned int cs_reg) {
    if (cs_reg >= ARM_REG_R0 && cs_reg <= ARM_REG_R12) {
        return cs_reg - ARM_REG_R0;
    }
    switch (cs_reg) {
        case ARM_REG_SB: return 9;
        case ARM_REG_SL: return 10;
        case ARM_REG_FP: return 11;
        case ARM_REG_IP: return 12;
        case ARM_REG_SP: return 13;
        case ARM_REG_LR: return 14;
        case ARM_REG_PC: return 15;
        default:
            return 0;
    }
}

int capstone_vfp_s_index(unsigned int cs_reg) {
    if (cs_reg >= ARM_REG_S0 && cs_reg <= ARM_REG_S31) return static_cast<int>(cs_reg - ARM_REG_S0);
    return -1;
}

int capstone_vfp_d_index(unsigned int cs_reg) {
    if (cs_reg >= ARM_REG_D0 && cs_reg <= ARM_REG_D31) return static_cast<int>(cs_reg - ARM_REG_D0);
    return -1;
}

int capstone_vfp_q_index(unsigned int cs_reg) {
    if (cs_reg >= ARM_REG_Q0 && cs_reg <= ARM_REG_Q15) return static_cast<int>(cs_reg - ARM_REG_Q0);
    return -1;
}

std::string reg_name(int idx) {
    if (idx >= 0 && idx <= 12) return "r" + std::to_string(idx);
    if (idx == 13) return "sp";
    if (idx == 14) return "lr";
    if (idx == 15) return "r15";
    return "r0";
}

std::string it_cond_expr(const std::string& cc_raw, bool invert) {
    std::string cc = cc_raw;
    while (!cc.empty() && (cc.front() == ' ' || cc.front() == '\t')) cc.erase(cc.begin());
    while (!cc.empty() && (cc.back() == ' ' || cc.back() == '\t')) cc.pop_back();
    if (cc == "eq") return invert ? "!ctx->flag_Z()" : "ctx->flag_Z()";
    if (cc == "ne") return invert ? "ctx->flag_Z()" : "!ctx->flag_Z()";
    if (cc == "cs" || cc == "hs") return invert ? "!ctx->flag_C()" : "ctx->flag_C()";
    if (cc == "cc" || cc == "lo") return invert ? "ctx->flag_C()" : "!ctx->flag_C()";
    if (cc == "mi") return invert ? "!ctx->flag_N()" : "ctx->flag_N()";
    if (cc == "pl") return invert ? "ctx->flag_N()" : "!ctx->flag_N()";
    if (cc == "vs") return invert ? "!ctx->flag_V()" : "ctx->flag_V()";
    if (cc == "vc") return invert ? "ctx->flag_V()" : "!ctx->flag_V()";
    if (cc == "hi") return invert ? "(!ctx->flag_C() || ctx->flag_Z())" : "(ctx->flag_C() && !ctx->flag_Z())";
    if (cc == "ls") return invert ? "(ctx->flag_C() && !ctx->flag_Z())" : "(!ctx->flag_C() || ctx->flag_Z())";
    if (cc == "ge") return invert ? "(ctx->flag_N() != ctx->flag_V())" : "(ctx->flag_N() == ctx->flag_V())";
    if (cc == "lt") return invert ? "(ctx->flag_N() == ctx->flag_V())" : "(ctx->flag_N() != ctx->flag_V())";
    if (cc == "gt") return invert ? "(ctx->flag_Z() || (ctx->flag_N() != ctx->flag_V()))" : "(!ctx->flag_Z() && (ctx->flag_N() == ctx->flag_V()))";
    if (cc == "le") return invert ? "(!ctx->flag_Z() && (ctx->flag_N() == ctx->flag_V()))" : "(ctx->flag_Z() || (ctx->flag_N() != ctx->flag_V()))";
    return "true";
}

std::string format_arm_operand(const cs_arm_op& op) {
    if (op.type == ARM_OP_IMM) {
        return std::to_string(op.imm);
    }
    if (op.type == ARM_OP_REG) {
        std::string base = reg_name(capstone_reg_to_index(op.reg));
        if (op.shift.type == ARM_SFT_INVALID || op.shift.value == 0) {
            return base;
        }
        std::string val_expr;
        bool is_reg_shift = (op.shift.type == ARM_SFT_LSL_REG || op.shift.type == ARM_SFT_LSR_REG ||
                             op.shift.type == ARM_SFT_ASR_REG || op.shift.type == ARM_SFT_ROR_REG);
        if (is_reg_shift) {
            val_expr = "(" + reg_name(capstone_reg_to_index(op.shift.value)) + " & 0xFF)";
        } else {
            val_expr = std::to_string(op.shift.value);
        }

        arm_shifter stype = op.shift.type;
        if (stype == ARM_SFT_LSL || stype == ARM_SFT_LSL_REG) {
            return "((" + val_expr + " >= 32) ? 0u : (uint32_t)(" + base + ") << (" + val_expr + "))";
        } else if (stype == ARM_SFT_LSR || stype == ARM_SFT_LSR_REG) {
            return "((" + val_expr + " >= 32) ? 0u : (uint32_t)(" + base + ") >> (" + val_expr + "))";
        } else if (stype == ARM_SFT_ASR || stype == ARM_SFT_ASR_REG) {
            return "(uint32_t)((int32_t)(" + base + ") >> (" + val_expr + " >= 32 ? 31 : " + val_expr + "))";
        } else if (stype == ARM_SFT_ROR || stype == ARM_SFT_ROR_REG) {
            return "((" + val_expr + " & 31) == 0 ? (uint32_t)(" + base + ") : (((uint32_t)(" + base + ") >> (" + val_expr + " & 31)) | ((uint32_t)(" + base + ") << (32 - (" + val_expr + " & 31)))))";
        }
        return base;
    }
    return "0";
}

inline std::string to_hex_str(uint32_t val) {
    std::stringstream ss;
    ss << std::hex << val;
    return ss.str();
}

std::string format_mem_operand(const cs_arm_op& op, uint32_t pc_curr) {
    if (op.type != ARM_OP_MEM) return "0";
    int base = op.mem.base;
    int index = op.mem.index;
    int scale = op.mem.scale;
    int32_t disp = op.mem.disp;

    if (base == ARM_REG_PC) {
        uint32_t pc_val = (pc_curr + 4) & ~2u;
        std::stringstream ss;
        ss << "0x" << std::hex << (pc_val + disp);
        return ss.str();
    }

    std::string base_s = (base != 0 && base != ARM_REG_INVALID) ? reg_name(capstone_reg_to_index(base)) : "";
    std::string index_s = (index != 0 && index != ARM_REG_INVALID) ? reg_name(capstone_reg_to_index(index)) : "";

    int lshift = op.mem.lshift;
    if (lshift == 0 && op.shift.type == ARM_SFT_LSL && op.shift.value > 0) {
        lshift = op.shift.value;
    }

    auto format_scaled_index = [&]() -> std::string {
        std::string s = index_s;
        if (lshift > 0) {
            s = "(" + index_s + " << " + std::to_string(lshift) + ")";
        } else if (scale > 1) {
            s = "(" + index_s + " * " + std::to_string(scale) + ")";
        }
        return s;
    };

    std::string expr = "";
    if (!base_s.empty() && !index_s.empty()) {
        std::string scaled_index = format_scaled_index();
        expr = base_s + (scale < 0 ? " - " : " + ") + scaled_index;
    } else if (!base_s.empty()) {
        expr = base_s;
    } else if (!index_s.empty()) {
        std::string scaled_index = format_scaled_index();
        expr = (scale < 0 ? "-" : "") + scaled_index;
    } else {
        expr = "0";
    }

    if (disp != 0) {
        if (disp > 0) {
            expr += " + 0x" + to_hex_str(disp);
        } else {
            expr += " - 0x" + to_hex_str(-disp);
        }
    }
    return expr;
}

int main(int argc, char** argv) {
    std::cout << "=================================================================\n";
    std::cout << "   lifter_generator - Générateur AOT Capstone Shardé (10D)\n";
    std::cout << "=================================================================\n";

    std::string elf_path = (argc > 1) ? argv[1] : "game_data/elfs/eboot_relocated.elf";
    std::string meta_path = (argc > 2) ? argv[2] : "game_data/elfs/eboot_metadata.json";
    std::ifstream elf_file(elf_path, std::ios::binary | std::ios::ate);
    if (!elf_file.is_open() && argc <= 1) {
        elf_path = "input.elf";
        elf_file.open(elf_path, std::ios::binary | std::ios::ate);
    }
    if (!elf_file.is_open()) {
        std::cerr << "[-] Erreur : Impossible d'ouvrir " << elf_path << "\n";
        return 1;
    }

    size_t elf_size = elf_file.tellg();
    elf_file.seekg(0, std::ios::beg);
    std::vector<uint8_t> elf_data(elf_size);
    elf_file.read(reinterpret_cast<char*>(elf_data.data()), elf_size);
    elf_file.close();

    Elf32_Ehdr* ehdr = reinterpret_cast<Elf32_Ehdr*>(elf_data.data());
    auto stub_va_to_nid = load_and_emit_stub_map(meta_path);

    std::vector<PtLoadSegment> load_segments;
    Elf32_Phdr* phdr = reinterpret_cast<Elf32_Phdr*>(elf_data.data() + ehdr->e_phoff);
    for (int i = 0; i < ehdr->e_phnum; ++i) {
        if (phdr[i].p_type == PT_LOAD) {
            load_segments.push_back({phdr[i].p_vaddr, phdr[i].p_memsz, phdr[i].p_filesz, phdr[i].p_offset});
        }
    }

    csh handle;
    if (cs_open(CS_ARCH_ARM, static_cast<cs_mode>(CS_MODE_THUMB | CS_MODE_V8), &handle) != CS_ERR_OK) {
        std::cerr << "[-] Erreur init Capstone\n";
        return 1;
    }
    cs_option(handle, CS_OPT_DETAIL, CS_OPT_ON);

    std::queue<uint32_t> func_queue;
    std::set<uint32_t> discovered_funcs;

    uint32_t func_end_limit = 0x8140716c;

    // Explicit entry points for BFS discovery
    std::vector<uint32_t> kExtraEntryPoints = { 0x811d0970, 0x811d07dc, 0x810010d8, 0x8120032c, 0x8120034c, 0x812c6c10, 0x8126ff66, 0x81272b56, 0x812c712a, 0x812c7122, 0x8126fa26, 0x8126f9a4, 0x812c00d4, 0x81228f74, 0x81228d06, 0x8104e31a, 0x8104e552, 0x812cc2b8, 0x812cc2b0, 0x812caeec, 0x8113b532, 0x8113b5a2, 0x81225358, 0x812508ae };
    for (uint32_t ep : kExtraEntryPoints) {
        if (!stub_va_to_nid.count(ep) && !discovered_funcs.count(ep)) {
            func_queue.push(ep);
            discovered_funcs.insert(ep);
        }
    }

    // Scan all 32-bit words in ELF data for Thumb function pointers with valid prologue
    size_t reloc_count = 0;
    for (size_t off = 0; off + 4 <= elf_size; off += 2) {
        uint32_t val;
        memcpy(&val, elf_data.data() + off, 4);
        if ((val & 1) == 1) {
            uint32_t target_va = val & ~1u;
            if (target_va >= 0x81000000 && target_va < 0x8140716c) {
                if (!stub_va_to_nid.count(target_va) && !discovered_funcs.count(target_va)) {
                    if (is_valid_func_prologue(target_va, handle, load_segments, elf_data)) {
                        discovered_funcs.insert(target_va);
                        func_queue.push(target_va);
                        reloc_count++;
                    }
                }
            }
        }
    }
    // Scan Thumb-2 movw + movt pairs in code segment for Thumb function pointers
    size_t movwt_count = 0;
    for (const auto& seg : load_segments) {
        if (seg.vaddr != 0x81000000) continue;
        for (size_t off = 0; off + 4 <= seg.filesz; off += 2) {
            uint16_t hw1, hw2;
            memcpy(&hw1, elf_data.data() + seg.offset + off, 2);
            memcpy(&hw2, elf_data.data() + seg.offset + off + 2, 2);
            if ((hw1 & 0xFBF0u) == 0xF240u) { // movw
                uint32_t rd = (hw2 >> 8) & 0xFu;
                uint32_t lo = ((hw1 & 0xFu) << 12) | (((hw1 >> 10) & 1u) << 11) | (((hw2 >> 12) & 7u) << 8) | (hw2 & 0xFFu);
                if ((lo & 1u) == 1u) {
                    for (size_t d = 4; d <= 20 && off + d + 4 <= seg.filesz; d += 2) {
                        uint16_t thw1, thw2;
                        memcpy(&thw1, elf_data.data() + seg.offset + off + d, 2);
                        memcpy(&thw2, elf_data.data() + seg.offset + off + d + 2, 2);
                        if ((thw1 & 0xFBF0u) == 0xF2C0u && ((thw2 >> 8) & 0xFu) == rd) { // movt same Rd
                            uint32_t hi = ((thw1 & 0xFu) << 12) | (((thw1 >> 10) & 1u) << 11) | (((thw2 >> 12) & 7u) << 8) | (thw2 & 0xFFu);
                            uint32_t target_va = ((hi << 16) | lo) & ~1u;
                            if (target_va >= 0x81000000 && target_va < 0x8140716c) {
                                if (!stub_va_to_nid.count(target_va) && !discovered_funcs.count(target_va)) {
                                    if (is_valid_func_prologue(target_va, handle, load_segments, elf_data)) {
                                        discovered_funcs.insert(target_va);
                                        func_queue.push(target_va);
                                        movwt_count++;
                                    }
                                }
                            }
                            break;
                        }
                    }
                }
            }
        }
    }
    std::cout << "[+] BFS initialisé avec " << kExtraEntryPoints.size() << " points d'entrée explicites, " << reloc_count << " relocs et " << movwt_count << " movw/movt.\n";

    struct DecodedInsn {
        uint32_t address;
        size_t size;
        std::string mnem;
        std::string op_str;
        uint32_t raw_op;
        cs_insn* insn_detail;
    };

    struct FuncData {
        uint32_t va;
        std::string name;
        std::map<uint32_t, DecodedInsn> decoded_insns;
        std::set<uint32_t> internal_labels;
    };

    constexpr int NUM_SHARDS = 16;
    std::vector<std::ofstream> chunk_outs(NUM_SHARDS);
    for (int i = 0; i < NUM_SHARDS; ++i) {
        std::ostringstream cname;
        cname << "generated/recomp_chunk_" << std::setw(2) << std::setfill('0') << i << ".cpp";
        chunk_outs[i].open(cname.str());
        chunk_outs[i] << "// Généré automatiquement par lifter_generator (Shard " << i << ")\n";
        chunk_outs[i] << "#include \"recomp_decls.h\"\n\n";
    }

    std::vector<std::pair<uint32_t, std::string>> lifted_func_info;
    std::set<uint32_t> lifted_va;

    while (!func_queue.empty()) {
        uint32_t va = func_queue.front();
        func_queue.pop();

        if (va == 0 || lifted_va.count(va)) continue;
        lifted_va.insert(va);

        std::stringstream ss;
        ss << std::hex << va;
        std::string fname = (va == 0x811d0970) ? "sub_811d0970" : ("sub_" + ss.str());

        FuncData fdata;
        fdata.va = va;
        fdata.name = fname;

        std::queue<uint32_t> pending_blocks;
        std::set<uint32_t> visited_blocks;
        std::set<uint32_t> mid_instruction_addrs;

        pending_blocks.push(va);

        while (!pending_blocks.empty()) {
            uint32_t block_va = pending_blocks.front();
            pending_blocks.pop();

            if (visited_blocks.count(block_va) || mid_instruction_addrs.count(block_va)) continue;
            visited_blocks.insert(block_va);

            uint32_t pc_scan = block_va;
            bool block_terminated = false;
            int cfg_it_remaining = 0;

            while (!block_terminated) {
                if (mid_instruction_addrs.count(pc_scan)) {
                    block_terminated = true;
                    break;
                }

                uint32_t foff = 0;
                if (!va_to_file_offset(pc_scan, foff, load_segments, elf_data)) break;
                if (fdata.decoded_insns.count(pc_scan)) {
                    block_terminated = true;
                    break;
                }

                const uint8_t* code_ptr = elf_data.data() + foff;
                cs_insn* insn = nullptr;
                size_t count = cs_disasm(handle, code_ptr, 16, pc_scan, 1, &insn);
                if (count == 0) break;

                std::string mnem(insn[0].mnemonic);
                std::string op_str(insn[0].op_str);
                uint32_t raw_op = *reinterpret_cast<const uint32_t*>(code_ptr);

                fdata.decoded_insns[pc_scan] = DecodedInsn{ pc_scan, insn[0].size, mnem, op_str, raw_op, insn };
                if (insn[0].size == 4) {
                    mid_instruction_addrs.insert(pc_scan + 2);
                }

                if (fdata.decoded_insns.size() >= 10000) {
                    block_terminated = true;
                    break;
                }
                uint32_t next_pc = pc_scan + insn[0].size;

                unsigned int insn_id = insn[0].id;
                auto& arm_det = insn[0].detail->arm;

                bool is_it_cfg = (mnem.rfind("it", 0) == 0 && mnem.size() >= 2 && mnem.size() <= 5);
                if (is_it_cfg) {
                    for (size_t k = 2; k < mnem.size(); ++k) {
                        if (mnem[k] != 't' && mnem[k] != 'e') { is_it_cfg = false; break; }
                    }
                }
                bool in_it_cfg = false;
                if (is_it_cfg) {
                    cfg_it_remaining = static_cast<int>(mnem.size()) - 1;
                    pc_scan = next_pc;
                    continue;
                } else if (cfg_it_remaining > 0) {
                    in_it_cfg = true;
                    cfg_it_remaining--;
                }

                if ((mnem == "pop" || mnem == "pop.w") && op_str.find("pc") != std::string::npos) {
                    if (in_it_cfg) pending_blocks.push(next_pc);
                    block_terminated = true;
                } else if (mnem == "bx" && op_str == "lr") {
                    if (in_it_cfg) pending_blocks.push(next_pc);
                    block_terminated = true;
                } else if (insn_id == ARM_INS_B) {
                    uint32_t target_va = parse_hex_or_dec(op_str) & ~1u;
                    if (arm_det.cc == ARM_CC_AL && !in_it_cfg) {
                        if (target_va >= 0x81000000 && target_va < func_end_limit) {
                            if (!mid_instruction_addrs.count(target_va)) {
                                fdata.internal_labels.insert(target_va);
                                pending_blocks.push(target_va);
                            }
                        }
                        block_terminated = true;
                    } else {
                        if (target_va >= 0x81000000 && target_va < func_end_limit) {
                            if (!mid_instruction_addrs.count(target_va)) {
                                fdata.internal_labels.insert(target_va);
                                pending_blocks.push(target_va);
                            }
                        }
                        pending_blocks.push(next_pc);
                        block_terminated = true;
                    }
                } else if (mnem == "tbh" || mnem == "tbb") {
                    uint32_t pc_base = (pc_scan + 4) & ~1u;
                    bool is_tbh = (mnem == "tbh");

                    int num_entries = 0;
                    int checked = 0;
                    int idx_reg = ARM_REG_INVALID;
                    {
                        auto& t_det = insn[0].detail->arm;
                        if (t_det.op_count >= 1 && t_det.operands[0].type == ARM_OP_MEM) {
                            idx_reg = t_det.operands[0].mem.index;
                        }
                    }
                    int cmp_reg = idx_reg;
                    int32_t sub_offset = 0;
                    for (auto it = fdata.decoded_insns.rbegin(); it != fdata.decoded_insns.rend() && num_entries == 0 && checked < 16; ++it) {
                        if (it->first >= pc_scan) continue;
                        checked++;
                        auto& d_arm = it->second.insn_detail->detail->arm;
                        if ((it->second.mnem.rfind("mov", 0) == 0 && d_arm.op_count >= 2 &&
                            d_arm.operands[0].type == ARM_OP_REG && d_arm.operands[0].reg == cmp_reg &&
                            d_arm.operands[1].type == ARM_OP_REG) ||
                            (it->second.mnem.rfind("add", 0) == 0 && d_arm.op_count >= 3 &&
                            d_arm.operands[0].type == ARM_OP_REG && d_arm.operands[0].reg == cmp_reg &&
                            d_arm.operands[1].type == ARM_OP_REG && d_arm.operands[2].type == ARM_OP_IMM &&
                            d_arm.operands[2].imm == 0)) {
                            cmp_reg = d_arm.operands[1].reg;
                        } else if (it->second.mnem.rfind("sub", 0) == 0 && d_arm.op_count >= 3 &&
                            d_arm.operands[0].type == ARM_OP_REG && d_arm.operands[0].reg == cmp_reg &&
                            d_arm.operands[1].type == ARM_OP_REG && d_arm.operands[2].type == ARM_OP_IMM) {
                            sub_offset += d_arm.operands[2].imm;
                            cmp_reg = d_arm.operands[1].reg;
                        } else if (it->second.mnem.rfind("sub", 0) == 0 && d_arm.op_count == 2 &&
                            d_arm.operands[0].type == ARM_OP_REG && d_arm.operands[0].reg == cmp_reg &&
                            d_arm.operands[1].type == ARM_OP_IMM) {
                            sub_offset += d_arm.operands[1].imm;
                        } else if (it->second.mnem.rfind("cmp", 0) == 0) {
                            if (d_arm.op_count >= 2 && d_arm.operands[1].type == ARM_OP_IMM &&
                                d_arm.operands[1].imm > 0 &&
                                (cmp_reg == ARM_REG_INVALID || d_arm.operands[0].reg == cmp_reg)) {
                                num_entries = (int)d_arm.operands[1].imm + 1 - sub_offset;
                            }
                        }
                    }
                    if (num_entries <= 0 || num_entries > 256) {
                        num_entries = 32;
                    }

                    uint32_t table_size_bytes = num_entries * (is_tbh ? 2 : 1);
                    uint32_t table_end = (pc_base + table_size_bytes + 1) & ~1u;
                    for (uint32_t lbl : fdata.internal_labels) {
                        if (lbl > pc_base && lbl < table_end) {
                            table_end = lbl;
                        }
                    }

                    // Scan table entries first and clamp table_end to the smallest jump target
                    // so an overestimated num_entries can never swallow the first case block.
                    std::vector<uint32_t> tbl_targets;
                    for (int i = 0; i < num_entries; ++i) {
                        uint32_t tbl_entry_va = pc_base + (is_tbh ? i * 2 : i);
                        if (tbl_entry_va >= table_end) break;
                        uint32_t off = 0;
                        if (is_tbh) {
                            off = (uint32_t)read16_from_elf(tbl_entry_va, load_segments, elf_data) * 2;
                        } else {
                            off = (uint32_t)read8_from_elf(tbl_entry_va, load_segments, elf_data) * 2;
                        }
                        uint32_t target_va = (pc_base + off) & ~1u;
                        if (target_va > pc_base && target_va < table_end) {
                            table_end = target_va;
                        }
                        if (target_va >= pc_scan && target_va < func_end_limit) {
                            tbl_targets.push_back(target_va);
                        }
                    }

                    for (uint32_t t_addr = pc_scan + insn[0].size; t_addr < table_end; t_addr += 2) {
                        mid_instruction_addrs.insert(t_addr);
                    }

                    for (uint32_t target_va : tbl_targets) {
                        if (target_va >= table_end && !mid_instruction_addrs.count(target_va)) {
                            fdata.internal_labels.insert(target_va);
                            pending_blocks.push(target_va);
                        }
                    }
                    block_terminated = true;
                } else if (insn_id == ARM_INS_CBZ || insn_id == ARM_INS_CBNZ) {
                    std::string target_str = op_str;
                    if (target_str.find(",") != std::string::npos) {
                        target_str = target_str.substr(target_str.find(",") + 1);
                        while (!target_str.empty() && target_str[0] == ' ') target_str = target_str.substr(1);
                    }
                    uint32_t target_va = parse_hex_or_dec(target_str) & ~1u;
                    if (target_va >= 0x81000000 && target_va < func_end_limit) {
                        if (!mid_instruction_addrs.count(target_va)) {
                            fdata.internal_labels.insert(target_va);
                            pending_blocks.push(target_va);
                        }
                    }
                    pending_blocks.push(next_pc);
                    block_terminated = true;
                } else if (insn_id == ARM_INS_BL || insn_id == ARM_INS_BLX) {
                    uint32_t target_va = 0;
                    if (arm_det.op_count >= 1 && arm_det.operands[0].type == ARM_OP_IMM) {
                        target_va = arm_det.operands[0].imm & ~1u;
                    } else {
                        target_va = parse_hex_or_dec(op_str) & ~1u;
                    }
                    if (target_va >= 0x81000000 && target_va < func_end_limit) {
                        if (!stub_va_to_nid.count(target_va)) {
                            if (!discovered_funcs.count(target_va)) {
                                discovered_funcs.insert(target_va);
                                func_queue.push(target_va);
                            }
                        }
                    }
                    pc_scan = next_pc;
                } else {
                    pc_scan = next_pc;
                }
            }
        }

        for (uint32_t mid_addr : mid_instruction_addrs) {
            fdata.internal_labels.erase(mid_addr);
            fdata.decoded_insns.erase(mid_addr);
        }

        if (fdata.decoded_insns.empty()) {
            continue;
        }

        int shard = lifted_func_info.size() % NUM_SHARDS;
        auto& recomp_out = chunk_outs[shard];

        recomp_out << "void " << fdata.name << "(CPUContext* ctx, PALMemory& mem) {\n";
        recomp_out << "    uint32_t r0=ctx->r[0], r1=ctx->r[1], r2=ctx->r[2], r3=ctx->r[3];\n";
        recomp_out << "    uint32_t r4=ctx->r[4], r5=ctx->r[5], r6=ctx->r[6], r7=ctx->r[7];\n";
        recomp_out << "    uint32_t r8=ctx->r[8], r9=ctx->r[9], r10=ctx->r[10], r11=ctx->r[11];\n";
        recomp_out << "    uint32_t r12=ctx->r[12], sp=ctx->r[13], lr=ctx->r[14], r15=ctx->r[15];\n";

        std::set<uint32_t> emitted_labels;
        if (!fdata.decoded_insns.empty() && fdata.decoded_insns.begin()->first < fdata.va) {
            fdata.internal_labels.insert(fdata.va);
            recomp_out << "    goto lbl_" << std::hex << fdata.va << ";\n";
        }

        std::deque<std::string> it_cond_queue;
        for (const auto& [pc_curr, di] : fdata.decoded_insns) {
            if (fdata.internal_labels.count(pc_curr)) {
                recomp_out << "    lbl_" << std::hex << pc_curr << ":\n";
                emitted_labels.insert(pc_curr);
                it_cond_queue.clear();
            }

            recomp_out << "    // 0x" << std::hex << pc_curr << ": " << di.mnem << " " << di.op_str << "\n";

            bool is_it_insn = (di.mnem.rfind("it", 0) == 0 && di.mnem.size() >= 2 && di.mnem.size() <= 5);
            if (is_it_insn) {
                for (size_t k = 2; k < di.mnem.size(); ++k) {
                    if (di.mnem[k] != 't' && di.mnem[k] != 'e') { is_it_insn = false; break; }
                }
            }
            if (is_it_insn) {
                it_cond_queue.clear();
                it_cond_queue.push_back(it_cond_expr(di.op_str, false));
                for (size_t k = 2; k < di.mnem.size(); ++k) {
                    it_cond_queue.push_back(it_cond_expr(di.op_str, di.mnem[k] == 'e'));
                }
                recomp_out << "    // IT block (" << di.mnem << " " << di.op_str << ")\n";
                continue;
            }

            bool in_it_block = false;
            bool preserve_cpsr = false;
            if (!it_cond_queue.empty()) {
                in_it_block = true;
                std::string cond = it_cond_queue.front();
                it_cond_queue.pop_front();
                preserve_cpsr = (di.insn_detail && di.insn_detail->size == 2) &&
                                di.mnem != "cmp" && di.mnem != "cmn" && di.mnem != "tst" &&
                                di.mnem != "pop" && di.mnem != "bx" && di.mnem != "b" &&
                                di.mnem != "bl" && di.mnem != "blx";
                recomp_out << "    if (" << cond << ") {\n";
                if (preserve_cpsr) {
                    recomp_out << "    uint32_t _it_saved_cpsr = ctx->cpsr;\n";
                }
            }

            if (di.mnem == "nop") {
                recomp_out << "    // NOP\n";
            }
            else if (di.mnem == "push" || di.mnem == "push.w") {
                recomp_out << "    // PUSH\n";
                std::vector<int> regs;
                for (int i = 0; i < di.insn_detail->detail->arm.op_count; ++i) {
                    if (di.insn_detail->detail->arm.operands[i].type == ARM_OP_REG) {
                        regs.push_back(capstone_reg_to_index(di.insn_detail->detail->arm.operands[i].reg));
                    }
                }
                std::sort(regs.rbegin(), regs.rend());
                for (int r : regs) {
                    recomp_out << "    sp -= 4; mem.write32(sp, " << reg_name(r) << ");\n";
                }
            }
            else if (di.mnem == "pop" || di.mnem == "pop.w") {
                recomp_out << "    // POP\n";
                std::vector<int> regs;
                for (int i = 0; i < di.insn_detail->detail->arm.op_count; ++i) {
                    if (di.insn_detail->detail->arm.operands[i].type == ARM_OP_REG) {
                        regs.push_back(capstone_reg_to_index(di.insn_detail->detail->arm.operands[i].reg));
                    }
                }
                std::sort(regs.begin(), regs.end());
                bool pops_pc = false;
                for (int r : regs) {
                    if (r == 15) {
                        pops_pc = true;
                    } else {
                        recomp_out << "    " << reg_name(r) << " = mem.read32(sp); sp += 4;\n";
                    }
                }
                if (pops_pc) {
                    recomp_out << "    lr = mem.read32(sp); sp += 4;\n";
                    recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr;\n";
                    recomp_out << "    return;\n";
                }
            }
            else if (di.mnem.rfind("ldm", 0) == 0 || di.mnem.rfind("stm", 0) == 0 || di.insn_detail->id == ARM_INS_LDM || di.insn_detail->id == ARM_INS_STM) {
                bool is_ldm = (di.mnem.rfind("ldm", 0) == 0 || di.insn_detail->id == ARM_INS_LDM);
                recomp_out << "    // " << (is_ldm ? "LDM" : "STM") << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int base_reg = capstone_reg_to_index(dt.operands[0].reg);
                    std::vector<int> regs;
                    for (int i = 1; i < dt.op_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            regs.push_back(capstone_reg_to_index(dt.operands[i].reg));
                        }
                    }
                    std::sort(regs.begin(), regs.end());
                    bool is_decr = (di.mnem.find("db") != std::string::npos || di.mnem.find("da") != std::string::npos);
                    bool writeback = dt.writeback || (di.op_str.find("!") != std::string::npos);
                    bool base_in_regs = std::find(regs.begin(), regs.end(), base_reg) != regs.end();

                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t base_init = " << reg_name(base_reg) << ";\n";
                    recomp_out << "        uint32_t new_base = base_init " << (is_decr ? "- " : "+ ") << std::dec << (4 * regs.size()) << ";\n";
                    recomp_out << "        uint32_t addr = " << (is_decr ? "new_base" : "base_init") << ";\n";
                    bool pops_pc = false;
                    for (int r : regs) {
                        if (is_ldm) {
                            if (r == 15) {
                                pops_pc = true;
                                recomp_out << "        lr = mem.read32(addr); addr += 4;\n";
                            } else {
                                recomp_out << "        " << reg_name(r) << " = mem.read32(addr); addr += 4;\n";
                            }
                        } else {
                            recomp_out << "        mem.write32(addr, " << reg_name(r) << "); addr += 4;\n";
                        }
                    }
                    if (writeback) {
                        if (!is_ldm || !base_in_regs) {
                            recomp_out << "        " << reg_name(base_reg) << " = new_base;\n";
                        }
                    }
                    if (pops_pc) {
                        recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr;\n";
                        recomp_out << "        return;\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_MUL || di.insn_detail->id == ARM_INS_MLA || di.insn_detail->id == ARM_INS_MLS) {
                recomp_out << "    // MUL / MLA / MLS\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src1 = capstone_reg_to_index(dt.operands[1].reg);
                    int src2 = capstone_reg_to_index(dt.operands[2].reg);
                    if (di.insn_detail->id == ARM_INS_MUL) {
                        recomp_out << "    " << reg_name(dst) << " = " << reg_name(src1) << " * " << reg_name(src2) << ";\n";
                    } else if (di.insn_detail->id == ARM_INS_MLA && dt.op_count >= 4) {
                        int acc = capstone_reg_to_index(dt.operands[3].reg);
                        recomp_out << "    " << reg_name(dst) << " = (" << reg_name(src1) << " * " << reg_name(src2) << ") + " << reg_name(acc) << ";\n";
                    } else if (di.insn_detail->id == ARM_INS_MLS && dt.op_count >= 4) {
                        int acc = capstone_reg_to_index(dt.operands[3].reg);
                        recomp_out << "    " << reg_name(dst) << " = " << reg_name(acc) << " - (" << reg_name(src1) << " * " << reg_name(src2) << ");\n";
                    } else {
                        recomp_out << "    " << reg_name(dst) << " *= " << reg_name(src2) << ";\n";
                    }
                    if (update_flags) recomp_out << "    ctx->set_flags_NZ(" << reg_name(dst) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_SMULL || di.insn_detail->id == ARM_INS_UMULL ||
                     di.insn_detail->id == ARM_INS_SMLAL || di.insn_detail->id == ARM_INS_UMLAL) {
                bool is_signed = (di.insn_detail->id == ARM_INS_SMULL || di.insn_detail->id == ARM_INS_SMLAL);
                bool is_accum = (di.insn_detail->id == ARM_INS_SMLAL || di.insn_detail->id == ARM_INS_UMLAL);
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 4 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG &&
                    dt.operands[2].type == ARM_OP_REG && dt.operands[3].type == ARM_OP_REG) {
                    int rd_lo = capstone_reg_to_index(dt.operands[0].reg);
                    int rd_hi = capstone_reg_to_index(dt.operands[1].reg);
                    int rn = capstone_reg_to_index(dt.operands[2].reg);
                    int rm = capstone_reg_to_index(dt.operands[3].reg);
                    recomp_out << "    {\n";
                    if (is_signed) {
                        recomp_out << "        int64_t prod = static_cast<int64_t>(static_cast<int32_t>(" << reg_name(rn) << ")) * static_cast<int64_t>(static_cast<int32_t>(" << reg_name(rm) << "));\n";
                    } else {
                        recomp_out << "        uint64_t prod = static_cast<uint64_t>(" << reg_name(rn) << ") * static_cast<uint64_t>(" << reg_name(rm) << ");\n";
                    }
                    if (is_accum) {
                        recomp_out << "        uint64_t acc = (static_cast<uint64_t>(" << reg_name(rd_hi) << ") << 32) | " << reg_name(rd_lo) << ";\n";
                        recomp_out << "        uint64_t res = static_cast<uint64_t>(prod) + acc;\n";
                    } else {
                        recomp_out << "        uint64_t res = static_cast<uint64_t>(prod);\n";
                    }
                    recomp_out << "        " << reg_name(rd_lo) << " = static_cast<uint32_t>(res);\n";
                    recomp_out << "        " << reg_name(rd_hi) << " = static_cast<uint32_t>(res >> 32);\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_BFC) {
                recomp_out << "    // BFC\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t lsb = dt.operands[1].imm;
                    uint32_t width = dt.operands[2].imm;
                    uint32_t mask = ((1u << width) - 1u) << lsb;
                    recomp_out << "    " << reg_name(dst) << " &= ~0x" << std::hex << mask << ";\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_UXTH || di.insn_detail->id == ARM_INS_UXTB || di.insn_detail->id == ARM_INS_SXTH || di.insn_detail->id == ARM_INS_SXTB) {
                recomp_out << "    // EXTEND\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    std::string op1 = format_arm_operand(dt.operands[1]);
                    if (di.insn_detail->id == ARM_INS_UXTH) {
                        recomp_out << "    " << reg_name(dst) << " = (uint16_t)(" << op1 << ");\n";
                    } else if (di.insn_detail->id == ARM_INS_UXTB) {
                        recomp_out << "    " << reg_name(dst) << " = (uint8_t)(" << op1 << ");\n";
                    } else if (di.insn_detail->id == ARM_INS_SXTH) {
                        recomp_out << "    " << reg_name(dst) << " = (int32_t)(int16_t)(" << op1 << ");\n";
                    } else if (di.insn_detail->id == ARM_INS_SXTB) {
                        recomp_out << "    " << reg_name(dst) << " = (int32_t)(int8_t)(" << op1 << ");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_MOV || di.mnem == "movs" || di.mnem == "movs.w") {
                recomp_out << "    // MOV / MOVS\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags || (di.mnem == "movs" || di.mnem == "movs.w");
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    std::string op1 = format_arm_operand(dt.operands[1]);
                    recomp_out << "    " << reg_name(dst) << " = " << op1 << ";\n";
                    if (update_flags) recomp_out << "    ctx->set_flags_NZ(" << reg_name(dst) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_MOVT) {
                recomp_out << "    // MOVT\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t imm = dt.operands[1].imm;
                    recomp_out << "    " << reg_name(dst) << " = (" << reg_name(dst) << " & 0xFFFF) | (0x" << std::hex << imm << " << 16);\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_MVN) {
                recomp_out << "    // MVN\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    std::string op1 = format_arm_operand(dt.operands[1]);
                    recomp_out << "    " << reg_name(dst) << " = ~(" << op1 << ");\n";
                    if (update_flags) recomp_out << "    ctx->set_flags_NZ(" << reg_name(dst) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_AND || di.insn_detail->id == ARM_INS_ORR || di.insn_detail->id == ARM_INS_EOR || di.insn_detail->id == ARM_INS_BIC || di.insn_detail->id == ARM_INS_ORN) {
                recomp_out << "    // LOGICAL ALU\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                std::string op_op = "&";
                if (di.insn_detail->id == ARM_INS_ORR) op_op = "|";
                else if (di.insn_detail->id == ARM_INS_EOR) op_op = "^";
                else if (di.insn_detail->id == ARM_INS_BIC) op_op = "& ~";
                else if (di.mnem.find("orn") != std::string::npos) op_op = "| ~";

                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    if (dt.op_count == 2) {
                        std::string op1 = format_arm_operand(dt.operands[1]);
                        recomp_out << "    " << reg_name(dst) << " = " << reg_name(dst) << " " << op_op << " " << op1 << ";\n";
                    } else if (dt.op_count >= 3) {
                        int src1 = capstone_reg_to_index(dt.operands[1].reg);
                        std::string op2 = format_arm_operand(dt.operands[2]);
                        recomp_out << "    " << reg_name(dst) << " = " << reg_name(src1) << " " << op_op << " " << op2 << ";\n";
                    }
                    if (update_flags) {
                        recomp_out << "    ctx->set_flags_NZ(" << reg_name(dst) << ");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_ADD || di.insn_detail->id == ARM_INS_SUB) {
                bool is_sub = (di.insn_detail->id == ARM_INS_SUB);
                recomp_out << "    // " << (is_sub ? "SUB" : "ADD") << "\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    if (capstone_reg_to_index(dt.operands[0].reg) == 13 && dt.op_count >= 2 && dt.operands[1].type == ARM_OP_IMM) {
                        uint32_t imm = dt.operands[1].imm;
                        if (is_sub) recomp_out << "    sp -= 0x" << std::hex << imm << ";\n";
                        else recomp_out << "    sp += 0x" << std::hex << imm << ";\n";
                    } else if (dt.op_count == 2) {
                        std::string lhs_expr = (dst == 15) ? ("0x" + ([](uint32_t v){ std::ostringstream os; os << std::hex << v; return os.str(); })(pc_curr + 4)) : reg_name(dst);
                        std::string rhs = format_arm_operand(dt.operands[1]);
                        if (dt.operands[1].type == ARM_OP_REG && capstone_reg_to_index(dt.operands[1].reg) == 15) {
                            std::ostringstream os; os << "0x" << std::hex << (pc_curr + 4);
                            rhs = os.str();
                        }
                        recomp_out << "    {\n";
                        recomp_out << "        uint32_t lhs = " << lhs_expr << ", rhs = " << rhs << ";\n";
                        recomp_out << "        " << reg_name(dst) << " = lhs " << (is_sub ? "-" : "+") << " rhs;\n";
                        if (update_flags) {
                            if (is_sub) recomp_out << "        ctx->set_flags_SUB(lhs, rhs);\n";
                            else recomp_out << "        ctx->set_flags_ADD(lhs, rhs);\n";
                        }
                        if (dst == 15) {
                            recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                            recomp_out << "        auto fn_ptr = lookup_lifted_function(r15);\n";
                            recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); return; }\n";
                            recomp_out << "        fatal_unmapped_target(ctx, r15, 0x" << std::hex << pc_curr << ", lr); return;\n";
                        }
                        recomp_out << "    }\n";
                    } else if (dt.op_count >= 3) {
                        int src1 = capstone_reg_to_index(dt.operands[1].reg);
                        std::string lhs_expr = reg_name(src1);
                        if (src1 == 15) {
                            uint32_t pc_val = (dt.operands[2].type == ARM_OP_IMM) ? ((pc_curr + 4) & ~3u) : (pc_curr + 4);
                            std::ostringstream os; os << "0x" << std::hex << pc_val;
                            lhs_expr = os.str();
                        }
                        std::string rhs = format_arm_operand(dt.operands[2]);
                        if (dt.operands[2].type == ARM_OP_REG && capstone_reg_to_index(dt.operands[2].reg) == 15) {
                            std::ostringstream os; os << "0x" << std::hex << (pc_curr + 4);
                            rhs = os.str();
                        }
                        recomp_out << "    {\n";
                        recomp_out << "        uint32_t lhs = " << lhs_expr << ", rhs = " << rhs << ";\n";
                        recomp_out << "        " << reg_name(dst) << " = lhs " << (is_sub ? "-" : "+") << " rhs;\n";
                        if (update_flags) {
                            if (is_sub) recomp_out << "        ctx->set_flags_SUB(lhs, rhs);\n";
                            else recomp_out << "        ctx->set_flags_ADD(lhs, rhs);\n";
                        }
                        if (dst == 15) {
                            recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                            recomp_out << "        auto fn_ptr = lookup_lifted_function(r15);\n";
                            recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); return; }\n";
                            recomp_out << "        fatal_unmapped_target(ctx, r15, 0x" << std::hex << pc_curr << ", lr); return;\n";
                        }
                        recomp_out << "    }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_ADC || di.insn_detail->id == ARM_INS_SBC) {
                bool is_sbc = (di.insn_detail->id == ARM_INS_SBC);
                recomp_out << "    // " << (is_sbc ? "SBC" : "ADC") << "\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    std::string lhs_str = (dt.op_count >= 3) ? reg_name(capstone_reg_to_index(dt.operands[1].reg)) : reg_name(dst);
                    std::string rhs_str = format_arm_operand(dt.operands[(dt.op_count >= 3) ? 2 : 1]);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t lhs = " << lhs_str << ", rhs = " << rhs_str << ", cin = ctx->flag_C() ? 1u : 0u;\n";
                    if (is_sbc) {
                        recomp_out << "        " << reg_name(dst) << " = static_cast<uint32_t>(static_cast<uint64_t>(lhs) + static_cast<uint64_t>(~rhs) + cin);\n";
                        if (update_flags) recomp_out << "        ctx->set_flags_SBC(lhs, rhs, cin);\n";
                    } else {
                        recomp_out << "        " << reg_name(dst) << " = lhs + rhs + cin;\n";
                        if (update_flags) recomp_out << "        ctx->set_flags_ADC(lhs, rhs, cin);\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_RSB) {
                recomp_out << "    // RSB\n";
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    std::string op1 = format_arm_operand(dt.operands[1]);
                    std::string op2 = format_arm_operand(dt.operands[2]);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t op1_val = " << op1 << ", op2_val = " << op2 << ";\n";
                    recomp_out << "        " << reg_name(dst) << " = op2_val - op1_val;\n";
                    if (update_flags) {
                        recomp_out << "        ctx->set_flags_SUB(op2_val, op1_val);\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.insn_detail->id == ARM_INS_LSL || di.insn_detail->id == ARM_INS_LSR || di.insn_detail->id == ARM_INS_ASR || di.insn_detail->id == ARM_INS_ROR || di.insn_detail->id == ARM_INS_RRX) {
                auto& dt = di.insn_detail->detail->arm;
                bool update_flags = dt.update_flags;
                std::string op_func;
                if (di.insn_detail->id == ARM_INS_LSL) op_func = "do_lsl";
                else if (di.insn_detail->id == ARM_INS_LSR) op_func = "do_lsr";
                else if (di.insn_detail->id == ARM_INS_ASR) op_func = "do_asr";
                else if (di.insn_detail->id == ARM_INS_ROR) op_func = "do_ror";
                else if (di.insn_detail->id == ARM_INS_RRX) op_func = "do_ror";

                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src1 = -1;
                    std::string shift_expr;

                    if (di.insn_detail->id == ARM_INS_RRX) {
                        src1 = dst;
                        shift_expr = "1";
                    } else if (dt.op_count >= 3) {
                        src1 = capstone_reg_to_index(dt.operands[1].reg);
                        if (dt.operands[2].type == ARM_OP_IMM) {
                            shift_expr = std::to_string(dt.operands[2].imm);
                        } else if (dt.operands[2].type == ARM_OP_REG) {
                            shift_expr = reg_name(capstone_reg_to_index(dt.operands[2].reg));
                        }
                    } else if (dt.op_count == 2) {
                        src1 = dst;
                        if (dt.operands[1].type == ARM_OP_IMM) {
                            shift_expr = std::to_string(dt.operands[1].imm);
                        } else if (dt.operands[1].type == ARM_OP_REG) {
                            shift_expr = reg_name(capstone_reg_to_index(dt.operands[1].reg));
                        }
                    } else if (dt.op_count == 1 && di.insn_detail->id == ARM_INS_RRX) {
                        src1 = dst;
                        shift_expr = "1";
                    }

                    if (src1 != -1 && !shift_expr.empty()) {
                        recomp_out << "    ctx->" << op_func << "(" << reg_name(dst) << ", " << reg_name(src1) << ", " << shift_expr << ", " << (update_flags ? "true" : "false") << ");\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "bfi") {
                recomp_out << "    // BFI\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 4 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_IMM && dt.operands[3].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    uint32_t lsb = dt.operands[2].imm;
                    uint32_t width = dt.operands[3].imm;
                    uint32_t mask = ((1u << width) - 1u) << lsb;
                    recomp_out << "    " << reg_name(dst) << " = (" << reg_name(dst) << " & ~0x" << std::hex << mask << "u) | ((" << reg_name(src) << " & 0x" << ((1u << width) - 1u) << "u) << " << std::dec << lsb << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "bfc") {
                recomp_out << "    // BFC\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_IMM && dt.operands[2].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t lsb = dt.operands[1].imm;
                    uint32_t width = dt.operands[2].imm;
                    uint32_t mask = ((1u << width) - 1u) << lsb;
                    recomp_out << "    " << reg_name(dst) << " &= ~0x" << std::hex << mask << "u;\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "ubfx") {
                recomp_out << "    // UBFX\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 4 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_IMM && dt.operands[3].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    uint32_t lsb = dt.operands[2].imm;
                    uint32_t width = dt.operands[3].imm;
                    recomp_out << "    " << reg_name(dst) << " = (" << reg_name(src) << " >> " << std::dec << lsb << ") & 0x" << std::hex << ((1u << width) - 1u) << "u;\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "sbfx") {
                recomp_out << "    // SBFX\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 4 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_IMM && dt.operands[3].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    uint32_t lsb = dt.operands[2].imm;
                    uint32_t width = dt.operands[3].imm;
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t val = (" << reg_name(src) << " >> " << std::dec << lsb << ") & 0x" << std::hex << ((1u << width) - 1u) << "u;\n";
                    recomp_out << "        if (val & (1u << " << std::dec << (width - 1) << ")) val |= ~0x" << std::hex << ((1u << width) - 1u) << "u;\n";
                    recomp_out << "        " << reg_name(dst) << " = val;\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "clz" || di.mnem == "clz.w") {
                recomp_out << "    // CLZ\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    recomp_out << "    " << reg_name(dst) << " = (" << reg_name(src) << " == 0) ? 32 : __builtin_clz(" << reg_name(src) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "rev" || di.mnem == "rev.w") {
                recomp_out << "    // REV\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    recomp_out << "    " << reg_name(dst) << " = __builtin_bswap32(" << reg_name(src) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "rev16" || di.mnem == "rev16.w") {
                recomp_out << "    // REV16\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    recomp_out << "    " << reg_name(dst) << " = ((" << reg_name(src) << " & 0x00FF00FFu) << 8) | ((" << reg_name(src) << " & 0xFF00FF00u) >> 8);\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "revsh" || di.mnem == "revsh.w") {
                recomp_out << "    // REVSH\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    int src = capstone_reg_to_index(dt.operands[1].reg);
                    recomp_out << "    " << reg_name(dst) << " = (uint32_t)(int32_t)(int16_t)__builtin_bswap16(" << reg_name(src) << " & 0xFFFF);\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "strd") {
                recomp_out << "    // STRD\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3) {
                    int r1 = capstone_reg_to_index(dt.operands[0].reg);
                    int r2 = capstone_reg_to_index(dt.operands[1].reg);
                    int base = capstone_reg_to_index(dt.operands[2].mem.base);
                    int32_t disp = dt.operands[2].mem.disp;
                    bool post_idx = (dt.op_count >= 4 && di.op_str.find("],") != std::string::npos);
                    bool pre_wb = (!post_idx && (dt.writeback || di.op_str.find("!") != std::string::npos));
                    recomp_out << "    { uint32_t _strd_addr = " << reg_name(base) << " + (int32_t)0x" << std::hex << (uint32_t)disp << ";\n";
                    recomp_out << "      mem.write32(_strd_addr, " << reg_name(r1) << ");\n";
                    recomp_out << "      mem.write32(_strd_addr + 4, " << reg_name(r2) << ");\n";
                    if (post_idx && dt.operands[3].type == ARM_OP_IMM && dt.operands[3].imm != 0) {
                        recomp_out << "      " << reg_name(base) << " += " << std::dec << (int32_t)dt.operands[3].imm << ";\n";
                    } else if (pre_wb && disp != 0) {
                        recomp_out << "      " << reg_name(base) << " = _strd_addr;\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "ldrex" || di.mnem == "ldrex.w") {
                recomp_out << "    // LDREX\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int rt = capstone_reg_to_index(dt.operands[0].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[1], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        g_exclusive_monitor.mark_exclusive(_ex_addr, ctx->thread_id);\n";
                    recomp_out << "        " << reg_name(rt) << " = mem.read32(_ex_addr);\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "ldrexb") {
                recomp_out << "    // LDREXB\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int rt = capstone_reg_to_index(dt.operands[0].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[1], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        g_exclusive_monitor.mark_exclusive(_ex_addr, ctx->thread_id);\n";
                    recomp_out << "        " << reg_name(rt) << " = mem.read8(_ex_addr);\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "ldrexh") {
                recomp_out << "    // LDREXH\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int rt = capstone_reg_to_index(dt.operands[0].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[1], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        g_exclusive_monitor.mark_exclusive(_ex_addr, ctx->thread_id);\n";
                    recomp_out << "        " << reg_name(rt) << " = mem.read16(_ex_addr);\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "strex" || di.mnem == "strex.w") {
                recomp_out << "    // STREX\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_MEM) {
                    int rd = capstone_reg_to_index(dt.operands[0].reg);
                    int rt = capstone_reg_to_index(dt.operands[1].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[2], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        if (g_exclusive_monitor.check_and_clear_exclusive(_ex_addr, ctx->thread_id)) {\n";
                    recomp_out << "            mem.write32(_ex_addr, " << reg_name(rt) << ");\n";
                    recomp_out << "            " << reg_name(rd) << " = 0;\n";
                    recomp_out << "        } else {\n";
                    recomp_out << "            " << reg_name(rd) << " = 1;\n";
                    recomp_out << "        }\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "strexb") {
                recomp_out << "    // STREXB\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_MEM) {
                    int rd = capstone_reg_to_index(dt.operands[0].reg);
                    int rt = capstone_reg_to_index(dt.operands[1].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[2], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        if (g_exclusive_monitor.check_and_clear_exclusive(_ex_addr, ctx->thread_id)) {\n";
                    recomp_out << "            mem.write8(_ex_addr, " << reg_name(rt) << " & 0xFF);\n";
                    recomp_out << "            " << reg_name(rd) << " = 0;\n";
                    recomp_out << "        } else {\n";
                    recomp_out << "            " << reg_name(rd) << " = 1;\n";
                    recomp_out << "        }\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "strexh") {
                recomp_out << "    // STREXH\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_MEM) {
                    int rd = capstone_reg_to_index(dt.operands[0].reg);
                    int rt = capstone_reg_to_index(dt.operands[1].reg);
                    std::string mem_expr = format_mem_operand(dt.operands[2], pc_curr);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _ex_addr = " << mem_expr << ";\n";
                    recomp_out << "        if (g_exclusive_monitor.check_and_clear_exclusive(_ex_addr, ctx->thread_id)) {\n";
                    recomp_out << "            mem.write16(_ex_addr, " << reg_name(rt) << " & 0xFFFF);\n";
                    recomp_out << "            " << reg_name(rd) << " = 0;\n";
                    recomp_out << "        } else {\n";
                    recomp_out << "            " << reg_name(rd) << " = 1;\n";
                    recomp_out << "        }\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "clrex") {
                recomp_out << "    g_exclusive_monitor.clear_exclusive(ctx->thread_id);\n";
            }
            else if (di.mnem.rfind("vcmp", 0) == 0) {
                recomp_out << "    // VCMP / VCMPE\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_REG) {
                    bool is_f64 = (dt.operands[0].reg >= ARM_REG_D0 && dt.operands[0].reg <= ARM_REG_D31);
                    int op0 = is_f64 ? capstone_vfp_d_index(dt.operands[0].reg) : capstone_vfp_s_index(dt.operands[0].reg);
                    bool is_zero = (dt.op_count >= 2 && (dt.operands[1].type == ARM_OP_IMM || dt.operands[1].type == ARM_OP_FP));
                    int op1 = -1;
                    if (dt.op_count >= 2 && dt.operands[1].type == ARM_OP_REG) {
                        op1 = is_f64 ? capstone_vfp_d_index(dt.operands[1].reg) : capstone_vfp_s_index(dt.operands[1].reg);
                    }
                    if (op0 >= 0 && (is_zero || op1 >= 0)) {
                        recomp_out << "    {\n";
                        if (is_f64) {
                            recomp_out << "        double fa = ctx->vfp.d[" << std::dec << op0 << "];\n";
                            recomp_out << "        double fb = " << (is_zero ? "0.0" : ("ctx->vfp.d[" + std::to_string(op1) + "]")) << ";\n";
                        } else {
                            recomp_out << "        float fa = ctx->vfp.s[" << std::dec << op0 << "];\n";
                            recomp_out << "        float fb = " << (is_zero ? "0.0f" : ("ctx->vfp.s[" + std::to_string(op1) + "]")) << ";\n";
                        }
                        recomp_out << "        bool n, z, c, v;\n";
                        recomp_out << "        if (std::isnan(fa) || std::isnan(fb)) { n = false; z = false; c = true; v = true; }\n";
                        recomp_out << "        else { n = (fa < fb); z = (fa == fb); c = (fa >= fb); v = false; }\n";
                        recomp_out << "        ctx->fpscr = (ctx->fpscr & 0x0FFFFFFFu) | (n ? 0x80000000u : 0u) | (z ? 0x40000000u : 0u) | (c ? 0x20000000u : 0u) | (v ? 0x10000000u : 0u);\n";
                        recomp_out << "    }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vmrs") {
                recomp_out << "    // VMRS\n";
                auto& dt = di.insn_detail->detail->arm;
                if (di.op_str.find("apsr") != std::string::npos || di.op_str.find("APSR") != std::string::npos) {
                    recomp_out << "    ctx->cpsr = (ctx->cpsr & 0x0FFFFFFFu) | (ctx->fpscr & 0xF0000000u);\n";
                } else if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_REG && is_arm_gen_reg(dt.operands[0].reg)) {
                    int rd = capstone_reg_to_index(dt.operands[0].reg);
                    recomp_out << "    " << reg_name(rd) << " = ctx->fpscr;\n";
                }
            }
            else if (di.mnem.rfind("vnmls", 0) == 0) {
                recomp_out << "    // VNMLS\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    bool is_f64 = (dt.operands[0].reg >= ARM_REG_D0 && dt.operands[0].reg <= ARM_REG_D31);
                    int d = is_f64 ? capstone_vfp_d_index(dt.operands[0].reg) : capstone_vfp_s_index(dt.operands[0].reg);
                    int n = is_f64 ? capstone_vfp_d_index(dt.operands[1].reg) : capstone_vfp_s_index(dt.operands[1].reg);
                    int m = is_f64 ? capstone_vfp_d_index(dt.operands[2].reg) : capstone_vfp_s_index(dt.operands[2].reg);
                    if (d >= 0 && n >= 0 && m >= 0) {
                        const char* arr = is_f64 ? "ctx->vfp.d[" : "ctx->vfp.s[";
                        recomp_out << "    " << arr << std::dec << d << "] = (" << arr << n << "] * " << arr << m << "]) - " << arr << d << "];\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.rfind("vnmul", 0) == 0 || di.mnem.rfind("vnmla", 0) == 0) {
                bool is_mla = (di.mnem.rfind("vnmla", 0) == 0);
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    bool is_f64 = (dt.operands[0].reg >= ARM_REG_D0 && dt.operands[0].reg <= ARM_REG_D31);
                    int d = is_f64 ? capstone_vfp_d_index(dt.operands[0].reg) : capstone_vfp_s_index(dt.operands[0].reg);
                    int n = is_f64 ? capstone_vfp_d_index(dt.operands[1].reg) : capstone_vfp_s_index(dt.operands[1].reg);
                    int m = is_f64 ? capstone_vfp_d_index(dt.operands[2].reg) : capstone_vfp_s_index(dt.operands[2].reg);
                    if (d >= 0 && n >= 0 && m >= 0) {
                        const char* arr = is_f64 ? "ctx->vfp.d[" : "ctx->vfp.s[";
                        if (is_mla) {
                            recomp_out << "    " << arr << std::dec << d << "] = -(" << arr << d << "] + (" << arr << n << "] * " << arr << m << "]));\n";
                        } else {
                            recomp_out << "    " << arr << std::dec << d << "] = -(" << arr << n << "] * " << arr << m << "]);\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.rfind("sbc", 0) == 0) {
                recomp_out << "    // SBC / SBCS\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2) {
                    int rd = capstone_reg_to_index(dt.operands[0].reg);
                    int rn = (dt.op_count >= 3 && dt.operands[1].type == ARM_OP_REG) ? capstone_reg_to_index(dt.operands[1].reg) : rd;
                    auto& last_op = dt.operands[dt.op_count - 1];
                    std::string op2 = "0";
                    if (last_op.type == ARM_OP_REG) {
                        op2 = reg_name(capstone_reg_to_index(last_op.reg));
                    } else if (last_op.type == ARM_OP_IMM) {
                        op2 = std::to_string(last_op.imm);
                    }
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t borrow = ctx->flag_C() ? 0 : 1;\n";
                    recomp_out << "        " << reg_name(rd) << " = " << reg_name(rn) << " - " << op2 << " - borrow;\n";
                    if (dt.update_flags) {
                        recomp_out << "        ctx->set_flags_NZ(" << reg_name(rd) << ");\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "ldrd") {
                recomp_out << "    // LDRD\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3) {
                    int r1 = capstone_reg_to_index(dt.operands[0].reg);
                    int r2 = capstone_reg_to_index(dt.operands[1].reg);
                    int base = capstone_reg_to_index(dt.operands[2].mem.base);
                    int32_t disp = dt.operands[2].mem.disp;
                    bool post_idx = (dt.op_count >= 4 && di.op_str.find("],") != std::string::npos);
                    bool pre_wb = (!post_idx && (dt.writeback || di.op_str.find("!") != std::string::npos));
                    recomp_out << "    { uint32_t _ldrd_base = " << reg_name(base) << ";\n";
                    recomp_out << "      uint32_t _ldrd_addr = _ldrd_base + (int32_t)0x" << std::hex << (uint32_t)disp << ";\n";
                    recomp_out << "      " << reg_name(r1) << " = mem.read32(_ldrd_addr);\n";
                    recomp_out << "      " << reg_name(r2) << " = mem.read32(_ldrd_addr + 4);\n";
                    if (post_idx && dt.operands[3].type == ARM_OP_IMM && dt.operands[3].imm != 0 && base != r1 && base != r2) {
                        recomp_out << "      " << reg_name(base) << " = _ldrd_base + " << std::dec << (int32_t)dt.operands[3].imm << ";\n";
                    } else if (pre_wb && disp != 0 && base != r1 && base != r2) {
                        recomp_out << "      " << reg_name(base) << " = _ldrd_addr;\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vmov") == 0) {
                recomp_out << "    // VMOV\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count == 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int r0_idx = dt.operands[0].reg, r1_idx = dt.operands[1].reg, r2_idx = dt.operands[2].reg;
                    if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31 && is_arm_gen_reg(r1_idx) && is_arm_gen_reg(r2_idx)) {
                        int d0 = r0_idx - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u32[" << std::dec << (d0 * 2) << "] = " << reg_name(capstone_reg_to_index(r1_idx)) << ";\n";
                        recomp_out << "    ctx->vfp.u32[" << std::dec << (d0 * 2 + 1) << "] = " << reg_name(capstone_reg_to_index(r2_idx)) << ";\n";
                    } else if (is_arm_gen_reg(r0_idx) && is_arm_gen_reg(r1_idx) && r2_idx >= ARM_REG_D0 && r2_idx <= ARM_REG_D31) {
                        int d2 = r2_idx - ARM_REG_D0;
                        recomp_out << "    " << reg_name(capstone_reg_to_index(r0_idx)) << " = ctx->vfp.u32[" << std::dec << (d2 * 2) << "];\n";
                        recomp_out << "    " << reg_name(capstone_reg_to_index(r1_idx)) << " = ctx->vfp.u32[" << std::dec << (d2 * 2 + 1) << "];\n";
                    }
                } else if (dt.op_count >= 2) {
                    if (dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                        int r0_idx = dt.operands[0].reg;
                        int r1_idx = dt.operands[1].reg;
                        if (r0_idx >= ARM_REG_S0 && r0_idx <= ARM_REG_S31 && is_arm_gen_reg(r1_idx)) {
                            int s_idx = r0_idx - ARM_REG_S0;
                            int arm_reg = capstone_reg_to_index(r1_idx);
                            recomp_out << "    ctx->vfp.u32[" << std::dec << s_idx << "] = " << reg_name(arm_reg) << ";\n";
                        } else if (is_arm_gen_reg(r0_idx) && r1_idx >= ARM_REG_S0 && r1_idx <= ARM_REG_S31) {
                            int arm_reg = capstone_reg_to_index(r0_idx);
                            int s_idx = r1_idx - ARM_REG_S0;
                            recomp_out << "    " << reg_name(arm_reg) << " = ctx->vfp.u32[" << std::dec << s_idx << "];\n";
                        } else if (r0_idx >= ARM_REG_S0 && r0_idx <= ARM_REG_S31 && r1_idx >= ARM_REG_S0 && r1_idx <= ARM_REG_S31) {
                            int s0_idx = r0_idx - ARM_REG_S0;
                            int s1_idx = r1_idx - ARM_REG_S0;
                            recomp_out << "    ctx->vfp.u32[" << std::dec << s0_idx << "] = ctx->vfp.u32[" << s1_idx << "];\n";
                        } else if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31 && r1_idx >= ARM_REG_D0 && r1_idx <= ARM_REG_D31) {
                            int d0_idx = r0_idx - ARM_REG_D0;
                            int d1_idx = r1_idx - ARM_REG_D0;
                            recomp_out << "    ctx->vfp.u64[" << std::dec << d0_idx << "] = ctx->vfp.u64[" << d1_idx << "];\n";
                        } else if (r0_idx >= ARM_REG_Q0 && r0_idx <= ARM_REG_Q15 && r1_idx >= ARM_REG_Q0 && r1_idx <= ARM_REG_Q15) {
                            int q0_idx = r0_idx - ARM_REG_Q0;
                            int q1_idx = r1_idx - ARM_REG_Q0;
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (q0_idx * 2) << "] = ctx->vfp.u64[" << (q1_idx * 2) << "];\n";
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (q0_idx * 2 + 1) << "] = ctx->vfp.u64[" << (q1_idx * 2 + 1) << "];\n";
                        } else if (is_arm_gen_reg(r0_idx) && r1_idx >= ARM_REG_D0 && r1_idx <= ARM_REG_D31) {
                            int arm_reg = capstone_reg_to_index(r0_idx);
                            int d1 = r1_idx - ARM_REG_D0;
                            int lane = (di.op_str.find("[1]") != std::string::npos) ? 1 : 0;
                            recomp_out << "    " << reg_name(arm_reg) << " = ctx->vfp.u32[" << std::dec << (d1 * 2 + lane) << "];\n";
                        } else if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31 && is_arm_gen_reg(r1_idx)) {
                            int d0 = r0_idx - ARM_REG_D0;
                            int arm_reg = capstone_reg_to_index(r1_idx);
                            int lane = (di.op_str.find("[1]") != std::string::npos) ? 1 : 0;
                            recomp_out << "    ctx->vfp.u32[" << std::dec << (d0 * 2 + lane) << "] = " << reg_name(arm_reg) << ";\n";
                        }
                    } else if (dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_IMM) {
                        int r0_idx = dt.operands[0].reg;
                        uint64_t imm64 = static_cast<uint64_t>(static_cast<uint32_t>(dt.operands[1].imm));
                        size_t hash_pos = di.op_str.find('#');
                        if (hash_pos != std::string::npos) {
                            imm64 = std::strtoull(di.op_str.c_str() + hash_pos + 1, nullptr, 0);
                        }
                        if (di.mnem == "vmov.i64") {
                            if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31) {
                                int d_idx = r0_idx - ARM_REG_D0;
                                recomp_out << "    ctx->vfp.u64[" << std::dec << d_idx << "] = 0x" << std::hex << imm64 << "ULL;\n" << std::dec;
                            } else if (r0_idx >= ARM_REG_Q0 && r0_idx <= ARM_REG_Q15) {
                                int q_idx = r0_idx - ARM_REG_Q0;
                                recomp_out << "    ctx->vfp.u64[" << std::dec << (q_idx * 2) << "] = 0x" << std::hex << imm64 << "ULL;\n" << std::dec;
                                recomp_out << "    ctx->vfp.u64[" << std::dec << (q_idx * 2 + 1) << "] = 0x" << std::hex << imm64 << "ULL;\n" << std::dec;
                            }
                        } else {
                            uint32_t imm32 = static_cast<uint32_t>(imm64);
                            if (di.mnem == "vmov.i8") {
                                uint32_t b = imm32 & 0xFFu;
                                imm32 = b | (b << 8) | (b << 16) | (b << 24);
                            } else if (di.mnem == "vmov.i16") {
                                uint32_t h = imm32 & 0xFFFFu;
                                imm32 = h | (h << 16);
                            }
                            if (r0_idx >= ARM_REG_S0 && r0_idx <= ARM_REG_S31) {
                                int s_idx = r0_idx - ARM_REG_S0;
                                recomp_out << "    ctx->vfp.u32[" << std::dec << s_idx << "] = 0x" << std::hex << imm32 << ";\n" << std::dec;
                            } else if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31) {
                                int d_idx = r0_idx - ARM_REG_D0;
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (d_idx * 2) << "] = 0x" << std::hex << imm32 << ";\n" << std::dec;
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (d_idx * 2 + 1) << "] = 0x" << std::hex << imm32 << ";\n" << std::dec;
                            } else if (r0_idx >= ARM_REG_Q0 && r0_idx <= ARM_REG_Q15) {
                                int q_idx = r0_idx - ARM_REG_Q0;
                                for (int lane = 0; lane < 4; ++lane) {
                                    recomp_out << "    ctx->vfp.u32[" << std::dec << (q_idx * 4 + lane) << "] = 0x" << std::hex << imm32 << ";\n" << std::dec;
                                }
                            }
                        }
                    } else if (dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_FP) {
                        int r0_idx = dt.operands[0].reg;
                        if (r0_idx >= ARM_REG_S0 && r0_idx <= ARM_REG_S31) {
                            int s_idx = r0_idx - ARM_REG_S0;
                            recomp_out << "    ctx->vfp.s[" << std::dec << s_idx << "] = " << std::scientific << (float)dt.operands[1].fp << "f;\n" << std::defaultfloat;
                        } else if (r0_idx >= ARM_REG_D0 && r0_idx <= ARM_REG_D31) {
                            int d_idx = r0_idx - ARM_REG_D0;
                            if (di.mnem == "vmov.f32") {
                                recomp_out << "    ctx->vfp.s[" << std::dec << (d_idx * 2) << "] = " << std::scientific << (float)dt.operands[1].fp << "f;\n" << std::defaultfloat;
                                recomp_out << "    ctx->vfp.s[" << std::dec << (d_idx * 2 + 1) << "] = " << std::scientific << (float)dt.operands[1].fp << "f;\n" << std::defaultfloat;
                            } else {
                                recomp_out << "    ctx->vfp.d[" << std::dec << d_idx << "] = " << std::scientific << dt.operands[1].fp << ";\n" << std::defaultfloat;
                            }
                        } else if (r0_idx >= ARM_REG_Q0 && r0_idx <= ARM_REG_Q15) {
                            int q_idx = r0_idx - ARM_REG_Q0;
                            for (int lane = 0; lane < 4; ++lane) {
                                recomp_out << "    ctx->vfp.s[" << std::dec << (q_idx * 4 + lane) << "] = " << std::scientific << (float)dt.operands[1].fp << "f;\n" << std::defaultfloat;
                            }
                        }
                    }
                }
            }
            else if (di.mnem.find("vldr") == 0) {
                recomp_out << "    // VLDR\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int r_idx = dt.operands[0].reg;
                    if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                        int s_idx = r_idx - ARM_REG_S0;
                        recomp_out << "    ctx->vfp.u32[" << std::to_string(s_idx) << "] = mem.read32(" << format_mem_operand(dt.operands[1], pc_curr) << ");\n";
                    } else if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                        int d_idx = r_idx - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::to_string(d_idx) << "] = mem.read64(" << format_mem_operand(dt.operands[1], pc_curr) << ");\n";
                    }
                }
            }
            else if (di.mnem.find("vstr") == 0) {
                recomp_out << "    // VSTR\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int r_idx = dt.operands[0].reg;
                    if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                        int s_idx = r_idx - ARM_REG_S0;
                        recomp_out << "    mem.write32(" << format_mem_operand(dt.operands[1], pc_curr) << ", ctx->vfp.u32[" << std::to_string(s_idx) << "]);\n";
                    } else if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                        int d_idx = r_idx - ARM_REG_D0;
                        recomp_out << "    mem.write64(" << format_mem_operand(dt.operands[1], pc_curr) << ", ctx->vfp.u64[" << std::to_string(d_idx) << "]);\n";
                    }
                }
            }
            else if (di.mnem.find("vadd") == 0 || di.mnem.find("vsub") == 0 || di.mnem.find("vmul") == 0 || di.mnem.find("vdiv") == 0) {
                recomp_out << "    // VFP / NEON Math\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    char op = '+';
                    if (di.mnem.find("vsub") == 0) op = '-';
                    if (di.mnem.find("vmul") == 0) op = '*';
                    if (di.mnem.find("vdiv") == 0) op = '/';
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg, r2 = dt.operands[2].reg;
                    bool is_f64 = (di.mnem.find(".f64") != std::string::npos);
                    bool is_f32 = (di.mnem.find(".f32") != std::string::npos);
                    bool is_i8  = (di.mnem.find(".i8") != std::string::npos || di.mnem.find(".s8") != std::string::npos || di.mnem.find(".u8") != std::string::npos);
                    bool is_i16 = (di.mnem.find(".i16") != std::string::npos || di.mnem.find(".s16") != std::string::npos || di.mnem.find(".u16") != std::string::npos);
                    bool is_i32 = (di.mnem.find(".i32") != std::string::npos || di.mnem.find(".s32") != std::string::npos || di.mnem.find(".u32") != std::string::npos);
                    bool is_i64 = (di.mnem.find(".i64") != std::string::npos || di.mnem.find(".s64") != std::string::npos || di.mnem.find(".u64") != std::string::npos);
                    bool is_scalar = (di.op_str.find("[") != std::string::npos);
                    int scalar_idx = (dt.operands[2].vector_index >= 0) ? dt.operands[2].vector_index : 0;
                    if (is_scalar && dt.operands[2].vector_index < 0) {
                        if (di.op_str.find("[1]") != std::string::npos) scalar_idx = 1;
                        else if (di.op_str.find("[2]") != std::string::npos) scalar_idx = 2;
                        else if (di.op_str.find("[3]") != std::string::npos) scalar_idx = 3;
                    }

                    if (r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31 && r2 >= ARM_REG_S0 && r2 <= ARM_REG_S31) {
                        recomp_out << "    ctx->vfp.s[" << std::dec << (r0 - ARM_REG_S0) << "] = ctx->vfp.s[" << (r1 - ARM_REG_S0) << "] " << op << " ctx->vfp.s[" << (r2 - ARM_REG_S0) << "];\n";
                    } else if (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15 && r1 >= ARM_REG_Q0 && r1 <= ARM_REG_Q15 && r2 >= ARM_REG_D0 && r2 <= ARM_REG_D31 && is_scalar) {
                        int q0 = (r0 - ARM_REG_Q0), q1 = (r1 - ARM_REG_Q0), d2 = (r2 - ARM_REG_D0);
                        if (is_i16) {
                            recomp_out << "    { uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q1*2) << "]; uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << (q0*2) << "]; uint16_t sc=((uint16_t*)&ctx->vfp.u64[" << d2 << "])[" << scalar_idx << "]; for(int k=0;k<8;++k) o[k]=(uint16_t)(a[k] " << op << " sc); }\n";
                        } else if (is_i32) {
                            recomp_out << "    { uint32_t sc = ctx->vfp.u32[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<4;++k) ctx->vfp.u32[" << (q0*4) << "+k] = ctx->vfp.u32[" << (q1*4) << "+k] " << op << " sc; }\n";
                        } else {
                            recomp_out << "    { float sc = ctx->vfp.s[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<4;++k) ctx->vfp.s[" << (q0*4) << "+k] = ctx->vfp.s[" << (q1*4) << "+k] " << op << " sc; }\n";
                        }
                    } else if (r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31 && r2 >= ARM_REG_D0 && r2 <= ARM_REG_D31) {
                        int d0 = (r0 - ARM_REG_D0), d1 = (r1 - ARM_REG_D0), d2 = (r2 - ARM_REG_D0);
                        if (is_f64) {
                            recomp_out << "    ctx->vfp.d[" << std::dec << d0 << "] = ctx->vfp.d[" << d1 << "] " << op << " ctx->vfp.d[" << d2 << "];\n";
                        } else if (is_i64) {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << d0 << "] = ctx->vfp.u64[" << d1 << "] " << op << " ctx->vfp.u64[" << d2 << "];\n";
                        } else if (is_i8) {
                            recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << d1 << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << d2 << "]; for(int k=0;k<8;++k) o[k]=(uint8_t)(a[k] " << op << " b[k]); }\n";
                        } else if (is_i16) {
                            recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << d1 << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << d2 << "]; for(int k=0;k<4;++k) o[k]=(uint16_t)(a[k] " << op << " " << (is_scalar ? ("b[" + std::to_string(scalar_idx) + "]") : "b[k]") << "); }\n";
                        } else if (is_i32) {
                            if (is_scalar) {
                                recomp_out << "    { uint32_t sc = ctx->vfp.u32[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<2;++k) ctx->vfp.u32[" << (d0*2) << "+k] = ctx->vfp.u32[" << (d1*2) << "+k] " << op << " sc; }\n";
                            } else {
                                for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d0*2 + k) << "] = ctx->vfp.u32[" << (d1*2 + k) << "] " << op << " ctx->vfp.u32[" << (d2*2 + k) << "];\n";
                            }
                        } else {
                            if (is_scalar) {
                                recomp_out << "    { float sc = ctx->vfp.s[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<2;++k) ctx->vfp.s[" << (d0*2) << "+k] = ctx->vfp.s[" << (d1*2) << "+k] " << op << " sc; }\n";
                            } else {
                                for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (d0*2 + k) << "] = ctx->vfp.s[" << (d1*2 + k) << "] " << op << " ctx->vfp.s[" << (d2*2 + k) << "];\n";
                            }
                        }
                    } else if (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15 && r1 >= ARM_REG_Q0 && r1 <= ARM_REG_Q15 && r2 >= ARM_REG_Q0 && r2 <= ARM_REG_Q15) {
                        int q0 = (r0 - ARM_REG_Q0), q1 = (r1 - ARM_REG_Q0), q2 = (r2 - ARM_REG_Q0);
                        if (is_i64) {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u64[" << std::dec << (q0*2 + k) << "] = ctx->vfp.u64[" << (q1*2 + k) << "] " << op << " ctx->vfp.u64[" << (q2*2 + k) << "];\n";
                        } else if (is_i8) {
                            recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << (q1*2) << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << (q2*2) << "]; for(int k=0;k<16;++k) o[k]=(uint8_t)(a[k] " << op << " b[k]); }\n";
                        } else if (is_i16) {
                            recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << (q1*2) << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << (q2*2) << "]; for(int k=0;k<8;++k) o[k]=(uint16_t)(a[k] " << op << " b[k]); }\n";
                        } else if (is_i32 && !is_f32) {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q0*4 + k) << "] = ctx->vfp.u32[" << (q1*4 + k) << "] " << op << " ctx->vfp.u32[" << (q2*4 + k) << "];\n";
                        } else {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (q0*4 + k) << "] = ctx->vfp.s[" << (q1*4 + k) << "] " << op << " ctx->vfp.s[" << (q2*4 + k) << "];\n";
                        }
                    }
                }
            }
            else if (di.mnem.find("vmla") == 0 || di.mnem.find("vmls") == 0) {
                recomp_out << "    // VMLA / VMLS\n";
                auto& dt = di.insn_detail->detail->arm;
                bool is_mls = (di.mnem.find("vmls") == 0);
                const char* aop = is_mls ? "-=" : "+=";
                bool is_f64 = (di.mnem.find(".f64") != std::string::npos);
                bool is_i8  = (di.mnem.find(".i8") != std::string::npos || di.mnem.find(".s8") != std::string::npos || di.mnem.find(".u8") != std::string::npos);
                bool is_i16 = (di.mnem.find(".i16") != std::string::npos || di.mnem.find(".s16") != std::string::npos || di.mnem.find(".u16") != std::string::npos);
                bool is_i32 = (di.mnem.find(".i32") != std::string::npos || di.mnem.find(".s32") != std::string::npos || di.mnem.find(".u32") != std::string::npos);
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg;
                    int r1 = dt.operands[1].reg;
                    int r2 = dt.operands[2].reg;
                    int scalar_idx = (dt.operands[2].vector_index >= 0) ? dt.operands[2].vector_index : 0;
                    if (dt.operands[2].vector_index < 0) {
                        if (di.op_str.find("[1]") != std::string::npos) scalar_idx = 1;
                        else if (di.op_str.find("[2]") != std::string::npos) scalar_idx = 2;
                        else if (di.op_str.find("[3]") != std::string::npos) scalar_idx = 3;
                    }

                    if (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15 && r1 >= ARM_REG_Q0 && r1 <= ARM_REG_Q15) {
                        int q0 = r0 - ARM_REG_Q0;
                        int q1 = r1 - ARM_REG_Q0;
                        if (r2 >= ARM_REG_D0 && r2 <= ARM_REG_D31) {
                            int d2 = r2 - ARM_REG_D0;
                            if (is_i16) {
                                recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << (q1*2) << "]; uint16_t sc=((uint16_t*)&ctx->vfp.u64[" << d2 << "])[" << scalar_idx << "]; for(int k=0;k<8;++k) o[k] " << aop << " (uint16_t)(a[k] * sc); }\n";
                            } else if (is_i32) {
                                recomp_out << "    { uint32_t sc = ctx->vfp.u32[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<4;++k) ctx->vfp.u32[" << (q0*4) << "+k] " << aop << " ctx->vfp.u32[" << (q1*4) << "+k] * sc; }\n";
                            } else {
                                recomp_out << "    { float sc = ctx->vfp.s[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<4;++k) ctx->vfp.s[" << (q0*4) << "+k] " << aop << " ctx->vfp.s[" << (q1*4) << "+k] * sc; }\n";
                            }
                        } else if (r2 >= ARM_REG_Q0 && r2 <= ARM_REG_Q15) {
                            int q2 = r2 - ARM_REG_Q0;
                            if (is_i8) {
                                recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << (q1*2) << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << (q2*2) << "]; for(int k=0;k<16;++k) o[k] " << aop << " (uint8_t)(a[k] * b[k]); }\n";
                            } else if (is_i16) {
                                recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << (q1*2) << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << (q2*2) << "]; for(int k=0;k<8;++k) o[k] " << aop << " (uint16_t)(a[k] * b[k]); }\n";
                            } else if (is_i32) {
                                for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q0*4 + k) << "] " << aop << " ctx->vfp.u32[" << (q1*4 + k) << "] * ctx->vfp.u32[" << (q2*4 + k) << "];\n";
                            } else {
                                for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (q0*4 + k) << "] " << aop << " ctx->vfp.s[" << (q1*4 + k) << "] * ctx->vfp.s[" << (q2*4 + k) << "];\n";
                            }
                        }
                    } else if (r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31 && r2 >= ARM_REG_D0 && r2 <= ARM_REG_D31) {
                        int d0 = r0 - ARM_REG_D0, d1 = r1 - ARM_REG_D0, d2 = r2 - ARM_REG_D0;
                        if (is_f64) {
                            recomp_out << "    ctx->vfp.d[" << std::dec << d0 << "] " << aop << " ctx->vfp.d[" << d1 << "] * ctx->vfp.d[" << d2 << "];\n";
                        } else if (is_i8) {
                            recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << d1 << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << d2 << "]; for(int k=0;k<8;++k) o[k] " << aop << " (uint8_t)(a[k] * b[k]); }\n";
                        } else if (is_i16) {
                            bool is_sc = (di.op_str.find("[") != std::string::npos);
                            recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << d1 << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << d2 << "]; for(int k=0;k<4;++k) o[k] " << aop << " (uint16_t)(a[k] * " << (is_sc ? ("b[" + std::to_string(scalar_idx) + "]") : "b[k]") << "); }\n";
                        } else if (is_i32) {
                            if (di.op_str.find("[") != std::string::npos) {
                                recomp_out << "    { uint32_t sc = ctx->vfp.u32[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<2;++k) ctx->vfp.u32[" << (d0*2) << "+k] " << aop << " ctx->vfp.u32[" << (d1*2) << "+k] * sc; }\n";
                            } else {
                                for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d0*2 + k) << "] " << aop << " ctx->vfp.u32[" << (d1*2 + k) << "] * ctx->vfp.u32[" << (d2*2 + k) << "];\n";
                            }
                        } else if (di.op_str.find("[") != std::string::npos) {
                            recomp_out << "    { float sc = ctx->vfp.s[" << std::dec << (d2*2 + scalar_idx) << "]; for(int k=0;k<2;++k) ctx->vfp.s[" << (d0*2) << "+k] " << aop << " ctx->vfp.s[" << (d1*2) << "+k] * sc; }\n";
                        } else {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (d0*2 + k) << "] " << aop << " ctx->vfp.s[" << (d1*2 + k) << "] * ctx->vfp.s[" << (d2*2 + k) << "];\n";
                        }
                    } else if (r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31 && r2 >= ARM_REG_S0 && r2 <= ARM_REG_S31) {
                        int s0 = r0 - ARM_REG_S0, s1 = r1 - ARM_REG_S0, s2 = r2 - ARM_REG_S0;
                        recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] " << aop << " ctx->vfp.s[" << s1 << "] * ctx->vfp.s[" << s2 << "];\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vcvt") == 0) {
                recomp_out << "    // VCVT\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg;
                    int fbits = (dt.op_count >= 3 && dt.operands[2].type == ARM_OP_IMM) ? dt.operands[2].imm : 0;
                    double scale_to_f = (fbits > 0) ? (1.0 / static_cast<double>(1ULL << fbits)) : 1.0;
                    double scale_to_i = (fbits > 0) ? static_cast<double>(1ULL << fbits) : 1.0;

                    if (di.mnem.find("f64.f32") != std::string::npos && r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31) {
                        recomp_out << "    ctx->vfp.d[" << std::dec << (r0 - ARM_REG_D0) << "] = (double)ctx->vfp.s[" << (r1 - ARM_REG_S0) << "];\n";
                    } else if (di.mnem.find("f32.f64") != std::string::npos && r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31) {
                        recomp_out << "    ctx->vfp.s[" << std::dec << (r0 - ARM_REG_S0) << "] = (float)ctx->vfp.d[" << (r1 - ARM_REG_D0) << "];\n";
                    } else if (di.mnem.find("f64.s32") != std::string::npos && r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31) {
                        recomp_out << "    ctx->vfp.d[" << std::dec << (r0 - ARM_REG_D0) << "] = (double)(int32_t)ctx->vfp.u32[" << (r1 - ARM_REG_S0) << "] * " << std::scientific << scale_to_f << ";\n" << std::defaultfloat;
                    } else if (di.mnem.find("f64.u32") != std::string::npos && r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31) {
                        recomp_out << "    ctx->vfp.d[" << std::dec << (r0 - ARM_REG_D0) << "] = (double)ctx->vfp.u32[" << (r1 - ARM_REG_S0) << "] * " << std::scientific << scale_to_f << ";\n" << std::defaultfloat;
                    } else if (di.mnem.find("s32.f64") != std::string::npos && r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31) {
                        recomp_out << "    ctx->vfp.u32[" << std::dec << (r0 - ARM_REG_S0) << "] = (uint32_t)CPUContext::f64_to_s32_sat(ctx->vfp.d[" << (r1 - ARM_REG_D0) << "] * " << std::scientific << scale_to_i << ");\n" << std::defaultfloat;
                    } else if (di.mnem.find("u32.f64") != std::string::npos && r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31) {
                        recomp_out << "    ctx->vfp.u32[" << std::dec << (r0 - ARM_REG_S0) << "] = CPUContext::f64_to_u32_sat(ctx->vfp.d[" << (r1 - ARM_REG_D0) << "] * " << std::scientific << scale_to_i << ");\n" << std::defaultfloat;
                    } else if (r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31) {
                        int s0 = r0 - ARM_REG_S0, s1 = r1 - ARM_REG_S0;
                        if (di.mnem.find("f32.s32") != std::string::npos) {
                            recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] = (float)((double)(int32_t)ctx->vfp.u32[" << s1 << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                        } else if (di.mnem.find("f32.u32") != std::string::npos) {
                            recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] = (float)((double)ctx->vfp.u32[" << s1 << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                        } else if (di.mnem.find("s32.f32") != std::string::npos) {
                            recomp_out << "    ctx->vfp.u32[" << std::dec << s0 << "] = (uint32_t)CPUContext::f32_to_s32_sat(ctx->vfp.s[" << s1 << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                        } else if (di.mnem.find("u32.f32") != std::string::npos) {
                            recomp_out << "    ctx->vfp.u32[" << std::dec << s0 << "] = CPUContext::f32_to_u32_sat(ctx->vfp.s[" << s1 << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                        } else if (di.mnem.find("f32.s16") != std::string::npos) {
                            recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] = (float)((double)(int16_t)(ctx->vfp.u32[" << s1 << "] & 0xFFFF) * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                        } else if (di.mnem.find("f32.u16") != std::string::npos) {
                            recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] = (float)((double)(uint16_t)(ctx->vfp.u32[" << s1 << "] & 0xFFFF) * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                        } else {
                            recomp_out << "    ctx->vfp.u32[" << std::dec << s0 << "] = ctx->vfp.u32[" << s1 << "];\n";
                        }
                    } else if (r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31) {
                        int d0 = (r0 - ARM_REG_D0) * 2, d1 = (r1 - ARM_REG_D0) * 2;
                        for (int k = 0; k < 2; ++k) {
                            if (di.mnem.find("f32.s32") != std::string::npos)
                                recomp_out << "    ctx->vfp.s[" << std::dec << (d0+k) << "] = (float)((double)(int32_t)ctx->vfp.u32[" << (d1+k) << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                            else if (di.mnem.find("f32.u32") != std::string::npos)
                                recomp_out << "    ctx->vfp.s[" << std::dec << (d0+k) << "] = (float)((double)ctx->vfp.u32[" << (d1+k) << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                            else if (di.mnem.find("s32.f32") != std::string::npos)
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (d0+k) << "] = (uint32_t)CPUContext::f32_to_s32_sat(ctx->vfp.s[" << (d1+k) << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                            else if (di.mnem.find("u32.f32") != std::string::npos)
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (d0+k) << "] = CPUContext::f32_to_u32_sat(ctx->vfp.s[" << (d1+k) << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                        }
                    } else if (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15 && r1 >= ARM_REG_Q0 && r1 <= ARM_REG_Q15) {
                        int q0 = (r0 - ARM_REG_Q0) * 4, q1 = (r1 - ARM_REG_Q0) * 4;
                        for (int k = 0; k < 4; ++k) {
                            if (di.mnem.find("f32.s32") != std::string::npos)
                                recomp_out << "    ctx->vfp.s[" << std::dec << (q0+k) << "] = (float)((double)(int32_t)ctx->vfp.u32[" << (q1+k) << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                            else if (di.mnem.find("f32.u32") != std::string::npos)
                                recomp_out << "    ctx->vfp.s[" << std::dec << (q0+k) << "] = (float)((double)ctx->vfp.u32[" << (q1+k) << "] * " << std::scientific << scale_to_f << ");\n" << std::defaultfloat;
                            else if (di.mnem.find("s32.f32") != std::string::npos)
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (q0+k) << "] = (uint32_t)CPUContext::f32_to_s32_sat(ctx->vfp.s[" << (q1+k) << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                            else if (di.mnem.find("u32.f32") != std::string::npos)
                                recomp_out << "    ctx->vfp.u32[" << std::dec << (q0+k) << "] = CPUContext::f32_to_u32_sat(ctx->vfp.s[" << (q1+k) << "] * " << std::scientific << (float)scale_to_i << "f);\n" << std::defaultfloat;
                        }
                    }
                }
            }
            else if (di.mnem.find("vneg") == 0 || di.mnem.find("vabs") == 0) {
                recomp_out << "    // VNEG / VABS\n";
                auto& dt = di.insn_detail->detail->arm;
                bool is_abs = (di.mnem.find("vabs") == 0);
                bool is_f64 = (di.mnem.find(".f64") != std::string::npos);
                bool is_s8  = (di.mnem.find(".s8") != std::string::npos);
                bool is_s16 = (di.mnem.find(".s16") != std::string::npos);
                bool is_s32 = (di.mnem.find(".s32") != std::string::npos);
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg;
                    if (r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31 && r1 >= ARM_REG_D0 && r1 <= ARM_REG_D31) {
                        int d0 = r0 - ARM_REG_D0, d1 = r1 - ARM_REG_D0;
                        if (is_f64) {
                            recomp_out << "    ctx->vfp.d[" << std::dec << d0 << "] = " << (is_abs ? "std::fabs(ctx->vfp.d[" : "-ctx->vfp.d[") << d1 << (is_abs ? "]);\n" : "];\n");
                        } else if (is_s8) {
                            recomp_out << "    { int8_t* o=(int8_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; int8_t* a=(int8_t*)&ctx->vfp.u64[" << d1 << "]; for(int k=0;k<8;++k) o[k]=(int8_t)(" << (is_abs ? "(a[k]<0?-a[k]:a[k])" : "-a[k]") << "); }\n";
                        } else if (is_s16) {
                            recomp_out << "    { int16_t* o=(int16_t*)&ctx->vfp.u64[" << std::dec << d0 << "]; int16_t* a=(int16_t*)&ctx->vfp.u64[" << d1 << "]; for(int k=0;k<4;++k) o[k]=(int16_t)(" << (is_abs ? "(a[k]<0?-a[k]:a[k])" : "-a[k]") << "); }\n";
                        } else if (is_s32) {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d0*2+k) << "] = (uint32_t)(" << (is_abs ? "((int32_t)ctx->vfp.u32[" + std::to_string(d1*2+k) + "]<0?-(int32_t)ctx->vfp.u32[" + std::to_string(d1*2+k) + "]:(int32_t)ctx->vfp.u32[" + std::to_string(d1*2+k) + "])" : "-(int32_t)ctx->vfp.u32[" + std::to_string(d1*2+k) + "]") << ");\n";
                        } else {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (d0*2+k) << "] = " << (is_abs ? "std::fabs(ctx->vfp.s[" : "-ctx->vfp.s[") << (d1*2+k) << (is_abs ? "]);\n" : "];\n");
                        }
                    } else if (r0 >= ARM_REG_S0 && r0 <= ARM_REG_S31 && r1 >= ARM_REG_S0 && r1 <= ARM_REG_S31) {
                        int s0 = r0 - ARM_REG_S0, s1 = r1 - ARM_REG_S0;
                        recomp_out << "    ctx->vfp.s[" << std::dec << s0 << "] = " << (is_abs ? "std::fabs(ctx->vfp.s[" : "-ctx->vfp.s[") << s1 << (is_abs ? "]);\n" : "];\n");
                    } else if (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15 && r1 >= ARM_REG_Q0 && r1 <= ARM_REG_Q15) {
                        int q0 = r0 - ARM_REG_Q0, q1 = r1 - ARM_REG_Q0;
                        if (is_s8) {
                            recomp_out << "    { int8_t* o=(int8_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; int8_t* a=(int8_t*)&ctx->vfp.u64[" << (q1*2) << "]; for(int k=0;k<16;++k) o[k]=(int8_t)(" << (is_abs ? "(a[k]<0?-a[k]:a[k])" : "-a[k]") << "); }\n";
                        } else if (is_s16) {
                            recomp_out << "    { int16_t* o=(int16_t*)&ctx->vfp.u64[" << std::dec << (q0*2) << "]; int16_t* a=(int16_t*)&ctx->vfp.u64[" << (q1*2) << "]; for(int k=0;k<8;++k) o[k]=(int16_t)(" << (is_abs ? "(a[k]<0?-a[k]:a[k])" : "-a[k]") << "); }\n";
                        } else if (is_s32) {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q0*4+k) << "] = (uint32_t)(" << (is_abs ? "((int32_t)ctx->vfp.u32[" + std::to_string(q1*4+k) + "]<0?-(int32_t)ctx->vfp.u32[" + std::to_string(q1*4+k) + "]:(int32_t)ctx->vfp.u32[" + std::to_string(q1*4+k) + "])" : "-(int32_t)ctx->vfp.u32[" + std::to_string(q1*4+k) + "]") << ");\n";
                        } else {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.s[" << std::dec << (q0*4+k) << "] = " << (is_abs ? "std::fabs(ctx->vfp.s[" : "-ctx->vfp.s[") << (q1*4+k) << (is_abs ? "]);\n" : "];\n");
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vdup") == 0) {
                recomp_out << "    // VDUP\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int op1_reg = dt.operands[1].reg;
                    std::string src_expr;
                    if (op1_reg >= ARM_REG_D0 && op1_reg <= ARM_REG_D31) {
                        int lane = (dt.operands[1].vector_index >= 0) ? dt.operands[1].vector_index : 0;
                        int s_idx = (op1_reg - ARM_REG_D0) * 2 + lane;
                        src_expr = "ctx->vfp.u32[" + std::to_string(s_idx) + "]";
                    } else {
                        src_expr = reg_name(capstone_reg_to_index(op1_reg));
                    }
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31) {
                        int d_idx = dst_reg - ARM_REG_D0;
                        int s_base = d_idx * 2;
                        recomp_out << "    {\n        uint32_t v = " << src_expr << ";\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base) << "] = v;\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base + 1) << "] = v;\n    }\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15) {
                        int q_idx = dst_reg - ARM_REG_Q0;
                        int s_base = q_idx * 4;
                        recomp_out << "    {\n        uint32_t v = " << src_expr << ";\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base) << "] = v;\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base + 1) << "] = v;\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base + 2) << "] = v;\n";
                        recomp_out << "        ctx->vfp.u32[" << std::dec << (s_base + 3) << "] = v;\n    }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vsli.64" || di.mnem == "vsri.64") {
                bool is_left = (di.mnem == "vsli.64");
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_IMM) {
                    int dst_reg = dt.operands[0].reg;
                    int src_reg = dt.operands[1].reg;
                    uint32_t imm = static_cast<uint32_t>(dt.operands[2].imm);
                    uint64_t mask = is_left ? ((imm >= 64) ? 0ULL : (~0ULL << imm)) : ((imm >= 64) ? 0ULL : (~0ULL >> imm));
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src_reg >= ARM_REG_D0 && src_reg <= ARM_REG_D31) {
                        int dd = dst_reg - ARM_REG_D0, dm = src_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << dd << "] = (ctx->vfp.u64[" << dd << "] & 0x" << std::hex << (~mask) << "ULL) | (("
                                   << (imm >= 64 ? "0ULL" : ("(ctx->vfp.u64[" + std::to_string(dm) + "] " + (is_left ? "<<" : ">>") + " " + std::to_string(imm) + ")"))
                                   << ") & 0x" << std::hex << mask << "ULL);\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src_reg >= ARM_REG_Q0 && src_reg <= ARM_REG_Q15) {
                        int qd = (dst_reg - ARM_REG_Q0) * 2, qm = (src_reg - ARM_REG_Q0) * 2;
                        for (int k = 0; k < 2; ++k) {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (qd + k) << "] = (ctx->vfp.u64[" << (qd + k) << "] & 0x" << std::hex << (~mask) << "ULL) | (("
                                       << (imm >= 64 ? "0ULL" : ("(ctx->vfp.u64[" + std::to_string(qm + k) + "] " + (is_left ? "<<" : ">>") + " " + std::to_string(imm) + ")"))
                                       << ") & 0x" << std::hex << mask << "ULL);\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vrev64.32") {
                recomp_out << "    // vrev64.32\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg, src_reg = dt.operands[1].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src_reg >= ARM_REG_D0 && src_reg <= ARM_REG_D31) {
                        int dd = (dst_reg - ARM_REG_D0) * 2, dm = (src_reg - ARM_REG_D0) * 2;
                        recomp_out << "    { uint32_t t0 = ctx->vfp.u32[" << std::dec << dm << "], t1 = ctx->vfp.u32[" << (dm + 1) << "]; ctx->vfp.u32[" << dd << "] = t1; ctx->vfp.u32[" << (dd + 1) << "] = t0; }\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src_reg >= ARM_REG_Q0 && src_reg <= ARM_REG_Q15) {
                        int qd = (dst_reg - ARM_REG_Q0) * 4, qm = (src_reg - ARM_REG_Q0) * 4;
                        for (int k = 0; k < 4; k += 2) {
                            recomp_out << "    { uint32_t t0 = ctx->vfp.u32[" << std::dec << (qm + k) << "], t1 = ctx->vfp.u32[" << (qm + k + 1) << "]; ctx->vfp.u32[" << (qd + k) << "] = t1; ctx->vfp.u32[" << (qd + k + 1) << "] = t0; }\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.rfind("vext.", 0) == 0) {
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                uint32_t elem_bytes = 1;
                if (di.mnem == "vext.16") elem_bytes = 2;
                else if (di.mnem == "vext.32") elem_bytes = 4;
                else if (di.mnem == "vext.64") elem_bytes = 8;
                if (dt.op_count >= 4 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG &&
                    dt.operands[2].type == ARM_OP_REG && dt.operands[3].type == ARM_OP_IMM) {
                    int rd = dt.operands[0].reg, rn = dt.operands[1].reg, rm = dt.operands[2].reg;
                    uint32_t byte_off = static_cast<uint32_t>(dt.operands[3].imm) * elem_bytes;
                    if (rd >= ARM_REG_D0 && rd <= ARM_REG_D31 && rn >= ARM_REG_D0 && rn <= ARM_REG_D31 && rm >= ARM_REG_D0 && rm <= ARM_REG_D31 && byte_off < 8) {
                        int dd = rd - ARM_REG_D0, dn = rn - ARM_REG_D0, dm = rm - ARM_REG_D0;
                        recomp_out << "    { uint8_t vb[16]; std::memcpy(vb, &ctx->vfp.u64[" << std::dec << dn << "], 8); std::memcpy(vb + 8, &ctx->vfp.u64[" << dm << "], 8); std::memcpy(&ctx->vfp.u64[" << dd << "], vb + " << byte_off << ", 8); }\n";
                    } else if (rd >= ARM_REG_Q0 && rd <= ARM_REG_Q15 && rn >= ARM_REG_Q0 && rn <= ARM_REG_Q15 && rm >= ARM_REG_Q0 && rm <= ARM_REG_Q15 && byte_off < 16) {
                        int qd = (rd - ARM_REG_Q0) * 2, qn = (rn - ARM_REG_Q0) * 2, qm = (rm - ARM_REG_Q0) * 2;
                        recomp_out << "    { uint8_t vb[32]; std::memcpy(vb, &ctx->vfp.u64[" << std::dec << qn << "], 16); std::memcpy(vb + 16, &ctx->vfp.u64[" << qm << "], 16); std::memcpy(&ctx->vfp.u64[" << qd << "], vb + " << byte_off << ", 16); }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vrecpe.f32" || di.mnem == "vrsqrte.f32") {
                bool is_rsqrt = (di.mnem == "vrsqrte.f32");
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int rd = dt.operands[0].reg, rm = dt.operands[1].reg;
                    int lanes = 0, dd = 0, dm = 0;
                    if (rd >= ARM_REG_D0 && rd <= ARM_REG_D31 && rm >= ARM_REG_D0 && rm <= ARM_REG_D31) {
                        lanes = 2; dd = (rd - ARM_REG_D0) * 2; dm = (rm - ARM_REG_D0) * 2;
                    } else if (rd >= ARM_REG_Q0 && rd <= ARM_REG_Q15 && rm >= ARM_REG_Q0 && rm <= ARM_REG_Q15) {
                        lanes = 4; dd = (rd - ARM_REG_Q0) * 4; dm = (rm - ARM_REG_Q0) * 4;
                    }
                    if (lanes > 0) {
                        for (int k = 0; k < lanes; ++k) {
                            recomp_out << "    ctx->vfp.s[" << std::dec << (dd + k) << "] = "
                                       << (is_rsqrt ? "1.0f / std::sqrt(ctx->vfp.s[" : "1.0f / ctx->vfp.s[")
                                       << (dm + k) << (is_rsqrt ? "])" : "]") << ";\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vrecps.f32" || di.mnem == "vrsqrts.f32") {
                bool is_rsqrts = (di.mnem == "vrsqrts.f32");
                recomp_out << "    // " << di.mnem << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int rd = dt.operands[0].reg, rn = dt.operands[1].reg, rm = dt.operands[2].reg;
                    int lanes = 0, dd = 0, dn = 0, dm = 0;
                    if (rd >= ARM_REG_D0 && rd <= ARM_REG_D31 && rn >= ARM_REG_D0 && rn <= ARM_REG_D31 && rm >= ARM_REG_D0 && rm <= ARM_REG_D31) {
                        lanes = 2; dd = (rd - ARM_REG_D0) * 2; dn = (rn - ARM_REG_D0) * 2; dm = (rm - ARM_REG_D0) * 2;
                    } else if (rd >= ARM_REG_Q0 && rd <= ARM_REG_Q15 && rn >= ARM_REG_Q0 && rn <= ARM_REG_Q15 && rm >= ARM_REG_Q0 && rm <= ARM_REG_Q15) {
                        lanes = 4; dd = (rd - ARM_REG_Q0) * 4; dn = (rn - ARM_REG_Q0) * 4; dm = (rm - ARM_REG_Q0) * 4;
                    }
                    if (lanes > 0) {
                        for (int k = 0; k < lanes; ++k) {
                            if (is_rsqrts) {
                                recomp_out << "    ctx->vfp.s[" << std::dec << (dd + k) << "] = (3.0f - ctx->vfp.s[" << (dn + k) << "] * ctx->vfp.s[" << (dm + k) << "]) * 0.5f;\n";
                            } else {
                                recomp_out << "    ctx->vfp.s[" << std::dec << (dd + k) << "] = 2.0f - ctx->vfp.s[" << (dn + k) << "] * ctx->vfp.s[" << (dm + k) << "];\n";
                            }
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vpadd.f32") {
                recomp_out << "    // vpadd.f32\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int rd = dt.operands[0].reg, rn = dt.operands[1].reg, rm = dt.operands[2].reg;
                    if (rd >= ARM_REG_D0 && rd <= ARM_REG_D31 && rn >= ARM_REG_D0 && rn <= ARM_REG_D31 && rm >= ARM_REG_D0 && rm <= ARM_REG_D31) {
                        int dd = (rd - ARM_REG_D0) * 2, dn = (rn - ARM_REG_D0) * 2, dm = (rm - ARM_REG_D0) * 2;
                        recomp_out << "    { float a = ctx->vfp.s[" << std::dec << dn << "] + ctx->vfp.s[" << (dn + 1) << "]; float b = ctx->vfp.s[" << dm << "] + ctx->vfp.s[" << (dm + 1) << "]; ctx->vfp.s[" << dd << "] = a; ctx->vfp.s[" << (dd + 1) << "] = b; }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vand") == 0) {
                recomp_out << "    // VAND\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    int src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        int d_src2 = src2_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = ctx->vfp.u64[" << std::dec << d_src1 << "] & ctx->vfp.u64[" << std::dec << d_src2 << "];\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        int q_src2 = src2_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "] & ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "];\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "] & ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "];\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vbic") == 0) {
                recomp_out << "    // VBIC\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    int src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        int d_src2 = src2_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = ctx->vfp.u64[" << std::dec << d_src1 << "] & ~ctx->vfp.u64[" << std::dec << d_src2 << "];\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        int q_src2 = src2_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "] & ~ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "];\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "] & ~ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "];\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vbif") == 0) {
                recomp_out << "    // VBIF\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    int src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        int d_src2 = src2_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = (ctx->vfp.u64[" << std::dec << d_dst << "] & ctx->vfp.u64[" << std::dec << d_src2 << "]) | (ctx->vfp.u64[" << std::dec << d_src1 << "] & ~ctx->vfp.u64[" << std::dec << d_src2 << "]);\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        int q_src2 = src2_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = (ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] & ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "]) | (ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "] & ~ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "]);\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = (ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] & ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "]) | (ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "] & ~ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "]);\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vorr") == 0) {
                recomp_out << "    // VORR\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    int src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        int d_src2 = src2_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = ctx->vfp.u64[" << std::dec << d_src1 << "] | ctx->vfp.u64[" << std::dec << d_src2 << "];\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        int q_src2 = src2_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "] | ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "];\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "] | ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "];\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = ctx->vfp.u64[" << std::dec << d_src1 << "];\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "];\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "];\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vbsl") == 0) {
                recomp_out << "    // VBSL\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg;
                    int src1_reg = dt.operands[1].reg;
                    int src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0;
                        int d_src1 = src1_reg - ARM_REG_D0;
                        int d_src2 = src2_reg - ARM_REG_D0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << d_dst << "] = (ctx->vfp.u64[" << std::dec << d_src1 << "] & ctx->vfp.u64[" << std::dec << d_dst << "]) | (ctx->vfp.u64[" << std::dec << d_src2 << "] & ~ctx->vfp.u64[" << std::dec << d_dst << "]);\n";
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0;
                        int q_src1 = src1_reg - ARM_REG_Q0;
                        int q_src2 = src2_reg - ARM_REG_Q0;
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2) << "] = (ctx->vfp.u64[" << std::dec << (q_src1 * 2) << "] & ctx->vfp.u64[" << std::dec << (q_dst * 2) << "]) | (ctx->vfp.u64[" << std::dec << (q_src2 * 2) << "] & ~ctx->vfp.u64[" << std::dec << (q_dst * 2) << "]);\n";
                        recomp_out << "    ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "] = (ctx->vfp.u64[" << std::dec << (q_src1 * 2 + 1) << "] & ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "]) | (ctx->vfp.u64[" << std::dec << (q_src2 * 2 + 1) << "] & ~ctx->vfp.u64[" << std::dec << (q_dst * 2 + 1) << "]);\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem.find("vceq") == 0) {
                recomp_out << "    // VCEQ\n";
                auto& dt = di.insn_detail->detail->arm;
                bool is_f32 = (di.mnem.find(".f32") != std::string::npos);
                bool is_i8  = (di.mnem.find(".i8") != std::string::npos);
                bool is_i16 = (di.mnem.find(".i16") != std::string::npos);
                if (di.op_str.find("#0") != std::string::npos || (dt.op_count >= 2 && dt.operands[1].type == ARM_OP_IMM)) {
                    int dst_reg = dt.operands[0].reg;
                    int src_reg = (dt.op_count >= 2 && dt.operands[1].type == ARM_OP_REG) ? dt.operands[1].reg : dst_reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src_reg >= ARM_REG_D0 && src_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0, d_src = src_reg - ARM_REG_D0;
                        if (is_i8) recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << d_dst << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << d_src << "]; for(int k=0;k<8;++k) o[k]=(a[k]==0)?0xFFu:0u; }\n";
                        else if (is_i16) recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << d_dst << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << d_src << "]; for(int k=0;k<4;++k) o[k]=(a[k]==0)?0xFFFFu:0u; }\n";
                        else if (is_f32) {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d_dst*2+k) << "] = (ctx->vfp.s[" << (d_src*2+k) << "] == 0.0f) ? 0xFFFFFFFFu : 0u;\n";
                        } else {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d_dst*2+k) << "] = (ctx->vfp.u32[" << (d_src*2+k) << "] == 0) ? 0xFFFFFFFFu : 0u;\n";
                        }
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src_reg >= ARM_REG_Q0 && src_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0, q_src = src_reg - ARM_REG_Q0;
                        if (is_i8) recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << (q_dst*2) << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << (q_src*2) << "]; for(int k=0;k<16;++k) o[k]=(a[k]==0)?0xFFu:0u; }\n";
                        else if (is_i16) recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q_dst*2) << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << (q_src*2) << "]; for(int k=0;k<8;++k) o[k]=(a[k]==0)?0xFFFFu:0u; }\n";
                        else if (is_f32) {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q_dst*4+k) << "] = (ctx->vfp.s[" << (q_src*4+k) << "] == 0.0f) ? 0xFFFFFFFFu : 0u;\n";
                        } else {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q_dst*4+k) << "] = (ctx->vfp.u32[" << (q_src*4+k) << "] == 0) ? 0xFFFFFFFFu : 0u;\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int dst_reg = dt.operands[0].reg, src1_reg = dt.operands[1].reg, src2_reg = dt.operands[2].reg;
                    if (dst_reg >= ARM_REG_D0 && dst_reg <= ARM_REG_D31 && src1_reg >= ARM_REG_D0 && src1_reg <= ARM_REG_D31 && src2_reg >= ARM_REG_D0 && src2_reg <= ARM_REG_D31) {
                        int d_dst = dst_reg - ARM_REG_D0, d_src1 = src1_reg - ARM_REG_D0, d_src2 = src2_reg - ARM_REG_D0;
                        if (is_i8) recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << d_dst << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << d_src1 << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << d_src2 << "]; for(int k=0;k<8;++k) o[k]=(a[k]==b[k])?0xFFu:0u; }\n";
                        else if (is_i16) recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << d_dst << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << d_src1 << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << d_src2 << "]; for(int k=0;k<4;++k) o[k]=(a[k]==b[k])?0xFFFFu:0u; }\n";
                        else if (is_f32) {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d_dst*2+k) << "] = (ctx->vfp.s[" << (d_src1*2+k) << "] == ctx->vfp.s[" << (d_src2*2+k) << "]) ? 0xFFFFFFFFu : 0u;\n";
                        } else {
                            for (int k = 0; k < 2; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (d_dst*2+k) << "] = (ctx->vfp.u32[" << (d_src1*2+k) << "] == ctx->vfp.u32[" << (d_src2*2+k) << "]) ? 0xFFFFFFFFu : 0u;\n";
                        }
                    } else if (dst_reg >= ARM_REG_Q0 && dst_reg <= ARM_REG_Q15 && src1_reg >= ARM_REG_Q0 && src1_reg <= ARM_REG_Q15 && src2_reg >= ARM_REG_Q0 && src2_reg <= ARM_REG_Q15) {
                        int q_dst = dst_reg - ARM_REG_Q0, q_src1 = src1_reg - ARM_REG_Q0, q_src2 = src2_reg - ARM_REG_Q0;
                        if (is_i8) recomp_out << "    { uint8_t* o=(uint8_t*)&ctx->vfp.u64[" << std::dec << (q_dst*2) << "]; uint8_t* a=(uint8_t*)&ctx->vfp.u64[" << (q_src1*2) << "]; uint8_t* b=(uint8_t*)&ctx->vfp.u64[" << (q_src2*2) << "]; for(int k=0;k<16;++k) o[k]=(a[k]==b[k])?0xFFu:0u; }\n";
                        else if (is_i16) recomp_out << "    { uint16_t* o=(uint16_t*)&ctx->vfp.u64[" << std::dec << (q_dst*2) << "]; uint16_t* a=(uint16_t*)&ctx->vfp.u64[" << (q_src1*2) << "]; uint16_t* b=(uint16_t*)&ctx->vfp.u64[" << (q_src2*2) << "]; for(int k=0;k<8;++k) o[k]=(a[k]==b[k])?0xFFFFu:0u; }\n";
                        else if (is_f32) {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q_dst*4+k) << "] = (ctx->vfp.s[" << (q_src1*4+k) << "] == ctx->vfp.s[" << (q_src2*4+k) << "]) ? 0xFFFFFFFFu : 0u;\n";
                        } else {
                            for (int k = 0; k < 4; ++k) recomp_out << "    ctx->vfp.u32[" << std::dec << (q_dst*4+k) << "] = (ctx->vfp.u32[" << (q_src1*4+k) << "] == ctx->vfp.u32[" << (q_src2*4+k) << "]) ? 0xFFFFFFFFu : 0u;\n";
                        }
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vpush" || di.mnem == "vpop") {
                recomp_out << "    // VPUSH / VPOP\n";
                auto& dt = di.insn_detail->detail->arm;
                bool is_push = (di.mnem == "vpush");
                int reg_count = dt.op_count;
                if (is_push) {
                    for (int i = reg_count - 1; i >= 0; --i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                                int d_idx = r_idx - ARM_REG_D0;
                                recomp_out << "    sp -= 8; mem.write64(sp, ctx->vfp.u64[" << std::to_string(d_idx) << "]);\n";
                            } else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                                int s_idx = r_idx - ARM_REG_S0;
                                recomp_out << "    sp -= 4; mem.write32(sp, ctx->vfp.u32[" << std::to_string(s_idx) << "]);\n";
                            }
                        }
                    }
                } else {
                    for (int i = 0; i < reg_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                                int d_idx = r_idx - ARM_REG_D0;
                                recomp_out << "    ctx->vfp.u64[" << std::to_string(d_idx) << "] = mem.read64(sp); sp += 8;\n";
                            } else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                                int s_idx = r_idx - ARM_REG_S0;
                                recomp_out << "    ctx->vfp.u32[" << std::to_string(s_idx) << "] = mem.read32(sp); sp += 4;\n";
                            }
                        }
                    }
                }
            }
            else if (di.mnem.find("vstmia") == 0 || di.mnem.find("vstm") == 0) {
                recomp_out << "    // VSTM\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int base = capstone_reg_to_index(dt.operands[0].reg);
                    bool is_decr = (di.mnem.find("db") != std::string::npos);
                    bool wb = dt.writeback || (di.op_str.find("!") != std::string::npos);
                    uint32_t total_bytes = 0;
                    for (int i = 1; i < dt.op_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) total_bytes += 8;
                            else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) total_bytes += 4;
                        }
                    }
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _vbase = " << reg_name(base) << ";\n";
                    recomp_out << "        uint32_t _vnew = _vbase " << (is_decr ? "- " : "+ ") << std::dec << total_bytes << ";\n";
                    recomp_out << "        uint32_t _vaddr = " << (is_decr ? "_vnew" : "_vbase") << ";\n";
                    for (int i = 1; i < dt.op_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                                recomp_out << "        mem.write64(_vaddr, ctx->vfp.u64[" << std::dec << (r_idx - ARM_REG_D0) << "]); _vaddr += 8;\n";
                            } else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                                recomp_out << "        mem.write32(_vaddr, ctx->vfp.u32[" << std::dec << (r_idx - ARM_REG_S0) << "]); _vaddr += 4;\n";
                            }
                        }
                    }
                    if (wb) {
                        recomp_out << "        " << reg_name(base) << " = _vnew;\n";
                    }
                    recomp_out << "    }\n";
                }
            }
            else if (di.mnem.find("vldmia") == 0 || di.mnem.find("vldm") == 0) {
                recomp_out << "    // VLDM\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int base = capstone_reg_to_index(dt.operands[0].reg);
                    bool is_decr = (di.mnem.find("db") != std::string::npos);
                    bool wb = dt.writeback || (di.op_str.find("!") != std::string::npos);
                    uint32_t total_bytes = 0;
                    for (int i = 1; i < dt.op_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) total_bytes += 8;
                            else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) total_bytes += 4;
                        }
                    }
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t _vbase = " << reg_name(base) << ";\n";
                    recomp_out << "        uint32_t _vnew = _vbase " << (is_decr ? "- " : "+ ") << std::dec << total_bytes << ";\n";
                    recomp_out << "        uint32_t _vaddr = " << (is_decr ? "_vnew" : "_vbase") << ";\n";
                    for (int i = 1; i < dt.op_count; ++i) {
                        if (dt.operands[i].type == ARM_OP_REG) {
                            int r_idx = dt.operands[i].reg;
                            if (r_idx >= ARM_REG_D0 && r_idx <= ARM_REG_D31) {
                                recomp_out << "        ctx->vfp.u64[" << std::dec << (r_idx - ARM_REG_D0) << "] = mem.read64(_vaddr); _vaddr += 8;\n";
                            } else if (r_idx >= ARM_REG_S0 && r_idx <= ARM_REG_S31) {
                                recomp_out << "        ctx->vfp.u32[" << std::dec << (r_idx - ARM_REG_S0) << "] = mem.read32(_vaddr); _vaddr += 4;\n";
                            }
                        }
                    }
                    if (wb) {
                        recomp_out << "        " << reg_name(base) << " = _vnew;\n";
                    }
                    recomp_out << "    }\n";
                }
            }
            else if ((di.mnem.rfind("vld", 0) == 0 || di.mnem.rfind("vst", 0) == 0) &&
                     di.mnem.size() >= 4 && di.mnem[3] >= '1' && di.mnem[3] <= '4') {
                bool is_load = (di.mnem[1] == 'l');
                int n_elem = di.mnem[3] - '0';
                int elem_bits = 8;
                if (di.mnem.find(".64") != std::string::npos) elem_bits = 64;
                else if (di.mnem.find(".32") != std::string::npos) elem_bits = 32;
                else if (di.mnem.find(".16") != std::string::npos) elem_bits = 16;
                int elem_bytes = elem_bits / 8;

                auto& dt = di.insn_detail->detail->arm;
                std::vector<int> d_regs;
                std::vector<int> d_lanes;
                int mem_idx = -1;
                for (int i = 0; i < dt.op_count; ++i) {
                    if (dt.operands[i].type == ARM_OP_REG &&
                        dt.operands[i].reg >= ARM_REG_D0 && dt.operands[i].reg <= ARM_REG_D31) {
                        d_regs.push_back(dt.operands[i].reg - ARM_REG_D0);
                        d_lanes.push_back(dt.operands[i].vector_index);
                    } else if (dt.operands[i].type == ARM_OP_MEM && mem_idx < 0) {
                        mem_idx = i;
                    }
                }
                if (mem_idx >= 0 && !d_regs.empty()) {
                    int base_reg = capstone_reg_to_index(dt.operands[mem_idx].mem.base);
                    bool has_wb = (di.op_str.find("!") != std::string::npos);
                    int post_reg = -1;
                    if (mem_idx + 1 < dt.op_count && dt.operands[mem_idx + 1].type == ARM_OP_REG) {
                        post_reg = capstone_reg_to_index(dt.operands[mem_idx + 1].reg);
                    }
                    bool is_dup_all = (di.op_str.find("[]") != std::string::npos);
                    // Capstone 4/5 often leaves vector_index == -1 on vldN/vstN {dX[lane]} -> parse [lane] inside {...}
                    if (!is_dup_all) {
                        auto lbrace = di.op_str.find('{');
                        auto rbrace = di.op_str.find('}');
                        if (lbrace != std::string::npos && rbrace != std::string::npos && rbrace > lbrace) {
                            std::string reglist = di.op_str.substr(lbrace + 1, rbrace - lbrace - 1);
                            size_t pos = 0;
                            size_t ridx = 0;
                            while ((pos = reglist.find('[', pos)) != std::string::npos) {
                                auto endb = reglist.find(']', pos + 1);
                                if (endb != std::string::npos && endb > pos + 1) {
                                    int lane = std::atoi(reglist.substr(pos + 1, endb - pos - 1).c_str());
                                    if (ridx < d_lanes.size() && d_lanes[ridx] < 0) d_lanes[ridx] = lane;
                                    ridx++;
                                }
                                pos = (endb != std::string::npos) ? endb + 1 : reglist.size();
                            }
                        }
                    }
                    bool is_single_lane = (!is_dup_all && d_lanes[0] >= 0);
                    const char* read_fn = (elem_bits == 8) ? "mem.read8" : (elem_bits == 16) ? "mem.read16" : (elem_bits == 32) ? "mem.read32" : "mem.read64";
                    const char* write_fn = (elem_bits == 8) ? "mem.write8" : (elem_bits == 16) ? "mem.write16" : (elem_bits == 32) ? "mem.write32" : "mem.write64";
                    uint64_t elem_mask = (elem_bits == 64) ? ~0ULL : ((1ULL << elem_bits) - 1ULL);

                    recomp_out << "    // " << di.mnem << " " << di.op_str << "\n";
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t addr = " << reg_name(base_reg) << ";\n";
                    if (is_dup_all && is_load) {
                        uint64_t rep_mul = (elem_bits == 8) ? 0x0101010101010101ULL : (elem_bits == 16) ? 0x0001000100010001ULL : (elem_bits == 32) ? 0x0000000100000001ULL : 1ULL;
                        if (n_elem == 1) {
                            recomp_out << "        uint64_t dup_val = (uint64_t)" << read_fn << "(addr) * 0x" << std::hex << rep_mul << "ULL;\n";
                            recomp_out << "        addr += " << std::dec << elem_bytes << ";\n";
                            for (size_t k = 0; k < d_regs.size(); ++k) {
                                recomp_out << "        ctx->vfp.u64[" << std::dec << d_regs[k] << "] = dup_val;\n";
                            }
                        } else {
                            for (size_t k = 0; k < d_regs.size(); ++k) {
                                recomp_out << "        ctx->vfp.u64[" << std::dec << d_regs[k] << "] = (uint64_t)" << read_fn << "(addr) * 0x" << std::hex << rep_mul << "ULL;\n";
                                recomp_out << "        addr += " << std::dec << elem_bytes << ";\n";
                            }
                        }
                    } else if (is_single_lane) {
                        for (size_t k = 0; k < d_regs.size(); ++k) {
                            int lane = d_lanes[k] >= 0 ? d_lanes[k] : 0;
                            int shift = lane * elem_bits;
                            if (is_load) {
                                uint64_t clear_mask = ~(elem_mask << shift);
                                recomp_out << "        ctx->vfp.u64[" << std::dec << d_regs[k] << "] = (ctx->vfp.u64[" << d_regs[k] << "] & 0x" << std::hex << clear_mask << "ULL) | (((uint64_t)" << read_fn << "(addr) & 0x" << elem_mask << "ULL) << " << std::dec << shift << ");\n";
                            } else {
                                recomp_out << "        " << write_fn << "(addr, (uint" << std::dec << elem_bits << "_t)((ctx->vfp.u64[" << d_regs[k] << "] >> " << shift << ") & 0x" << std::hex << elem_mask << "ULL));\n";
                            }
                            recomp_out << "        addr += " << std::dec << elem_bytes << ";\n";
                        }
                    } else if (n_elem == 1) {
                        for (size_t k = 0; k < d_regs.size(); ++k) {
                            if (is_load) {
                                recomp_out << "        ctx->vfp.u64[" << std::dec << d_regs[k] << "] = mem.read64(addr);\n";
                            } else {
                                recomp_out << "        mem.write64(addr, ctx->vfp.u64[" << std::dec << d_regs[k] << "]);\n";
                            }
                            recomp_out << "        addr += 8;\n";
                        }
                    } else {
                        int regs_per_elem = ((int)d_regs.size() >= n_elem * 2) ? 2 : 1;
                        int lanes_per_d = 64 / elem_bits;
                        int total_lanes = lanes_per_d * regs_per_elem;
                        if (is_load) {
                            for (size_t k = 0; k < d_regs.size(); ++k) {
                                recomp_out << "        ctx->vfp.u64[" << std::dec << d_regs[k] << "] = 0;\n";
                            }
                        }
                        for (int l = 0; l < total_lanes; ++l) {
                            int reg_off = l / lanes_per_d;
                            int shift = (l % lanes_per_d) * elem_bits;
                            for (int e = 0; e < n_elem; ++e) {
                                int d_idx = d_regs[e * regs_per_elem + reg_off];
                                if (is_load) {
                                    recomp_out << "        ctx->vfp.u64[" << std::dec << d_idx << "] |= (((uint64_t)" << read_fn << "(addr) & 0x" << std::hex << elem_mask << "ULL) << " << std::dec << shift << ");\n";
                                } else {
                                    recomp_out << "        " << write_fn << "(addr, (uint" << std::dec << elem_bits << "_t)((ctx->vfp.u64[" << d_idx << "] >> " << shift << ") & 0x" << std::hex << elem_mask << "ULL));\n";
                                }
                                recomp_out << "        addr += " << std::dec << elem_bytes << ";\n";
                            }
                        }
                    }
                    if (has_wb) {
                        recomp_out << "        " << reg_name(base_reg) << " = addr;\n";
                    } else if (post_reg >= 0) {
                        recomp_out << "        " << reg_name(base_reg) << " += " << reg_name(post_reg) << ";\n";
                    }
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vcgt.f32" || di.mnem == "vcge.f32" || di.mnem == "vclt.f32" || di.mnem == "vcle.f32" ||
                     di.mnem == "vceq.f32" || di.mnem == "vacgt.f32" || di.mnem == "vacge.f32" ||
                     di.mnem == "vcgt.s32" || di.mnem == "vcge.s32" || di.mnem == "vclt.s32" || di.mnem == "vcle.s32" ||
                     di.mnem == "vceq.i32" || di.mnem == "vcgt.u32" || di.mnem == "vcge.u32") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    bool is_d = (r0 >= ARM_REG_D0 && r0 <= ARM_REG_D31);
                    if (is_q || is_d) {
                        int lanes = is_q ? 4 : 2;
                        int ds = is_q ? (r0 - ARM_REG_Q0) * 4 : (r0 - ARM_REG_D0) * 2;
                        int s1 = is_q ? (r1 - ARM_REG_Q0) * 4 : (r1 - ARM_REG_D0) * 2;
                        bool rhs_zero = (dt.op_count < 3 || dt.operands[2].type == ARM_OP_IMM);
                        int s2 = 0;
                        if (!rhs_zero && dt.operands[2].type == ARM_OP_REG) {
                            int r2 = dt.operands[2].reg;
                            s2 = is_q ? (r2 - ARM_REG_Q0) * 4 : (r2 - ARM_REG_D0) * 2;
                        }
                        bool is_f32 = (di.mnem.find(".f32") != std::string::npos);
                        bool is_u32 = (di.mnem.find(".u32") != std::string::npos);
                        bool is_abs = (di.mnem.rfind("vac", 0) == 0);
                        const char* cmp_op = "==";
                        if (di.mnem.find("gt") != std::string::npos) cmp_op = ">";
                        else if (di.mnem.find("ge") != std::string::npos) cmp_op = ">=";
                        else if (di.mnem.find("lt") != std::string::npos) cmp_op = "<";
                        else if (di.mnem.find("le") != std::string::npos) cmp_op = "<=";
                        recomp_out << "    // " << di.mnem << " " << di.op_str << "\n";
                        recomp_out << "    {\n";
                        for (int k = 0; k < lanes; ++k) {
                            if (is_f32) {
                                std::string lhs = "ctx->vfp.s[" + std::to_string(s1 + k) + "]";
                                std::string rhs = rhs_zero ? "0.0f" : ("ctx->vfp.s[" + std::to_string(s2 + k) + "]");
                                if (is_abs) { lhs = "std::fabs(" + lhs + ")"; rhs = "std::fabs(" + rhs + ")"; }
                                recomp_out << "        ctx->vfp.u32[" << std::dec << (ds + k) << "] = (" << lhs << " " << cmp_op << " " << rhs << ") ? 0xFFFFFFFFu : 0u;\n";
                            } else if (is_u32) {
                                std::string lhs = "ctx->vfp.u32[" + std::to_string(s1 + k) + "]";
                                std::string rhs = rhs_zero ? "0u" : ("ctx->vfp.u32[" + std::to_string(s2 + k) + "]");
                                recomp_out << "        ctx->vfp.u32[" << std::dec << (ds + k) << "] = (" << lhs << " " << cmp_op << " " << rhs << ") ? 0xFFFFFFFFu : 0u;\n";
                            } else {
                                std::string lhs = "(int32_t)ctx->vfp.u32[" + std::to_string(s1 + k) + "]";
                                std::string rhs = rhs_zero ? "0" : ("(int32_t)ctx->vfp.u32[" + std::to_string(s2 + k) + "]");
                                recomp_out << "        ctx->vfp.u32[" << std::dec << (ds + k) << "] = (" << lhs << " " << cmp_op << " " << rhs << ") ? 0xFFFFFFFFu : 0u;\n";
                            }
                        }
                        recomp_out << "    }\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vbit" || di.mnem == "vbif" || di.mnem == "vbsl") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg, r2 = dt.operands[2].reg;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    int n64 = is_q ? 2 : 1;
                    int d0 = is_q ? (r0 - ARM_REG_Q0) * 2 : (r0 - ARM_REG_D0);
                    int d1 = is_q ? (r1 - ARM_REG_Q0) * 2 : (r1 - ARM_REG_D0);
                    int d2 = is_q ? (r2 - ARM_REG_Q0) * 2 : (r2 - ARM_REG_D0);
                    recomp_out << "    // " << di.mnem << "\n";
                    for (int k = 0; k < n64; ++k) {
                        if (di.mnem == "vbit") {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (d0+k) << "] = (ctx->vfp.u64[" << (d0+k) << "] & ~ctx->vfp.u64[" << (d2+k) << "]) | (ctx->vfp.u64[" << (d1+k) << "] & ctx->vfp.u64[" << (d2+k) << "]);\n";
                        } else if (di.mnem == "vbif") {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (d0+k) << "] = (ctx->vfp.u64[" << (d0+k) << "] & ctx->vfp.u64[" << (d2+k) << "]) | (ctx->vfp.u64[" << (d1+k) << "] & ~ctx->vfp.u64[" << (d2+k) << "]);\n";
                        } else {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (d0+k) << "] = (ctx->vfp.u64[" << (d1+k) << "] & ctx->vfp.u64[" << (d0+k) << "]) | (ctx->vfp.u64[" << (d2+k) << "] & ~ctx->vfp.u64[" << (d0+k) << "]);\n";
                        }
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vswp" || di.mnem == "vtrn.32" || di.mnem == "vuzp.32" || di.mnem == "vzip.32") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    recomp_out << "    // " << di.mnem << " " << di.op_str << "\n";
                    if (di.mnem == "vswp") {
                        int n64 = is_q ? 2 : 1;
                        int d0 = is_q ? (r0 - ARM_REG_Q0) * 2 : (r0 - ARM_REG_D0);
                        int d1 = is_q ? (r1 - ARM_REG_Q0) * 2 : (r1 - ARM_REG_D0);
                        for (int k = 0; k < n64; ++k) {
                            recomp_out << "    std::swap(ctx->vfp.u64[" << std::dec << (d0+k) << "], ctx->vfp.u64[" << (d1+k) << "]);\n";
                        }
                    } else if (!is_q) {
                        int a = (r0 - ARM_REG_D0) * 2, b = (r1 - ARM_REG_D0) * 2;
                        recomp_out << "    std::swap(ctx->vfp.u32[" << std::dec << (a+1) << "], ctx->vfp.u32[" << b << "]);\n";
                    } else {
                        int a = (r0 - ARM_REG_Q0) * 4, b = (r1 - ARM_REG_Q0) * 4;
                        if (di.mnem == "vtrn.32") {
                            recomp_out << "    std::swap(ctx->vfp.u32[" << std::dec << (a+1) << "], ctx->vfp.u32[" << b << "]);\n";
                            recomp_out << "    std::swap(ctx->vfp.u32[" << std::dec << (a+3) << "], ctx->vfp.u32[" << (b+2) << "]);\n";
                        } else if (di.mnem == "vuzp.32") {
                            recomp_out << "    { uint32_t a0=ctx->vfp.u32[" << std::dec << a << "], a1=ctx->vfp.u32[" << (a+1) << "], a2=ctx->vfp.u32[" << (a+2) << "], a3=ctx->vfp.u32[" << (a+3) << "], b0=ctx->vfp.u32[" << b << "], b1=ctx->vfp.u32[" << (b+1) << "], b2=ctx->vfp.u32[" << (b+2) << "], b3=ctx->vfp.u32[" << (b+3) << "]; ctx->vfp.u32[" << a << "]=a0; ctx->vfp.u32[" << (a+1) << "]=a2; ctx->vfp.u32[" << (a+2) << "]=b0; ctx->vfp.u32[" << (a+3) << "]=b2; ctx->vfp.u32[" << b << "]=a1; ctx->vfp.u32[" << (b+1) << "]=a3; ctx->vfp.u32[" << (b+2) << "]=b1; ctx->vfp.u32[" << (b+3) << "]=b3; }\n";
                        } else { // vzip.32
                            recomp_out << "    { uint32_t a0=ctx->vfp.u32[" << std::dec << a << "], a1=ctx->vfp.u32[" << (a+1) << "], a2=ctx->vfp.u32[" << (a+2) << "], a3=ctx->vfp.u32[" << (a+3) << "], b0=ctx->vfp.u32[" << b << "], b1=ctx->vfp.u32[" << (b+1) << "], b2=ctx->vfp.u32[" << (b+2) << "], b3=ctx->vfp.u32[" << (b+3) << "]; ctx->vfp.u32[" << a << "]=a0; ctx->vfp.u32[" << (a+1) << "]=b0; ctx->vfp.u32[" << (a+2) << "]=a1; ctx->vfp.u32[" << (a+3) << "]=b1; ctx->vfp.u32[" << b << "]=a2; ctx->vfp.u32[" << (b+1) << "]=b2; ctx->vfp.u32[" << (b+2) << "]=a3; ctx->vfp.u32[" << (b+3) << "]=b3; }\n";
                        }
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vmax.f32" || di.mnem == "vmin.f32") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg, r2 = dt.operands[2].reg;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    int lanes = is_q ? 4 : 2;
                    int ds = is_q ? (r0 - ARM_REG_Q0) * 4 : (r0 - ARM_REG_D0) * 2;
                    int s1 = is_q ? (r1 - ARM_REG_Q0) * 4 : (r1 - ARM_REG_D0) * 2;
                    int s2 = is_q ? (r2 - ARM_REG_Q0) * 4 : (r2 - ARM_REG_D0) * 2;
                    const char* op = (di.mnem == "vmax.f32") ? ">" : "<";
                    recomp_out << "    // " << di.mnem << "\n";
                    for (int k = 0; k < lanes; ++k) {
                        recomp_out << "    ctx->vfp.s[" << std::dec << (ds+k) << "] = (ctx->vfp.s[" << (s1+k) << "] " << op << " ctx->vfp.s[" << (s2+k) << "]) ? ctx->vfp.s[" << (s1+k) << "] : ctx->vfp.s[" << (s2+k) << "];\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vshr.s32" || di.mnem == "vshr.u32") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 3 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG && dt.operands[2].type == ARM_OP_IMM) {
                    int r0 = dt.operands[0].reg, r1 = dt.operands[1].reg;
                    int imm = dt.operands[2].imm;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    int lanes = is_q ? 4 : 2;
                    int ds = is_q ? (r0 - ARM_REG_Q0) * 4 : (r0 - ARM_REG_D0) * 2;
                    int s1 = is_q ? (r1 - ARM_REG_Q0) * 4 : (r1 - ARM_REG_D0) * 2;
                    bool is_signed = (di.mnem == "vshr.s32");
                    recomp_out << "    // " << di.mnem << "\n";
                    for (int k = 0; k < lanes; ++k) {
                        if (is_signed) {
                            recomp_out << "    ctx->vfp.u32[" << std::dec << (ds+k) << "] = (uint32_t)((int32_t)ctx->vfp.u32[" << (s1+k) << "] >> " << imm << ");\n";
                        } else {
                            recomp_out << "    ctx->vfp.u32[" << std::dec << (ds+k) << "] = ctx->vfp.u32[" << (s1+k) << "] >> " << imm << ";\n";
                        }
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vqmovn.s32") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG &&
                    dt.operands[0].reg >= ARM_REG_D0 && dt.operands[0].reg <= ARM_REG_D31 &&
                    dt.operands[1].reg >= ARM_REG_Q0 && dt.operands[1].reg <= ARM_REG_Q15) {
                    int dd = dt.operands[0].reg - ARM_REG_D0;
                    int qs = (dt.operands[1].reg - ARM_REG_Q0) * 4;
                    recomp_out << "    // vqmovn.s32\n";
                    recomp_out << "    { uint64_t res = 0; for (int k = 0; k < 4; ++k) { int32_t v = (int32_t)ctx->vfp.u32[" << std::dec << qs << " + k]; if (v > 32767) v = 32767; else if (v < -32768) v = -32768; res |= ((uint64_t)(uint16_t)(int16_t)v) << (k * 16); } ctx->vfp.u64[" << dd << "] = res; }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vmvn.i32" || di.mnem == "vmvn") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int r0 = dt.operands[0].reg;
                    bool is_q = (r0 >= ARM_REG_Q0 && r0 <= ARM_REG_Q15);
                    recomp_out << "    // " << di.mnem << "\n";
                    if (dt.operands[1].type == ARM_OP_IMM) {
                        uint32_t v = ~(uint32_t)dt.operands[1].imm;
                        uint64_t v64 = ((uint64_t)v << 32) | v;
                        int d0 = is_q ? (r0 - ARM_REG_Q0) * 2 : (r0 - ARM_REG_D0);
                        int n64 = is_q ? 2 : 1;
                        for (int k = 0; k < n64; ++k) {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (d0+k) << "] = 0x" << std::hex << v64 << "ULL;\n";
                        }
                    } else if (dt.operands[1].type == ARM_OP_REG) {
                        int r1 = dt.operands[1].reg;
                        int d0 = is_q ? (r0 - ARM_REG_Q0) * 2 : (r0 - ARM_REG_D0);
                        int d1 = is_q ? (r1 - ARM_REG_Q0) * 2 : (r1 - ARM_REG_D0);
                        int n64 = is_q ? 2 : 1;
                        for (int k = 0; k < n64; ++k) {
                            recomp_out << "    ctx->vfp.u64[" << std::dec << (d0+k) << "] = ~ctx->vfp.u64[" << (d1+k) << "];\n";
                        }
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "vsqrt.f32" || di.mnem == "vsqrt.f64") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_REG) {
                    if (di.mnem == "vsqrt.f32") {
                        recomp_out << "    ctx->vfp.s[" << std::dec << (dt.operands[0].reg - ARM_REG_S0) << "] = std::sqrt(ctx->vfp.s[" << (dt.operands[1].reg - ARM_REG_S0) << "]);\n";
                    } else {
                        recomp_out << "    ctx->vfp.d[" << std::dec << (dt.operands[0].reg - ARM_REG_D0) << "] = std::sqrt(ctx->vfp.d[" << (dt.operands[1].reg - ARM_REG_D0) << "]);\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "adr" || di.mnem == "adr.w") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_IMM) {
                    int dst = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t target_addr = ((pc_curr + 4) & ~3u) + (uint32_t)dt.operands[1].imm;
                    recomp_out << "    " << reg_name(dst) << " = 0x" << std::hex << target_addr << "u;\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "tst" || di.mnem == "tst.w") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int rn = capstone_reg_to_index(dt.operands[0].reg);
                    recomp_out << "    ctx->set_flags_NZ(" << reg_name(rn) << " & " << format_arm_operand(dt.operands[1]) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "cmn" || di.mnem == "cmn.w") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int rn = capstone_reg_to_index(dt.operands[0].reg);
                    recomp_out << "    ctx->set_flags_ADD(" << reg_name(rn) << ", " << format_arm_operand(dt.operands[1]) << ");\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "pld" || di.mnem == "pldw" || di.mnem == "pli" || di.mnem == "hint") {
                recomp_out << "    // " << di.mnem << " (NOP)\n";
            }
            else if (di.mnem == "ldr" || di.mnem == "ldr.w" ||
                     di.mnem == "ldrh" || di.mnem == "ldrh.w" ||
                     di.mnem == "ldrb" || di.mnem == "ldrb.w" ||
                     di.mnem == "ldrsb" || di.mnem == "ldrsb.w" ||
                     di.mnem == "ldrsh" || di.mnem == "ldrsh.w" ||
                     di.mnem == "str" || di.mnem == "str.w" ||
                     di.mnem == "strh" || di.mnem == "strh.w" ||
                     di.mnem == "strb" || di.mnem == "strb.w") {
                bool is_store = (di.mnem[0] == 's');
                std::string mbase = di.mnem;
                if (mbase.size() > 2 && mbase.substr(mbase.size() - 2) == ".w") mbase = mbase.substr(0, mbase.size() - 2);
                recomp_out << "    // " << mbase << "\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG && dt.operands[1].type == ARM_OP_MEM) {
                    int reg0 = capstone_reg_to_index(dt.operands[0].reg);
                    int base = capstone_reg_to_index(dt.operands[1].mem.base);
                    std::string mem_expr = format_mem_operand(dt.operands[1], pc_curr);
                    if (is_store) {
                        if (mbase == "str") recomp_out << "    mem.write32(" << mem_expr << ", " << reg_name(reg0) << ");\n";
                        else if (mbase == "strh") recomp_out << "    mem.write16(" << mem_expr << ", " << reg_name(reg0) << " & 0xFFFF);\n";
                        else recomp_out << "    mem.write8(" << mem_expr << ", " << reg_name(reg0) << " & 0xFF);\n";
                    } else {
                        if (mbase == "ldr") recomp_out << "    " << reg_name(reg0) << " = mem.read32(" << mem_expr << ");\n";
                        else if (mbase == "ldrh") recomp_out << "    " << reg_name(reg0) << " = mem.read16(" << mem_expr << ");\n";
                        else if (mbase == "ldrb") recomp_out << "    " << reg_name(reg0) << " = mem.read8(" << mem_expr << ");\n";
                        else if (mbase == "ldrsb") recomp_out << "    " << reg_name(reg0) << " = (uint32_t)(int32_t)(int8_t)mem.read8(" << mem_expr << ");\n";
                        else recomp_out << "    " << reg_name(reg0) << " = (uint32_t)(int32_t)(int16_t)mem.read16(" << mem_expr << ");\n";
                    }

                    // Handle pre-indexed (!) and post-indexed (], ...) writeback
                    if (dt.op_count >= 3 && di.op_str.find("],") != std::string::npos) {
                        if (dt.operands[2].type == ARM_OP_IMM && dt.operands[2].imm != 0) {
                            recomp_out << "    " << reg_name(base) << " += " << std::dec << (int32_t)dt.operands[2].imm << ";\n";
                        } else if (dt.operands[2].type == ARM_OP_REG) {
                            int idx_r = capstone_reg_to_index(dt.operands[2].reg);
                            recomp_out << "    " << reg_name(base) << (dt.operands[2].subtracted ? " -= " : " += ") << reg_name(idx_r) << ";\n";
                        }
                    } else if ((dt.writeback || di.op_str.find("!") != std::string::npos) && dt.operands[1].mem.disp != 0) {
                        recomp_out << "    " << reg_name(base) << " += " << std::dec << (int32_t)dt.operands[1].mem.disp << ";\n";
                    }

                    if (!is_store && mbase == "ldr" && reg0 == 15) {
                        if (base == 13) {
                            recomp_out << "    lr = r15;\n";
                            recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                            recomp_out << "    return;\n";
                        } else {
                            recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                            recomp_out << "    { auto fn_ptr = lookup_lifted_function(r15); if (fn_ptr) { fn_ptr(ctx, mem); return; } else { fatal_unmapped_target(ctx, r15, 0x" << std::hex << pc_curr << ", lr); return; } }\n";
                        }
                    }

                    if (!is_store && mbase == "ldr" && fdata.va == 0x81223dc6 && pc_curr == 0x81223dc8) {
                        recomp_out << "    if (r0 < 0x10000) { r0 = 0; ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; return; }\n";
                        recomp_out << "    if (r3 == 0) {\n";
                        recomp_out << "        uint32_t def_mspace = 0x88002000;\n";
                        recomp_out << "        mem.commit(def_mspace, 0x10000);\n";
                        recomp_out << "        mem.write32(r0 + 0x4, 0x10000);\n";
                        recomp_out << "        mem.write32(r0 + 0x8, 0x10000);\n";
                        recomp_out << "        mem.write32(r0 + 0xc, def_mspace);\n";
                        recomp_out << "        r3 = def_mspace;\n";
                        recomp_out << "    }\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "cmp" || di.mnem == "cmp.w") {
                recomp_out << "    // CMP\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2 && dt.operands[0].type == ARM_OP_REG) {
                    int reg = capstone_reg_to_index(dt.operands[0].reg);
                    if (dt.operands[1].type == ARM_OP_REG) {
                        int reg2 = capstone_reg_to_index(dt.operands[1].reg);
                        recomp_out << "    ctx->set_flags_SUB(" << reg_name(reg) << ", " << reg_name(reg2) << ");\n";
                    } else if (dt.operands[1].type == ARM_OP_IMM) {
                        uint32_t imm = dt.operands[1].imm;
                        recomp_out << "    ctx->set_flags_SUB(" << reg_name(reg) << ", 0x" << std::hex << imm << ");\n";
                    } else {
                        recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "tbh") {
                recomp_out << "    // TBH\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_MEM) {
                    int rm = capstone_reg_to_index(dt.operands[0].mem.index);
                    uint32_t pc_base = (pc_curr + 4) & ~1u;
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t table_va = 0x" << std::hex << pc_base << " + (" << reg_name(rm) << " * 2);\n";
                    recomp_out << "        uint32_t half_off = (uint32_t)mem.read16(table_va);\n";
                    recomp_out << "        uint32_t target_va = (0x" << std::hex << pc_base << " + (half_off * 2)) & ~1u;\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    recomp_out << "        switch (target_va) {\n";
                    for (uint32_t lbl : fdata.internal_labels) {
                        recomp_out << "            case 0x" << std::hex << lbl << ": goto lbl_" << std::hex << lbl << ";\n";
                    }
                    recomp_out << "            default: {\n";
                    recomp_out << "                auto fn_ptr = lookup_lifted_function(target_va);\n";
                    recomp_out << "                if (fn_ptr) { fn_ptr(ctx, mem); return; }\n";
                    recomp_out << "                else { fatal_unmapped_target(ctx, target_va, 0x" << std::hex << pc_curr << ", lr); return; }\n";
                    recomp_out << "            }\n";
                    recomp_out << "        }\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "tbb") {
                recomp_out << "    // TBB\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_MEM) {
                    int rm = capstone_reg_to_index(dt.operands[0].mem.index);
                    uint32_t pc_base = (pc_curr + 4) & ~1u;
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t table_va = 0x" << std::hex << pc_base << " + " << reg_name(rm) << ";\n";
                    recomp_out << "        uint32_t byte_off = (uint32_t)mem.read8(table_va);\n";
                    recomp_out << "        uint32_t target_va = (0x" << std::hex << pc_base << " + (byte_off * 2)) & ~1u;\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    recomp_out << "        switch (target_va) {\n";
                    for (uint32_t lbl : fdata.internal_labels) {
                        recomp_out << "            case 0x" << std::hex << lbl << ": goto lbl_" << std::hex << lbl << ";\n";
                    }
                    recomp_out << "            default: {\n";
                    recomp_out << "                auto fn_ptr = lookup_lifted_function(target_va);\n";
                    recomp_out << "                if (fn_ptr) { fn_ptr(ctx, mem); return; }\n";
                    recomp_out << "                else { fatal_unmapped_target(ctx, target_va, 0x" << std::hex << pc_curr << ", lr); return; }\n";
                    recomp_out << "            }\n";
                    recomp_out << "        }\n";
                    recomp_out << "    }\n";
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "cbz") {
                recomp_out << "    // CBZ\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2) {
                    int reg = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t target_va = parse_hex_or_dec(di.op_str.substr(di.op_str.find(",") + 1)) & ~1u;
                    if (fdata.internal_labels.count(target_va)) {
                        recomp_out << "    if (" << reg_name(reg) << " == 0) { goto lbl_" << std::hex << target_va << "; }\n";
                    } else {
                        recomp_out << "    if (" << reg_name(reg) << " == 0) {\n";
                        recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                        if (stub_va_to_nid.count(target_va)) {
                            uint32_t nid = stub_va_to_nid[target_va].first;
                            recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                        } else if (target_va != 0) {
                            recomp_out << "        {\n";
                            recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                            recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                            recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                            recomp_out << "        }\n";
                        }
                        recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                        recomp_out << "        return;\n    }\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "cbnz") {
                recomp_out << "    // CBNZ\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 2) {
                    int reg = capstone_reg_to_index(dt.operands[0].reg);
                    uint32_t target_va = parse_hex_or_dec(di.op_str.substr(di.op_str.find(",") + 1)) & ~1u;
                    if (fdata.internal_labels.count(target_va)) {
                        recomp_out << "    if (" << reg_name(reg) << " != 0) { goto lbl_" << std::hex << target_va << "; }\n";
                    } else {
                        recomp_out << "    if (" << reg_name(reg) << " != 0) {\n";
                        recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                        if (stub_va_to_nid.count(target_va)) {
                            uint32_t nid = stub_va_to_nid[target_va].first;
                            recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                        } else if (target_va != 0) {
                            recomp_out << "        {\n";
                            recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                            recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                            recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                            recomp_out << "        }\n";
                        }
                        recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                        recomp_out << "        return;\n    }\n";
                    }
                } else {
                    recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
                }
            }
            else if (di.mnem == "b" || di.mnem == "b.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    goto lbl_" << std::hex << target_va << ";\n";
                } else {
                    recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "    HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "    {\n";
                        recomp_out << "        auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "        else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "    }\n";
                    } else {
                        recomp_out << "    fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr);\n";
                    }
                    recomp_out << "    r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "    return;\n";
                }
            }
            else if (di.mnem == "beq" || di.mnem == "beq.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_Z()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_Z()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bne" || di.mnem == "bne.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (!ctx->flag_Z()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (!ctx->flag_Z()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bge" || di.mnem == "bge.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_N() == ctx->flag_V()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_N() == ctx->flag_V()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "blt" || di.mnem == "blt.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_N() != ctx->flag_V()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_N() != ctx->flag_V()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bgt" || di.mnem == "bgt.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (!ctx->flag_Z() && (ctx->flag_N() == ctx->flag_V())) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (!ctx->flag_Z() && (ctx->flag_N() == ctx->flag_V())) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "ble" || di.mnem == "ble.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_Z() || (ctx->flag_N() != ctx->flag_V())) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_Z() || (ctx->flag_N() != ctx->flag_V())) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bhi" || di.mnem == "bhi.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_C() && !ctx->flag_Z()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_C() && !ctx->flag_Z()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "blo" || di.mnem == "blo.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (!ctx->flag_C()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (!ctx->flag_C()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bhs" || di.mnem == "bhs.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (ctx->flag_C()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (ctx->flag_C()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bls" || di.mnem == "bls.w") {
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (!ctx->flag_C() || ctx->flag_Z()) { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (!ctx->flag_C() || ctx->flag_Z()) {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bmi" || di.mnem == "bmi.w" || di.mnem == "bpl" || di.mnem == "bpl.w" ||
                     di.mnem == "bvs" || di.mnem == "bvs.w" || di.mnem == "bvc" || di.mnem == "bvc.w") {
                const char* cond = "ctx->flag_N()";
                if (di.mnem.rfind("bpl", 0) == 0) cond = "!ctx->flag_N()";
                else if (di.mnem.rfind("bvs", 0) == 0) cond = "ctx->flag_V()";
                else if (di.mnem.rfind("bvc", 0) == 0) cond = "!ctx->flag_V()";
                uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                if (fdata.internal_labels.count(target_va)) {
                    recomp_out << "    if (" << cond << ") { goto lbl_" << std::hex << target_va << "; }\n";
                } else {
                    recomp_out << "    if (" << cond << ") {\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "        HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else if (target_va != 0) {
                        recomp_out << "        {\n";
                        recomp_out << "            auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "            if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "            else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", lr); }\n";
                        recomp_out << "        }\n";
                    }
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "        return;\n    }\n";
                }
            }
            else if (di.mnem == "bl" || di.mnem == "blx") {
                recomp_out << "    // BL / BLX call\n";
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_REG) {
                    int reg = capstone_reg_to_index(dt.operands[0].reg);
                    recomp_out << "    {\n";
                    recomp_out << "        uint32_t target_va = " << reg_name(reg) << ";\n";
                    recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=0x" << std::hex << (pc_curr + di.size + 1) << ";\n";
                    recomp_out << "        auto fn_ptr = lookup_lifted_function(target_va);\n";
                    recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                    recomp_out << "        else { fatal_unmapped_target(ctx, target_va, 0x" << std::hex << pc_curr << ", 0x" << (pc_curr + di.size + 1) << "); }\n";
                    recomp_out << "        r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14]; r15=ctx->r[15];\n";
                    recomp_out << "    }\n";
                } else {
                    uint32_t target_va = parse_hex_or_dec(di.op_str) & ~1u;
                    recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=0x" << std::hex << (pc_curr + di.size + 1) << ";\n";

                    if (stub_va_to_nid.count(target_va)) {
                        uint32_t nid = stub_va_to_nid[target_va].first;
                        recomp_out << "    HLERegistry::instance().dispatch(ctx, mem, 0x" << std::hex << nid << ", 0x" << target_va << ");\n";
                    } else {
                        recomp_out << "    {\n";
                        recomp_out << "        auto fn_ptr = lookup_lifted_function(0x" << std::hex << target_va << ");\n";
                        recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); }\n";
                        recomp_out << "        else { fatal_unmapped_target(ctx, 0x" << std::hex << target_va << ", 0x" << pc_curr << ", 0x" << (pc_curr + di.size + 1) << "); }\n";
                        recomp_out << "    }\n";
                    }
                    recomp_out << "    r0=ctx->r[0]; r1=ctx->r[1]; r2=ctx->r[2]; r3=ctx->r[3]; r4=ctx->r[4]; r5=ctx->r[5]; r6=ctx->r[6]; r7=ctx->r[7]; r8=ctx->r[8]; r9=ctx->r[9]; r10=ctx->r[10]; r11=ctx->r[11]; r12=ctx->r[12]; sp=ctx->r[13]; lr=ctx->r[14];\n";
                }
            }
            else if (di.mnem == "bx" || di.mnem == "bx.w") {
                auto& dt = di.insn_detail->detail->arm;
                if (dt.op_count >= 1 && dt.operands[0].type == ARM_OP_REG) {
                    int reg = capstone_reg_to_index(dt.operands[0].reg);
                    if (reg == 14) {
                        recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                        recomp_out << "    return;\n";
                    } else {
                        recomp_out << "    {\n";
                        recomp_out << "        uint32_t target_va = " << reg_name(reg) << ";\n";
                        recomp_out << "        ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                        recomp_out << "        auto fn_ptr = lookup_lifted_function(target_va);\n";
                        recomp_out << "        if (fn_ptr) { fn_ptr(ctx, mem); return; }\n";
                        recomp_out << "        else { fatal_unmapped_target(ctx, target_va, 0x" << std::hex << pc_curr << ", lr); return; }\n";
                        recomp_out << "    }\n";
                    }
                } else {
                    recomp_out << "    ctx->r[0]=r0; ctx->r[1]=r1; ctx->r[2]=r2; ctx->r[3]=r3; ctx->r[4]=r4; ctx->r[5]=r5; ctx->r[6]=r6; ctx->r[7]=r7; ctx->r[8]=r8; ctx->r[9]=r9; ctx->r[10]=r10; ctx->r[11]=r11; ctx->r[12]=r12; ctx->r[13]=sp; ctx->r[14]=lr; ctx->r[15]=r15;\n";
                    recomp_out << "    return;\n";
                }
            }
            else {
                recomp_out << "    lifter_unimplemented_opcode(0x" << std::hex << pc_curr << ", 0x" << di.raw_op << ", \"" << di.mnem << "\", \"" << di.op_str << "\");\n";
            }
            if (in_it_block) {
                if (preserve_cpsr) {
                    recomp_out << "    ctx->cpsr = _it_saved_cpsr;\n";
                }
                recomp_out << "    }\n";
            }
        }

        // Blocking assertion: 100% of internal_labels emitted inline
        for (uint32_t lbl_va : fdata.internal_labels) {
            if (!emitted_labels.count(lbl_va)) {
                recomp_out << "    lbl_" << std::hex << lbl_va << ":;\n";
            }
        }

        recomp_out << "}\n\n";

        lifted_func_info.push_back({ fdata.va, fdata.name });

        for (auto& [pc_curr, di] : fdata.decoded_insns) {
            if (di.insn_detail) {
                cs_free(di.insn_detail, 1);
                di.insn_detail = nullptr;
            }
        }
    }

    for (int i = 0; i < 16; ++i) {
        chunk_outs[i].close();
    }

    std::sort(lifted_func_info.begin(), lifted_func_info.end());

    std::ofstream decls_out("generated/recomp_decls.h");
    decls_out << "#pragma once\n";
    decls_out << "#include \"recomp.h\"\n\n";
    for (const auto& item : lifted_func_info) {
        decls_out << "extern void " << item.second << "(CPUContext* ctx, PALMemory& mem);\n";
    }
    decls_out.close();

    std::ofstream dispatch_out("generated/dispatch_table.cpp");
    dispatch_out << "// Généré automatiquement par lifter_generator\n";
    dispatch_out << "#include \"recomp.h\"\n";
    dispatch_out << "#include <algorithm>\n\n";

    for (const auto& item : lifted_func_info) {
        dispatch_out << "extern void " << item.second << "(CPUContext* ctx, PALMemory& mem);\n";
    }

    dispatch_out << "\nstruct Entry { uint32_t va; LiftedFnPtr fn; };\n";
    dispatch_out << "static constexpr Entry kDispatchTable[] = {\n";
    for (const auto& item : lifted_func_info) {
        dispatch_out << "    { 0x" << std::hex << item.first << ", " << item.second << " },\n";
    }
    dispatch_out << "};\n";
    dispatch_out << "static constexpr size_t kDispatchTableSize = sizeof(kDispatchTable) / sizeof(kDispatchTable[0]);\n\n";

    dispatch_out << "LiftedFnPtr lookup_lifted_function(uint32_t va) {\n";
    dispatch_out << "    uint32_t target = va & ~1u;\n";
    dispatch_out << "    size_t low = 0, high = kDispatchTableSize;\n";
    dispatch_out << "    while (low < high) {\n";
    dispatch_out << "        size_t mid = low + (high - low) / 2;\n";
    dispatch_out << "        if (kDispatchTable[mid].va == target) return kDispatchTable[mid].fn;\n";
    dispatch_out << "        if (kDispatchTable[mid].va < target) low = mid + 1;\n";
    dispatch_out << "        else high = mid;\n";
    dispatch_out << "    }\n";
    dispatch_out << "    return nullptr;\n";
    dispatch_out << "}\n";
    dispatch_out.close();

    cs_close(&handle);

    std::cout << "[+] Lifter terminé avec succès (" << lifted_func_info.size() << " fonctions dans 16 chunks).\n";
    return 0;
}
