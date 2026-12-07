#include "features/save_isolation.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstring>

#include "core/config.hpp"
#include "game/scanner.hpp"

namespace tetherless::features {

namespace {

// `mov r8d, 4; lea rdx, [rip+disp32]; mov rcx, rdi; call ...`
constexpr std::string_view sl2_append_pattern = "41 B8 04 00 00 00 48 8D 15 ? ? ? ? 48 8B CF E8";
constexpr std::array<uint8_t, 10> utf16le_dot_sl2 = {
    0x2E, 0x00,  // '.'
    0x73, 0x00,  // 's'
    0x6C, 0x00,  // 'l'
    0x32, 0x00,  // '2'
    0x00, 0x00,  // '\0'
};

}  // namespace

core::Result<std::wstring> format_wide_save_extension(std::string_view extension) {
    if (extension.empty() || extension.size() > core::max_save_extension_length) {
        return core::Result<std::wstring>::err("Save extension length must be 1..120");
    }
    const bool valid = std::all_of(extension.begin(), extension.end(), [](char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
    });
    if (!valid) {
        return core::Result<std::wstring>::err("Save extension must be strictly alphanumeric");
    }

    std::wstring wide;
    wide.reserve(extension.size() + 1);
    wide.push_back(L'.');
    for (char c : extension) {
        wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
    }
    return core::Result<std::wstring>::ok(std::move(wide));
}

core::Result<SaveExtensionHookSite> locate_sl2_append_site(const game::PeImageView& pe) {
    const game::PeSection* text = pe.find_section(".text");
    if (text == nullptr) {
        return core::Result<SaveExtensionHookSite>::err("PE image missing .text section");
    }

    auto parsed = game::parse_aob_pattern(sl2_append_pattern);
    if (!parsed) {
        return core::Result<SaveExtensionHookSite>::err(parsed.error());
    }

    const auto text_span = pe.section_bytes(*text);
    std::size_t search_offset = 0;

    while (search_offset < text_span.size()) {
        const auto sub = text_span.subspan(search_offset);
        const auto rel_match = game::find_pattern_offset(sub, parsed.value());
        if (!rel_match) {
            break;
        }
        const std::size_t match_in_text = search_offset + *rel_match;
        search_offset = match_in_text + 1;

        // Full sequence is 21 bytes (ending with 5-byte `E8 rel32` call at +16).
        if (match_in_text + 21 > text_span.size()) {
            continue;
        }
        int32_t disp{0};
        std::memcpy(&disp, text_span.data() + match_in_text + 9, 4);

        const int64_t target_rva64 =
            static_cast<int64_t>(text->virtual_address) + static_cast<int64_t>(match_in_text) + 13 + disp;
        if (target_rva64 <= 0 || target_rva64 > 0x7FFFFFFFLL) {
            continue;
        }
        const auto target_rva = static_cast<uint32_t>(target_rva64);
        const auto target_off = pe.rva_to_offset(target_rva);
        if (!target_off || *target_off + utf16le_dot_sl2.size() > pe.bytes.size()) {
            continue;
        }

        if (std::memcmp(pe.bytes.data() + *target_off, utf16le_dot_sl2.data(), utf16le_dot_sl2.size()) == 0) {
            // Mid-hook right at `48 8B CF` (+13), immediately after `r8d=4` and `rdx=L".sl2"` are loaded!
            const uint64_t hook_rva64 = static_cast<uint64_t>(text->virtual_address) + match_in_text + 13;
            if (hook_rva64 > 0xFFFFFFFFULL) {
                continue;
            }
            const auto hook_rva = static_cast<uint32_t>(hook_rva64);
            SaveExtensionHookSite site{};
            site.patch_site_rva = hook_rva;
            site.patch_site_va = pe.image_base + hook_rva;
            site.sl2_string_rva = target_rva;
            return core::Result<SaveExtensionHookSite>::ok(site);
        }
    }

    return core::Result<SaveExtensionHookSite>::err("Could not find verified L\".sl2\" save append site");
}

}  // namespace tetherless::features
