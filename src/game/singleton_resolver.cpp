#include "game/singleton_resolver.hpp"

#include <algorithm>
#include <cstring>
#include <optional>

namespace tetherless::game {

namespace {

struct RuntimeFunctionEntry {
    uint32_t begin_rva{0};
    uint32_t end_rva{0};
};

std::optional<CaptureRegister> decode_capture_register(uint8_t reg_index) noexcept {
    switch (reg_index) {
        case 0: return CaptureRegister::rax;
        case 1: return CaptureRegister::rcx;
        case 2: return CaptureRegister::rdx;
        case 3: return CaptureRegister::rbx;
        case 6: return CaptureRegister::rsi;
        case 7: return CaptureRegister::rdi;
        case 8: return CaptureRegister::r8;
        case 9: return CaptureRegister::r9;
        case 10: return CaptureRegister::r10;
        case 11: return CaptureRegister::r11;
        case 14: return CaptureRegister::r14;
        case 15: return CaptureRegister::r15;
        default: return std::nullopt;
    }
}

uint32_t read_u32_le(std::span<const uint8_t> bytes, std::size_t off) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, bytes.data() + off, sizeof(v));
    return v;
}

std::optional<RuntimeFunctionEntry> find_pdata_function(const PeImageView& pe, uint32_t target_rva) {
    const auto* pdata = pe.find_section(".pdata");
    if (pdata == nullptr) {
        return std::nullopt;
    }
    const auto sec = pe.section_bytes(*pdata);
    const std::size_t count = sec.size() / 12;
    if (count == 0) {
        return std::nullopt;
    }

    // Binary search sorted RUNTIME_FUNCTION entries (begin_rva, end_rva, unwind_info_rva).
    std::size_t lo = 0;
    std::size_t hi = count;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const uint32_t begin = read_u32_le(sec, mid * 12);
        if (begin == 0 || begin > target_rva) {
            hi = mid;
        } else {
            lo = mid + 1;
        }
    }

    if (lo == 0) {
        return std::nullopt;
    }
    const std::size_t idx = lo - 1;
    const uint32_t begin = read_u32_le(sec, idx * 12);
    const uint32_t end = read_u32_le(sec, idx * 12 + 4);
    if (begin <= target_rva && target_rva < end) {
        return RuntimeFunctionEntry{begin, end};
    }
    return std::nullopt;
}

// Verifies that [pos, end) consists strictly of valid x64 callee-saved `pop` instructions
// ending with `ret` (0xC3).
bool is_pop_ret_tail(std::span<const uint8_t> code, std::size_t pos, std::size_t end) noexcept {
    if (pos >= end || code[end - 1] != 0xC3U) {
        return false;
    }
    std::size_t cur = pos;
    while (cur < end - 1) {
        const uint8_t b = code[cur];
        if (b >= 0x58U && b <= 0x5FU) {  // pop r64 (rax..rdi)
            ++cur;
        } else if (b == 0x41U && cur + 1 < end - 1 &&
                   code[cur + 1] >= 0x58U && code[cur + 1] <= 0x5FU) {  // pop r8..r15
            cur += 2;
        } else {
            return false;
        }
    }
    return cur == end - 1;
}

