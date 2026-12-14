#pragma once

#include <cstdint>
#include <cstring>
#include <cmath>
#include <stdexcept>
#include <iostream>

// Structures de registres ARMv7-A / NEON / VFPv3
struct CPUContext {
    // Registres généraux ARM : r0 -> r12, r13 (SP), r14 (LR), r15 (PC)
    uint32_t r[16];
    uint32_t thread_id = 0x1000;
    uint32_t tpidrurw = 0;

    // Current Program Status Register (CPSR)
    // Bit 31: N (Negative), Bit 30: Z (Zero), Bit 29: C (Carry), Bit 28: V (Overflow)
    uint32_t cpsr;
    uint32_t fpscr;

    // Registres flottants / NEON : s0-s31 (32-bit), d0-d31 (64-bit), q0-q15 (128-bit)
    union {
        float s[64];
        double d[32];
        uint32_t u32[64];
        uint64_t u64[32];
        uint8_t q[16][16];
    } vfp;

    // Pointeur vers la base de l'arène virtuelle 32 bits hôte (4 Go réservés)
    uint8_t* mem_base;

    CPUContext() : cpsr(0), fpscr(0), mem_base(nullptr) {
        std::memset(r, 0, sizeof(r));
        std::memset(&vfp, 0, sizeof(vfp));
    }

    // ARM-compliant saturating float-to-int conversions (no C++ UB on NaN/overflow)
    static inline int32_t f32_to_s32_sat(float v) {
        if (std::isnan(v)) return 0;
        if (v >= 2147483648.0f) return INT32_MAX;
        if (v <= -2147483648.0f) return INT32_MIN;
        return static_cast<int32_t>(v);
    }
    static inline uint32_t f32_to_u32_sat(float v) {
        if (std::isnan(v) || v <= 0.0f) return 0u;
        if (v >= 4294967296.0f) return UINT32_MAX;
        return static_cast<uint32_t>(v);
    }
    static inline int32_t f64_to_s32_sat(double v) {
        if (std::isnan(v)) return 0;
        if (v >= 2147483648.0) return INT32_MAX;
        if (v <= -2147483648.0) return INT32_MIN;
        return static_cast<int32_t>(v);
    }
    static inline uint32_t f64_to_u32_sat(double v) {
        if (std::isnan(v) || v <= 0.0) return 0u;
        if (v >= 4294967296.0) return UINT32_MAX;
        return static_cast<uint32_t>(v);
    }

    // --- Helpers des Flags de Condition ARM ---
    inline bool flag_N() const { return (cpsr >> 31) & 1; }
    inline bool flag_Z() const { return (cpsr >> 30) & 1; }
    inline bool flag_C() const { return (cpsr >> 29) & 1; }
    inline bool flag_V() const { return (cpsr >> 28) & 1; }

    inline void set_flags_NZ(uint32_t result) {
        cpsr &= 0x3FFFFFFF; // Clear N and Z
        if (result == 0) cpsr |= (1u << 30); // Z
        if (result & 0x80000000) cpsr |= (1u << 31); // N
    }

    inline void set_flags_NZC(uint32_t result, bool carry) {
        cpsr = (cpsr & 0x1FFFFFFF) |
               (result & 0x80000000 ? (1u << 31) : 0) |
               (result == 0 ? (1u << 30) : 0) |
               (carry ? (1u << 29) : 0);
    }

    inline void do_lsl(uint32_t& rd, uint32_t val, uint32_t shift, bool update_cpsr) {
        uint32_t res = 0;
        bool carry = flag_C();
        shift &= 0xFF;
        if (shift == 0) {
            res = val;
        } else if (shift < 32) {
            carry = (val >> (32 - shift)) & 1;
            res = val << shift;
        } else if (shift == 32) {
            res = 0;
            carry = val & 1;
        } else {
            res = 0;
            carry = 0;
        }
        rd = res;
        if (update_cpsr) {
            set_flags_NZC(res, carry);
        }
    }

    inline void do_lsr(uint32_t& rd, uint32_t val, uint32_t shift, bool update_cpsr) {
        uint32_t res = 0;
        bool carry = flag_C();
        shift &= 0xFF;
        if (shift == 0) {
            res = val;
        } else if (shift < 32) {
            carry = (val >> (shift - 1)) & 1;
            res = val >> shift;
        } else if (shift == 32) {
            res = 0;
            carry = (val >> 31) & 1;
        } else {
            res = 0;
            carry = 0;
        }
        rd = res;
        if (update_cpsr) {
            set_flags_NZC(res, carry);
        }
    }

    inline void do_asr(uint32_t& rd, uint32_t val, uint32_t shift, bool update_cpsr) {
        uint32_t res = 0;
        bool carry = flag_C();
        shift &= 0xFF;
        if (shift == 0) {
            res = val;
        } else if (shift < 32) {
            carry = (val >> (shift - 1)) & 1;
            res = (uint32_t)((int32_t)val >> shift);
        } else {
            carry = (val >> 31) & 1;
            res = carry ? 0xFFFFFFFFu : 0u;
        }
        rd = res;
        if (update_cpsr) {
            set_flags_NZC(res, carry);
        }
    }

