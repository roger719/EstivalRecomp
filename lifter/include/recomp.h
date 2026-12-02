#pragma once

#include "cpu_context.h"
#include "pal/pal_memory.h"
#include "hle/hle_registry.h"

typedef void (*LiftedFnPtr)(CPUContext* ctx, PALMemory& mem);

LiftedFnPtr lookup_lifted_function(uint32_t va);

extern "C" {
void lifter_unimplemented_opcode(uint32_t pc, uint32_t raw_op, const char* mnem, const char* op_str);
void fatal_unmapped_target(CPUContext* ctx, uint32_t target, uint32_t pc, uint32_t lr);
}
