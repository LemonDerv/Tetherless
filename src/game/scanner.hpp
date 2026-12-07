#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

#include "core/result.hpp"

namespace tetherless::game {

enum class ResolveMode : uint8_t {
    direct = 0,         // match_addr + offset
    rip_rel32_5 = 1,    // e8/e9 rel32: instr + 5 + *(int32_t*)(instr + 1)
    rip_rel32_7 = 2,    // 48 8b/8d [rip+rel32]: instr + 7 + *(int32_t*)(instr + 3)
    rip_rel32_6 = 3,    // ff 15 / 8b [rip+rel32]: instr + 6 + *(int32_t*)(instr + 2)
};

struct AobPattern {
    std::vector<uint8_t> bytes{};
    std::vector<uint8_t> mask{};  // 0xFF = exact match, 0x00 = wildcard
};

struct SignatureSpec {
    std::string_view name{};
    std::string_view primary_pattern{};
    std::string_view fallback_pattern{};
    int32_t offset{0};
    ResolveMode mode{ResolveMode::direct};
};

// Parse IDA-style pattern strings like "48 8B 05 ? ? ? ? 48 85 C0" or "??"
[[nodiscard]] core::Result<AobPattern> parse_aob_pattern(std::string_view pattern_str);

// Scans a memory buffer for the first match of `pattern`. Returns byte offset from buffer start.
[[nodiscard]] std::optional<std::size_t> find_pattern_offset(
    std::span<const uint8_t> region,
    const AobPattern& pattern) noexcept;

// Resolves a SignatureSpec inside `region` rooted at `base_address` with bounds checking.
[[nodiscard]] core::Result<uintptr_t> resolve_signature(
    std::span<const uint8_t> region,
    uintptr_t base_address,
    const SignatureSpec& spec);

}  // namespace tetherless::game
