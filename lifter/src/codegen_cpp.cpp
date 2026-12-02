#include "codegen_cpp.h"
#include <sstream>
#include <iomanip>

CppCodeGenerator::CppCodeGenerator() {}
CppCodeGenerator::~CppCodeGenerator() {}

std::string CppCodeGenerator::generate_header() {
    std::stringstream ss;
    ss << "// Code C++ généré automatiquement par le Lifter AOT ARMv7 -> C++\n";
    ss << "#include \"cpu_context.h\"\n";
    ss << "#include <iostream>\n\n";
    ss << "extern HostFnPtr lookup_function(uint32_t target_addr);\n\n";
    return ss.str();
}

std::string CppCodeGenerator::generate_footer() {
    return "// Fin du binaire lifté\n";
}

std::string CppCodeGenerator::generate_function_cpp(const FunctionBlock& fn) {
    std::stringstream ss;
    ss << "// Function: " << fn.name << " @ 0x" << std::hex << fn.entry_address << "\n";
    ss << "void " << fn.name << "(CPUContext* ctx) {\n";

    // Unpack registers
    for (int i = 0; i < 16; ++i) {
        ss << "    uint32_t r" << i << " = ctx->r[" << i << "];\n";
    }
    ss << "\n";

    for (const auto& inst : fn.instructions) {
        ss << "    // 0x" << std::hex << inst.address << ": " << inst.mnemonic << " " << inst.operands << "\n";

        switch (inst.type) {
            case InstructionType::ADD:
                ss << "    r0 = r1 + r2;\n";
                break;
            case InstructionType::SUB:
                ss << "    r0 = r1 - r2;\n";
                break;
            case InstructionType::MOV:
                ss << "    r0 = r1;\n";
                break;
            case InstructionType::CMP:
                ss << "    ctx->set_flags_NZ(r0 - r1);\n";
                break;
            case InstructionType::LDR:
                ss << "    r0 = ctx->read_mem<uint32_t>(r1);\n";
                break;
            case InstructionType::STR:
                ss << "    ctx->write_mem<uint32_t>(r1, r0);\n";
                break;
            case InstructionType::BX:
            case InstructionType::BLX:
                ss << "    if (HostFnPtr target_fn = lookup_function(" << inst.operands << ")) {\n";
                ss << "        target_fn(ctx);\n";
                ss << "    }\n";
                break;
            default:
                ss << "    // Instruction non liftee: " << inst.mnemonic << "\n";
                break;
        }
    }

    // Repack registers
    ss << "\n";
    for (int i = 0; i < 16; ++i) {
        ss << "    ctx->r[" << i << "] = r" << i << ";\n";
    }
    ss << "}\n\n";

    return ss.str();
}
