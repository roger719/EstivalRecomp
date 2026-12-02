#pragma once

#include <string>
#include <vector>
#include "decoder.h"

struct FunctionBlock {
    std::string name;
    uint32_t entry_address;
    uint32_t size;
    bool is_thumb;
    std::vector<ParsedInstruction> instructions;
};

class CppCodeGenerator {
public:
    CppCodeGenerator();
    ~CppCodeGenerator();

    std::string generate_function_cpp(const FunctionBlock& fn);
    std::string generate_header();
    std::string generate_footer();
};