// Inspects an MSVC x64 function's tail to distinguish a C++ constructor (returns `this` in RAX
// via `mov rax, r64` before `ret`) from a destructor (tail-calls base dtor via `jmp`, or
// returns `void` without setting RAX from a preserved register).
// On match, returns the RVA of the stack-restore epilogue instruction (at least 5 bytes before
// function end, after `mov rax, this` and after `__security_check_cookie`) so SafetyHookMid
// observes the 100% fully constructed `this` pointer in RAX.
std::optional<uint32_t> locate_constructor_epilogue_rva(
    const PeImageView& pe,
    const PeSection& text_sec,
    const RuntimeFunctionEntry& fn) noexcept {
    if (fn.end_rva <= fn.begin_rva || fn.begin_rva < text_sec.virtual_address) {
        return std::nullopt;
    }
    const auto text_bytes = pe.section_bytes(text_sec);
    const std::size_t fn_begin_rel = static_cast<std::size_t>(fn.begin_rva - text_sec.virtual_address);
    const std::size_t fn_end_rel = static_cast<std::size_t>(fn.end_rva - text_sec.virtual_address);
    if (fn_end_rel > text_bytes.size() || fn_end_rel - fn_begin_rel < 12) {
        return std::nullopt;
    }

    // Reject tail-jumping destructors (`jmp base_dtor` instead of `ret`).
    if (text_bytes[fn_end_rel - 1] != 0xC3U) {
        return std::nullopt;
    }

    // 1. Locate the standard MSVC x64 stack-restore epilogue right before `pop* ; ret`:
    //    - `48 83 C4 imm8`          (add rsp, imm8)
    //    - `48 81 C4 imm32`         (add rsp, imm32)
    //    - `49 8B E3`               (mov rsp, r11)
    const std::size_t epilogue_scan_start =
        (fn_end_rel - fn_begin_rel > 32) ? (fn_end_rel - 32) : fn_begin_rel;
    std::optional<std::size_t> epilogue_rel{};
    for (std::size_t i = fn_end_rel - 1; i > epilogue_scan_start; --i) {
        const std::size_t p = i - 1;
        // `48 83 C4 xx` followed by pop*; ret, total >= 5 bytes
        if (p + 4 < fn_end_rel &&
            text_bytes[p] == 0x48U && text_bytes[p + 1] == 0x83U && text_bytes[p + 2] == 0xC4U &&
            (fn_end_rel - p) >= 5 && is_pop_ret_tail(text_bytes, p + 4, fn_end_rel)) {
            epilogue_rel = p;
            break;
        }
        // `48 81 C4 xx xx xx xx` followed by pop*; ret
        if (p + 7 < fn_end_rel &&
            text_bytes[p] == 0x48U && text_bytes[p + 1] == 0x81U && text_bytes[p + 2] == 0xC4U &&
            (fn_end_rel - p) >= 5 && is_pop_ret_tail(text_bytes, p + 7, fn_end_rel)) {
            epilogue_rel = p;
            break;
        }
        // `49 8B E3` (mov rsp, r11) followed by pop*; ret, total >= 5 bytes
        if (p + 3 < fn_end_rel &&
            text_bytes[p] == 0x49U && text_bytes[p + 1] == 0x8BU && text_bytes[p + 2] == 0xE3U &&
            (fn_end_rel - p) >= 5 && is_pop_ret_tail(text_bytes, p + 3, fn_end_rel)) {
            epilogue_rel = p;
            break;
        }
    }
    if (!epilogue_rel) {
        return std::nullopt;
    }

    // 2. Confirm constructor return value: MSVC x64 constructors emit `mov rax, <this_reg>`
    //    (`48 8B C1..C7` or `49 8B C0..C7`, excluding `mov rax, rax`) within 56 bytes before
    //    the epilogue. Void-returning destructors do not populate RAX before returning.
    const std::size_t mov_scan_start =
        (*epilogue_rel - fn_begin_rel > 56) ? (*epilogue_rel - 56) : fn_begin_rel;
    bool sets_rax_this = false;
    for (std::size_t p = mov_scan_start; p + 3 <= *epilogue_rel; ++p) {
        const uint8_t b0 = text_bytes[p];
        const uint8_t b1 = text_bytes[p + 1];
        const uint8_t b2 = text_bytes[p + 2];
        if (b1 == 0x8BU &&
            ((b0 == 0x48U && b2 >= 0xC1U && b2 <= 0xC7U) ||
             (b0 == 0x49U && b2 >= 0xC0U && b2 <= 0xC7U))) {
            sets_rax_this = true;
            break;
        }
    }
    if (!sets_rax_this) {
        return std::nullopt;
    }

    return text_sec.virtual_address + static_cast<uint32_t>(*epilogue_rel);
}

}  // namespace

