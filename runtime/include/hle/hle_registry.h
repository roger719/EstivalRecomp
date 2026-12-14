#pragma once
#include <cstdint>
#include <string>
#include <functional>
#include <unordered_map>
#include <array>
#include <atomic>
#include "cpu_context.h"
#include "pal/pal_memory.h"

struct HleInfo {
    uint32_t nid;
    std::string library;
    std::string name;
};

using HleHandlerFn = std::function<void(CPUContext* ctx, PALMemory& mem)>;

class HLERegistry {
public:
    static HLERegistry& instance();
    void register_handler(uint32_t nid, const std::string& lib, const std::string& name, HleHandlerFn fn);
    void dispatch(CPUContext* ctx, PALMemory& mem, uint32_t nid, uint32_t stub_va);
    size_t call_count() const { return m_call_count; }

private:
    HLERegistry();
    struct FlatSlot {
        uint32_t nid = 0;
        const HleHandlerFn* fn = nullptr;
    };
    static constexpr uint32_t kFlatTableSize = 2048;
    static constexpr uint32_t kFlatTableMask = kFlatTableSize - 1;
    void seal_fast_table();

    std::unordered_map<uint32_t, HleHandlerFn> m_handlers;
    std::unordered_map<uint32_t, HleInfo> m_info;
    std::array<FlatSlot, kFlatTableSize> m_flat_table{};
    std::atomic<bool> m_sealed{false};
    size_t m_call_count = 0;
};
