#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"

namespace tetherless::game {

enum class ImageLayout : uint8_t {
    mapped_memory = 0,  // Loaded PE image in process virtual memory (offset == RVA)
    raw_file = 1,       // On-disk PE file (offsets use PointerToRawData)
};

struct PeSection {
    std::string name{};
    uint32_t virtual_address{0};
    uint32_t virtual_size{0};
    uint32_t raw_offset{0};
    uint32_t raw_size{0};
    uint32_t characteristics{0};
};

struct PeImageView {
    std::span<const uint8_t> bytes{};
    uintptr_t image_base{0};
    ImageLayout layout{ImageLayout::mapped_memory};
    std::vector<PeSection> sections{};

    [[nodiscard]] std::optional<std::size_t> rva_to_offset(uint32_t rva) const noexcept;
    [[nodiscard]] std::optional<uint32_t> offset_to_rva(std::size_t offset) const noexcept;
    [[nodiscard]] const PeSection* find_section(std::string_view name) const noexcept;
    [[nodiscard]] std::span<const uint8_t> section_bytes(const PeSection& sec) const noexcept;
};

struct ResolvedVTable {
    std::string rtti_name{};
    uint32_t type_descriptor_rva{0};
    uintptr_t locator_va{0};
    uintptr_t vtable_va{0};
    uint32_t vtable_rva{0};
    std::vector<uintptr_t> slots{};
};

[[nodiscard]] core::Result<PeImageView> parse_pe64_image(
    std::span<const uint8_t> image_bytes,
    uintptr_t runtime_base,
    ImageLayout layout = ImageLayout::mapped_memory);

// Dynamically locates an MSVC x64 class vtable via RTTI TypeDescriptor ->
// RTTICompleteObjectLocator -> vtable metadata pointer (patch-resilient).
[[nodiscard]] core::Result<ResolvedVTable> resolve_rtti_vtable(
    const PeImageView& pe,
    std::string_view decorated_rtti_name,
    std::size_t max_slots = 32);

// Finds all `48/4C 8D [rip+disp32]` LEA instructions in `.text` referencing `target_rva`.
[[nodiscard]] std::vector<uint32_t> find_text_rip_lea_xrefs(
    const PeImageView& pe,
    uint32_t target_rva);

}  // namespace tetherless::game