std::vector<ConstructorCaptureSite> find_all_constructor_capture_sites(
    const PeImageView& pe,
    const ResolvedVTable& vtable) {
    std::vector<ConstructorCaptureSite> sites;
    const auto* text_sec = pe.find_section(".text");
    if (text_sec == nullptr) {
        return sites;
    }
    const auto text_bytes = pe.section_bytes(*text_sec);
    const auto xrefs = find_text_rip_lea_xrefs(pe, vtable.vtable_rva);
    if (xrefs.empty()) {
        return sites;
    }

    const bool has_pdata = (pe.find_section(".pdata") != nullptr);

    for (uint32_t lea_rva : xrefs) {
        if (lea_rva < text_sec->virtual_address) {
            continue;
        }
        const std::size_t rel = static_cast<std::size_t>(lea_rva - text_sec->virtual_address);
        // Bounds-check strictly within `.text` section (10 bytes: 7-byte LEA + 3-byte MOV).
        if (rel + 10 > text_bytes.size()) {
            continue;
        }

        const uint8_t lea_rex = text_bytes[rel];
        const uint8_t lea_op = text_bytes[rel + 1];
        const uint8_t lea_modrm = text_bytes[rel + 2];
        if ((lea_rex != 0x48U && lea_rex != 0x4CU) || lea_op != 0x8DU || (lea_modrm & 0xC7U) != 0x05U) {
            continue;
        }

        const uint8_t vtable_reg =
            static_cast<uint8_t>(((lea_rex & 0x04U) != 0 ? 8U : 0U) | ((lea_modrm >> 3U) & 0x07U));

        const uint8_t mov_rex = text_bytes[rel + 7];
        const uint8_t mov_op = text_bytes[rel + 8];
        const uint8_t mov_modrm = text_bytes[rel + 9];

        // Match 64-bit `mov [this_reg], vtable_reg` (no SIB, no displacement):
        if ((mov_rex & 0xFAU) != 0x48U || mov_op != 0x89U) {
            continue;
        }
        if ((mov_modrm & 0xC0U) != 0x00U) {
            continue;
        }
        const uint8_t rm_low = static_cast<uint8_t>(mov_modrm & 0x07U);
        if (rm_low == 4U || rm_low == 5U) {
            continue;
        }

        const uint8_t mov_src_reg =
            static_cast<uint8_t>(((mov_rex & 0x04U) != 0 ? 8U : 0U) | ((mov_modrm >> 3U) & 0x07U));
        if (mov_src_reg != vtable_reg) {
            continue;
        }

        const uint8_t this_reg_idx =
            static_cast<uint8_t>(((mov_rex & 0x01U) != 0 ? 8U : 0U) | rm_low);
        if (this_reg_idx == vtable_reg) {
            continue;
        }

        const auto reg_opt = decode_capture_register(this_reg_idx);
        if (!reg_opt) {
            continue;
        }

        if (has_pdata) {
            const auto fn_opt = find_pdata_function(pe, lea_rva);
            if (!fn_opt) {
                continue;
            }
            const auto epilogue_rva = locate_constructor_epilogue_rva(pe, *text_sec, *fn_opt);
            if (!epilogue_rva) {
                continue;  // Destructor or non-standard function; skip safely.
            }
            ConstructorCaptureSite site{};
            site.rtti_name = vtable.rtti_name;
            site.hook_rva = *epilogue_rva;
            site.hook_va = pe.image_base + static_cast<uintptr_t>(*epilogue_rva);
            site.vtable_va = vtable.vtable_va;
            site.this_register = CaptureRegister::rax;
            site.is_post_construction = true;
            sites.push_back(std::move(site));
        } else {
            ConstructorCaptureSite site{};
            site.rtti_name = vtable.rtti_name;
            site.hook_rva = lea_rva;
            site.hook_va = pe.image_base + static_cast<uintptr_t>(lea_rva);
            site.vtable_va = vtable.vtable_va;
            site.this_register = *reg_opt;
            site.is_post_construction = false;
            sites.push_back(std::move(site));
        }
    }

    return sites;
}

core::Result<ConstructorCaptureSite> find_constructor_capture_site(
    const PeImageView& pe,
    const ResolvedVTable& vtable) {
    auto sites = find_all_constructor_capture_sites(pe, vtable);
    if (sites.empty()) {
        return core::Result<ConstructorCaptureSite>::err(
            "No constructor capture site found for " + vtable.rtti_name);
    }
    return core::Result<ConstructorCaptureSite>::ok(std::move(sites.front()));
}

void SingletonRegistry::publish(SingletonId id, uintptr_t address) noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= slot_count) {
        return;
    }
    slots_[idx].store(address, std::memory_order_release);
}

uintptr_t SingletonRegistry::get(SingletonId id) const noexcept {
    const auto idx = static_cast<std::size_t>(id);
    if (idx >= slot_count) {
        return 0;
    }
    return slots_[idx].load(std::memory_order_acquire);
}

void SingletonRegistry::clear_all() noexcept {
    for (auto& slot : slots_) {
        slot.store(0, std::memory_order_release);
    }
}

std::size_t SingletonRegistry::captured_count() const noexcept {
    std::size_t count = 0;
    for (const auto& slot : slots_) {
        if (slot.load(std::memory_order_acquire) != 0) {
            ++count;
        }
    }
    return count;
}

}  // namespace tetherless::game