    inline void do_ror(uint32_t& rd, uint32_t val, uint32_t shift, bool update_cpsr) {
        uint32_t res = 0;
        bool carry = flag_C();
        shift &= 0xFF;
        if (shift == 0) {
            res = val;
        } else {
            uint32_t r = shift & 31;
            if (r == 0) {
                res = val;
                carry = (val >> 31) & 1;
            } else {
                res = (val >> r) | (val << (32 - r));
                carry = (res >> 31) & 1;
            }
        }
        rd = res;
        if (update_cpsr) {
            set_flags_NZC(res, carry);
        }
    }

    // Calcul exact complet ARM : N, Z, C, V pour ADD/ADDS
    inline void set_flags_ADD(uint32_t a, uint32_t b) {
        uint32_t res = a + b;
        bool n = (res & 0x80000000u) != 0;
        bool z = (res == 0);
        bool c = (res < a); // Unsigned carry
        bool v = (((~(a ^ b)) & (a ^ res)) & 0x80000000u) != 0; // Signed overflow

        cpsr = (cpsr & 0x0FFFFFFF) |
               (n ? (1u << 31) : 0) |
               (z ? (1u << 30) : 0) |
               (c ? (1u << 29) : 0) |
               (v ? (1u << 28) : 0);
    }

    // Calcul exact complet ARM : N, Z, C, V pour SUB/SUBS/CMP
    inline void set_flags_SUB(uint32_t a, uint32_t b) {
        uint32_t res = a - b;
        bool n = (res & 0x80000000u) != 0;
        bool z = (res == 0);
        bool c = (a >= b); // ARM C flag = NOT borrow
        bool v = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0; // Signed overflow

        cpsr = (cpsr & 0x0FFFFFFF) |
               (n ? (1u << 31) : 0) |
               (z ? (1u << 30) : 0) |
               (c ? (1u << 29) : 0) |
               (v ? (1u << 28) : 0);
    }

    inline void set_flags_ADC(uint32_t a, uint32_t b, uint32_t cin) {
        uint64_t sum = static_cast<uint64_t>(a) + static_cast<uint64_t>(b) + cin;
        uint32_t res = static_cast<uint32_t>(sum);
        bool n = (res & 0x80000000u) != 0;
        bool z = (res == 0);
        bool c = (sum >> 32) != 0;
        bool v = (((~(a ^ b)) & (a ^ res)) & 0x80000000u) != 0;
        cpsr = (cpsr & 0x0FFFFFFF) |
               (n ? (1u << 31) : 0) |
               (z ? (1u << 30) : 0) |
               (c ? (1u << 29) : 0) |
               (v ? (1u << 28) : 0);
    }

    inline void set_flags_SBC(uint32_t a, uint32_t b, uint32_t cin) {
        uint64_t diff = static_cast<uint64_t>(a) + static_cast<uint64_t>(~b) + cin;
        uint32_t res = static_cast<uint32_t>(diff);
        bool n = (res & 0x80000000u) != 0;
        bool z = (res == 0);
        bool c = (diff >> 32) != 0;
        bool v = (((a ^ b) & (a ^ res)) & 0x80000000u) != 0;
        cpsr = (cpsr & 0x0FFFFFFF) |
               (n ? (1u << 31) : 0) |
               (z ? (1u << 30) : 0) |
               (c ? (1u << 29) : 0) |
               (v ? (1u << 28) : 0);
    }
};

#include <atomic>

struct ExclusiveMonitor {
    std::atomic<uint32_t> addr{0xFFFFFFFFu};
    std::atomic<uint32_t> owner{0u};

    inline void mark_exclusive(uint32_t a, uint32_t thread_id) {
        addr.store(a, std::memory_order_release);
        owner.store(thread_id, std::memory_order_release);
    }

    inline bool check_and_clear_exclusive(uint32_t a, uint32_t thread_id) {
        uint32_t cur_addr = addr.load(std::memory_order_acquire);
        uint32_t cur_owner = owner.load(std::memory_order_acquire);
        if (cur_addr == a && cur_owner == thread_id) {
            addr.store(0xFFFFFFFFu, std::memory_order_release);
            owner.store(0u, std::memory_order_release);
            return true;
        }
        return false;
    }

    inline void clear_exclusive(uint32_t thread_id) {
        if (owner.load(std::memory_order_acquire) == thread_id) {
            addr.store(0xFFFFFFFFu, std::memory_order_release);
            owner.store(0u, std::memory_order_release);
        }
    }
};

extern ExclusiveMonitor g_exclusive_monitor;

// Prototype du pointeur de fonction liftée HLE
typedef void (*HostFnPtr)(CPUContext* ctx);
