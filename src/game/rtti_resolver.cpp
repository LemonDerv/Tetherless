#include "game/rtti_resolver.hpp"

#include <algorithm>
#include <cstring>
#include <limits>

namespace tetherless::game {

namespace {

template <typename T>
std::optional<T> read_pod(std::span<const uint8_t> buf, std::size_t off) noexcept {
    if (off > buf.size() || buf.size() - off < sizeof(T)) {
        return std::nullopt;
    }
    T val{};
    std::memcpy(&val, buf.data() + off, sizeof(T));
    return val;
}

std::optional<std::size_t> find_bytes(
    std::span<const uint8_t> haystack,
    std::span<const uint8_t> needle,
    std::size_t start_pos = 0) noexcept {
    if (needle.empty() || start_pos >= haystack.size() || haystack.size() - start_pos < needle.size()) {
        return std::nullopt;
    }
    const auto it = std::search(
        haystack.begin() + static_cast<std::ptrdiff_t>(start_pos),
        haystack.end(),
        needle.begin(),
        needle.end());
    if (it == haystack.end()) {
        return std::nullopt;
    }
    return static_cast<std::size_t>(it - haystack.begin());
}

}  // namespace

std::optional<std::size_t> PeImageView::rva_to_offset(uint32_t rva) const noexcept {
    if (layout == ImageLayout::mapped_memory) {
        return (rva < bytes.size()) ? std::optional<std::size_t>{rva} : std::nullopt;
    }
    for (const auto& s : sections) {
        const uint32_t span_size = (s.virtual_size > 0) ? std::min(s.raw_size, s.virtual_size) : s.raw_size;
        if (rva >= s.virtual_address && (rva - s.virtual_address) < span_size) {
            const std::size_t off = static_cast<std::size_t>(s.raw_offset) + (rva - s.virtual_address);
            if (off < bytes.size()) {
                return off;
            }
        }
    }
    return std::nullopt;
}

std::optional<uint32_t> PeImageView::offset_to_rva(std::size_t offset) const noexcept {
    if (offset >= bytes.size()) {
        return std::nullopt;
    }
    if (layout == ImageLayout::mapped_memory) {
        if (offset > std::numeric_limits<uint32_t>::max()) {
            return std::nullopt;
        }
        return static_cast<uint32_t>(offset);
    }
    for (const auto& s : sections) {
        if (offset >= s.raw_offset && (offset - s.raw_offset) < s.raw_size) {
            const uint64_t rva = static_cast<uint64_t>(s.virtual_address) + (offset - s.raw_offset);
            if (rva <= std::numeric_limits<uint32_t>::max()) {
                return static_cast<uint32_t>(rva);
            }
        }
    }
    return std::nullopt;
}

const PeSection* PeImageView::find_section(std::string_view name) const noexcept {
    for (const auto& s : sections) {
        if (s.name == name) {
            return &s;
        }
    }
    return nullptr;
}

std::span<const uint8_t> PeImageView::section_bytes(const PeSection& sec) const noexcept {
    const std::size_t start = (layout == ImageLayout::mapped_memory) ? sec.virtual_address : sec.raw_offset;
    const std::size_t size = (layout == ImageLayout::mapped_memory)
                                 ? std::min<std::size_t>(sec.virtual_size, sec.raw_size > 0 ? sec.raw_size : sec.virtual_size)
                                 : sec.raw_size;
    if (start >= bytes.size()) {
        return {};
    }
    const std::size_t clamped = std::min(size, bytes.size() - start);
    return bytes.subspan(start, clamped);
}

core::Result<PeImageView> parse_pe64_image(
    std::span<const uint8_t> image_bytes,
    uintptr_t runtime_base,
    ImageLayout layout) {
    if (image_bytes.size() < 0x100) {
        return core::Result<PeImageView>::err("PE image too small");
    }
    const auto mz = read_pod<uint16_t>(image_bytes, 0);
    if (!mz || *mz != 0x5A4D) {
        return core::Result<PeImageView>::err("Missing MZ signature");
    }
    const auto e_lfanew_u32 = read_pod<uint32_t>(image_bytes, 0x3C);
    if (!e_lfanew_u32 || *e_lfanew_u32 < 0x40 || *e_lfanew_u32 > image_bytes.size() - 0x40) {
        return core::Result<PeImageView>::err("Invalid e_lfanew offset");
    }
    const std::size_t pe_off = static_cast<std::size_t>(*e_lfanew_u32);
    const auto pe_sig = read_pod<uint32_t>(image_bytes, pe_off);
    if (!pe_sig || *pe_sig != 0x00004550) {
        return core::Result<PeImageView>::err("Missing PE00 signature");
    }

    const auto num_sections = read_pod<uint16_t>(image_bytes, pe_off + 6);
    const auto opt_hdr_size = read_pod<uint16_t>(image_bytes, pe_off + 20);
    if (!num_sections || !opt_hdr_size || *opt_hdr_size < 0x38) {
        return core::Result<PeImageView>::err("Invalid PE optional header size");
    }
    const auto opt_magic = read_pod<uint16_t>(image_bytes, pe_off + 24);
    const auto header_base = read_pod<uint64_t>(image_bytes, pe_off + 24 + 24);
    if (!opt_magic || !header_base || *opt_magic != 0x020B) {
        return core::Result<PeImageView>::err("Not a valid PE32+ (x64) image");
    }

    const std::size_t sec_table_off = pe_off + 24 + static_cast<std::size_t>(*opt_hdr_size);
    if (sec_table_off > image_bytes.size() ||
        (image_bytes.size() - sec_table_off) / 40 < *num_sections) {
        return core::Result<PeImageView>::err("Section headers out of bounds");
    }

    PeImageView view{};
    view.bytes = image_bytes;
    view.image_base = (runtime_base != 0) ? runtime_base : static_cast<uintptr_t>(*header_base);
    view.layout = layout;
    view.sections.reserve(*num_sections);

    for (uint16_t i = 0; i < *num_sections; ++i) {
        const std::size_t off = sec_table_off + static_cast<std::size_t>(i) * 40;
        char raw_name[9]{};
        std::memcpy(raw_name, image_bytes.data() + off, 8);

        PeSection sec{};
        sec.name = std::string(raw_name);
        sec.virtual_size = read_pod<uint32_t>(image_bytes, off + 8).value_or(0);
        sec.virtual_address = read_pod<uint32_t>(image_bytes, off + 12).value_or(0);
        sec.raw_size = read_pod<uint32_t>(image_bytes, off + 16).value_or(0);
        sec.raw_offset = read_pod<uint32_t>(image_bytes, off + 20).value_or(0);
        sec.characteristics = read_pod<uint32_t>(image_bytes, off + 36).value_or(0);
        view.sections.push_back(std::move(sec));
    }

    return core::Result<PeImageView>::ok(std::move(view));
}

core::Result<ResolvedVTable> resolve_rtti_vtable(
    const PeImageView& pe,
    std::string_view decorated_rtti_name,
    std::size_t max_slots) {
    if (decorated_rtti_name.empty()) {
        return core::Result<ResolvedVTable>::err("RTTI name cannot be empty");
    }

    const PeSection* rdata = pe.find_section(".rdata");
    const PeSection* text = pe.find_section(".text");
    if (rdata == nullptr || text == nullptr) {
        return core::Result<ResolvedVTable>::err("PE image missing .rdata or .text section");
    }

    // 1. Search candidate sections (.data first, then .rdata) for ALL TypeDescriptor matches
    std::vector<uint8_t> name_bytes(decorated_rtti_name.begin(), decorated_rtti_name.end());
    name_bytes.push_back(0U);

    const std::size_t rdata_start = (pe.layout == ImageLayout::mapped_memory) ? rdata->virtual_address : rdata->raw_offset;
    const auto rdata_span = pe.section_bytes(*rdata);

    std::vector<const PeSection*> td_sections;
    if (const PeSection* data_sec = pe.find_section(".data")) {
        td_sections.push_back(data_sec);
    }
    td_sections.push_back(rdata);

    for (const PeSection* sec : td_sections) {
        const std::size_t sec_start = (pe.layout == ImageLayout::mapped_memory) ? sec->virtual_address : sec->raw_offset;
        const auto sec_span = pe.section_bytes(*sec);
        std::size_t pos = 0;

        while (pos < sec_span.size()) {
            const auto rel_hit = find_bytes(sec_span, name_bytes, pos);
            if (!rel_hit) {
                break;
            }
            pos = *rel_hit + 1;
            if (*rel_hit < 0x10) {
                continue;
            }

            const auto td_rva = pe.offset_to_rva(sec_start + *rel_hit - 0x10);
            if (!td_rva) {
                continue;
            }

            // 2. Locate 64-bit RTTICompleteObjectLocator in .rdata with sig==1, pTD==td_rva,
            //    and optional pSelf check (if non-zero, must equal col_rva).
            uint8_t td_needle[4]{};
            std::memcpy(td_needle, &(*td_rva), 4);

            std::size_t rpos = 12;
            while (rpos < rdata_span.size()) {
                const auto hit = find_bytes(rdata_span, td_needle, rpos);
                if (!hit) {
                    break;
                }
                rpos = *hit + 4;
                if (*hit < 12) {
                    continue;
                }
                const std::size_t col_rel = *hit - 12;
                if (col_rel + 0x18 > rdata_span.size()) {
                    continue;
                }
                const auto candidate_sig = read_pod<uint32_t>(rdata_span, col_rel);
                if (!candidate_sig || *candidate_sig != 1U) {
                    continue;
                }
                const auto col_rva = pe.offset_to_rva(rdata_start + col_rel);
                if (!col_rva) {
                    continue;
                }
                const auto p_self = read_pod<uint32_t>(rdata_span, col_rel + 0x14);
                if (p_self && *p_self != 0 && *p_self != *col_rva) {
                    continue;
                }

                if (pe.image_base > std::numeric_limits<uintptr_t>::max() - *col_rva) {
                    continue;
                }
                const uintptr_t col_va = pe.image_base + *col_rva;

                // 3. Find 8-byte pointer to col_va in .rdata -> vtable slot 0 starts at +8
                uint8_t col_ptr_bytes[8]{};
                const uint64_t col_va64 = static_cast<uint64_t>(col_va);
                std::memcpy(col_ptr_bytes, &col_va64, 8);

                const auto vt_meta_rel = find_bytes(rdata_span, col_ptr_bytes);
                if (!vt_meta_rel || *vt_meta_rel + 8 >= rdata_span.size()) {
                    continue;
                }

                const auto vt_rva = pe.offset_to_rva(rdata_start + *vt_meta_rel + 8);
                if (!vt_rva || pe.image_base > std::numeric_limits<uintptr_t>::max() - *vt_rva) {
                    continue;
                }

                ResolvedVTable result{};
                result.rtti_name = std::string(decorated_rtti_name);
                result.type_descriptor_rva = *td_rva;
                result.locator_va = col_va;
                result.vtable_rva = *vt_rva;
                result.vtable_va = pe.image_base + *vt_rva;

                if (pe.image_base > std::numeric_limits<uintptr_t>::max() - text->virtual_address) {
                    return core::Result<ResolvedVTable>::err(".text VA overflow");
                }
                const uintptr_t text_lo = pe.image_base + text->virtual_address;
                const uintptr_t text_hi = (text->virtual_size <= std::numeric_limits<uintptr_t>::max() - text_lo)
                                              ? (text_lo + text->virtual_size)
                                              : std::numeric_limits<uintptr_t>::max();

                const std::size_t clamped_max_slots = std::min<std::size_t>(max_slots, 256);
                for (std::size_t slot = 0; slot < clamped_max_slots; ++slot) {
                    const std::size_t entry_off = *vt_meta_rel + 8 + slot * 8;
                    const auto fn_ptr = read_pod<uint64_t>(rdata_span, entry_off);
                    if (!fn_ptr) break;
                    const auto fn_va = static_cast<uintptr_t>(*fn_ptr);
                    if (fn_va < text_lo || fn_va >= text_hi) {
                        break;
                    }
                    result.slots.push_back(fn_va);
                }

                return core::Result<ResolvedVTable>::ok(std::move(result));
            }
        }
    }

    return core::Result<ResolvedVTable>::err("Could not resolve RTTI vtable for: " + std::string(decorated_rtti_name));
}

std::vector<uint32_t> find_text_rip_lea_xrefs(const PeImageView& pe, uint32_t target_rva) {
    std::vector<uint32_t> hits;
    const PeSection* text = pe.find_section(".text");
    if (text == nullptr) {
        return hits;
    }

    const auto span = pe.section_bytes(*text);
    if (span.size() < 7) {
        return hits;
    }

    for (std::size_t i = 0; i + 7 <= span.size(); ++i) {
        const uint8_t b0 = span[i];
        if ((b0 == 0x48 || b0 == 0x4C) && span[i + 1] == 0x8D && (span[i + 2] & 0xC7U) == 0x05U) {
            int32_t disp{0};
            std::memcpy(&disp, span.data() + i + 3, 4);
            const int64_t computed = static_cast<int64_t>(text->virtual_address) + static_cast<int64_t>(i) + 7 + disp;
            if (computed == static_cast<int64_t>(target_rva)) {
                hits.push_back(text->virtual_address + static_cast<uint32_t>(i));
            }
        }
    }
    return hits;
}

}  // namespace tetherless::game
