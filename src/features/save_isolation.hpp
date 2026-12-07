#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "core/result.hpp"
#include "game/rtti_resolver.hpp"

namespace tetherless::features {

struct SaveExtensionHookSite {
    uintptr_t patch_site_va{0};    // Mid-hook address right after `mov r8d, 4; lea rdx, [rip+...]`
    uint32_t patch_site_rva{0};
    uint32_t sl2_string_rva{0};
};

// Formats a validated save extension (e.g. "tl2" or "co2") into wide string L".tl2".
[[nodiscard]] core::Result<std::wstring> format_wide_save_extension(std::string_view extension);

// Self-verifying locator for Elden Ring's `L".sl2"` save-path append site.
// Matches `41 B8 04 00 00 00 48 8D 15 ?? ?? ?? ?? 48 8B CF E8` AND verifies the LEA
// target actually contains UTF-16LE L".sl2\0" to guarantee zero false positives.
[[nodiscard]] core::Result<SaveExtensionHookSite> locate_sl2_append_site(const game::PeImageView& pe);

}  // namespace tetherless::features
