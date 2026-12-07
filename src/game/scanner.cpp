#include "game/scanner.hpp"

#include <cctype>
#include <cstring>
#include <limits>
#include <string>

namespace tetherless::game {

namespace {

int hex_val(char c) noexcept {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

std::optional<int32_t> read_i32_le(std::span<const uint8_t> region, std::size_t offset) noexcept {
    if (offset > region.size() || region.size() - offset < sizeof(int32_t)) {
        return std::nullopt;
    }
    int32_t val{0};
    std::memcpy(&val, region.data() + offset, sizeof(int32_t));
    return val;
}

}  // namespace

core::Result<AobPattern> parse_aob_pattern(std::string_view pattern_str) {
    AobPattern out{};
    std::size_t i{0};

    while (i < pattern_str.size()) {
        while (i < pattern_str.size() && std::isspace(static_cast<unsigned char>(pattern_str[i])) != 0) {
            ++i;
        }
        if (i >= pattern_str.size()) {
            break;
        }

        std::size_t end = i;
        while (end < pattern_str.size() && std::isspace(static_cast<unsigned char>(pattern_str[end])) == 0) {
            ++end;
        }

        const std::string_view token = pattern_str.substr(i, end - i);
        i = end;

        if (token == "?" || token == "??") {
            out.bytes.push_back(0x00);
            out.mask.push_back(0x00);
        } else if (token.size() == 2) {
            const int hi = hex_val(token[0]);
            const int lo = hex_val(token[1]);
            if (hi < 0 || lo < 0) {
                return core::Result<AobPattern>::err("Invalid hex byte in AOB pattern: " + std::string(token));
            }
            out.bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
            out.mask.push_back(0xFF);
        } else {
            return core::Result<AobPattern>::err("Invalid token in AOB pattern: " + std::string(token));
        }
    }

    if (out.bytes.empty()) {
        return core::Result<AobPattern>::err("AOB pattern cannot be empty");
    }
    bool has_exact = false;
    for (uint8_t m : out.mask) {
        if (m == 0xFF) {
            has_exact = true;
            break;
        }
    }
    if (!has_exact) {
        return core::Result<AobPattern>::err("AOB pattern must contain at least one non-wildcard byte");
    }
    return core::Result<AobPattern>::ok(std::move(out));
}

std::optional<std::size_t> find_pattern_offset(
    std::span<const uint8_t> region,
    const AobPattern& pattern) noexcept {
    const std::size_t pat_len = pattern.bytes.size();
    if (pat_len == 0 || pat_len != pattern.mask.size() || region.size() < pat_len) {
        return std::nullopt;
    }

    // Pick anchor index (first non-wildcard byte) for fast outer scan
    std::size_t anchor = 0;
    bool has_anchor = false;
    for (std::size_t j = 0; j < pat_len; ++j) {
        if (pattern.mask[j] == 0xFF) {
            anchor = j;
            has_anchor = true;
            break;
        }
    }

    const std::size_t limit = region.size() - pat_len;
    const uint8_t anchor_byte = has_anchor ? pattern.bytes[anchor] : 0;

    for (std::size_t pos = 0; pos <= limit; ++pos) {
        if (has_anchor && region[pos + anchor] != anchor_byte) {
            continue;
        }
        bool matched = true;
        for (std::size_t j = 0; j < pat_len; ++j) {
            if (pattern.mask[j] != 0 && region[pos + j] != pattern.bytes[j]) {
                matched = false;
                break;
            }
        }
        if (matched) {
            return pos;
        }
    }
    return std::nullopt;
}

core::Result<uintptr_t> resolve_signature(
    std::span<const uint8_t> region,
    uintptr_t base_address,
    const SignatureSpec& spec) {
    auto try_pattern = [&](std::string_view pat_str) -> core::Result<std::size_t> {
        auto parsed = parse_aob_pattern(pat_str);
        if (!parsed) {
            return core::Result<std::size_t>::err(parsed.error());
        }
        const auto off = find_pattern_offset(region, parsed.value());
        if (!off.has_value()) {
            return core::Result<std::size_t>::err("Pattern not found");
        }
        return core::Result<std::size_t>::ok(*off);
    };

    auto match = try_pattern(spec.primary_pattern);
    if (!match && !spec.fallback_pattern.empty()) {
        match = try_pattern(spec.fallback_pattern);
    }
    if (!match) {
        return core::Result<uintptr_t>::err(
            "Signature '" + std::string(spec.name) + "' failed: " + match.error());
    }

    if (match.value() > static_cast<std::size_t>(INT64_MAX)) {
        return core::Result<uintptr_t>::err("Signature match offset overflow");
    }
    const int64_t adjusted = static_cast<int64_t>(match.value()) + static_cast<int64_t>(spec.offset);
    if (adjusted < 0 || static_cast<std::size_t>(adjusted) >= region.size()) {
        return core::Result<uintptr_t>::err(
            "Signature '" + std::string(spec.name) + "' offset out of region bounds");
    }

    const auto instr_off = static_cast<std::size_t>(adjusted);
    if (base_address > std::numeric_limits<uintptr_t>::max() - instr_off) {
        return core::Result<uintptr_t>::err("Signature base_address + offset overflow");
    }
    const uintptr_t instr_addr = base_address + instr_off;

    auto add_signed_checked = [](uintptr_t base, int64_t delta) noexcept -> std::optional<uintptr_t> {
        if (delta >= 0) {
            const auto udelta = static_cast<uint64_t>(delta);
            if (udelta > std::numeric_limits<uintptr_t>::max() - base) {
                return std::nullopt;
            }
            return base + static_cast<uintptr_t>(udelta);
        }
        const auto neg = static_cast<uint64_t>(-(delta + 1)) + 1ULL;
        if (neg > base) {
            return std::nullopt;
        }
        return base - static_cast<uintptr_t>(neg);
    };

    switch (spec.mode) {
        case ResolveMode::direct:
            return core::Result<uintptr_t>::ok(instr_addr);
        case ResolveMode::rip_rel32_5: {
            const auto rel = read_i32_le(region, instr_off + 1);
            if (!rel) return core::Result<uintptr_t>::err("RIP rel32_5 read out of bounds");
            const auto resolved = add_signed_checked(instr_addr, 5 + static_cast<int64_t>(*rel));
            if (!resolved) return core::Result<uintptr_t>::err("RIP rel32_5 address overflow/underflow");
            return core::Result<uintptr_t>::ok(*resolved);
        }
        case ResolveMode::rip_rel32_7: {
            const auto rel = read_i32_le(region, instr_off + 3);
            if (!rel) return core::Result<uintptr_t>::err("RIP rel32_7 read out of bounds");
            const auto resolved = add_signed_checked(instr_addr, 7 + static_cast<int64_t>(*rel));
            if (!resolved) return core::Result<uintptr_t>::err("RIP rel32_7 address overflow/underflow");
            return core::Result<uintptr_t>::ok(*resolved);
        }
        case ResolveMode::rip_rel32_6: {
            const auto rel = read_i32_le(region, instr_off + 2);
            if (!rel) return core::Result<uintptr_t>::err("RIP rel32_6 read out of bounds");
            const auto resolved = add_signed_checked(instr_addr, 6 + static_cast<int64_t>(*rel));
            if (!resolved) return core::Result<uintptr_t>::err("RIP rel32_6 address overflow/underflow");
            return core::Result<uintptr_t>::ok(*resolved);
        }
    }
    return core::Result<uintptr_t>::err("Invalid ResolveMode");
}

}  // namespace tetherless::game
