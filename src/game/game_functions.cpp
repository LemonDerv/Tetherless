#include "game/game_functions.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <optional>
#include <utility>

#include "game/scanner.hpp"
#include "game/singleton_resolver.hpp"

namespace tetherless::game {

namespace {

std::optional<uintptr_t> checked_add_va(uintptr_t base, uint64_t offset) noexcept {
    if (offset > static_cast<uint64_t>(std::numeric_limits<uintptr_t>::max()) ||
        base > std::numeric_limits<uintptr_t>::max() - static_cast<uintptr_t>(offset)) {
        return std::nullopt;
    }
    return base + static_cast<uintptr_t>(offset);
}

std::optional<uint32_t> checked_add_rva(uint32_t base_rva, std::size_t offset) noexcept {
    if (offset > static_cast<std::size_t>(std::numeric_limits<uint32_t>::max()) ||
        base_rva > std::numeric_limits<uint32_t>::max() - static_cast<uint32_t>(offset)) {
        return std::nullopt;
    }
    return base_rva + static_cast<uint32_t>(offset);
}

int32_t read_i32_le(std::span<const uint8_t> bytes, std::size_t off) noexcept {
    int32_t v = 0;
    std::memcpy(&v, bytes.data() + off, sizeof(v));
    return v;
}

uint32_t read_u32_le(std::span<const uint8_t> bytes, std::size_t off) noexcept {
    uint32_t v = 0;
    std::memcpy(&v, bytes.data() + off, sizeof(v));
    return v;
}

std::optional<uintptr_t> decode_rel32_call(
    std::span<const uint8_t> text_bytes,
    uintptr_t text_base_va,
    std::size_t call_rel_offset) noexcept {
    if (call_rel_offset > text_bytes.size() || text_bytes.size() - call_rel_offset < 5 ||
        text_bytes[call_rel_offset] != 0xE8U) {
        return std::nullopt;
    }
    const int32_t disp = read_i32_le(text_bytes, call_rel_offset + 1);
    const int64_t next_rel = static_cast<int64_t>(call_rel_offset) + 5 + disp;
    if (next_rel < 0 || static_cast<uint64_t>(next_rel) >= text_bytes.size()) {
        return std::nullopt;
    }
    return checked_add_va(text_base_va, static_cast<uint64_t>(next_rel));
}

struct PdataRange {
    uint32_t begin_rva{0};
    uint32_t end_rva{0};
};

std::optional<PdataRange> find_pdata_range(const PeImageView& pe, uint32_t rva) noexcept {
    const auto* pdata = pe.find_section(".pdata");
    if (pdata == nullptr) {
        return std::nullopt;
    }
    const auto sec = pe.section_bytes(*pdata);
    const std::size_t count = sec.size() / 12;
    if (count == 0) {
        return std::nullopt;
    }
    std::size_t lo = 0;
    std::size_t hi = count;
    while (lo < hi) {
        const std::size_t mid = lo + (hi - lo) / 2;
        const uint32_t begin = read_u32_le(sec, mid * 12);
        if (begin == 0 || begin > rva) {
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
    if (begin <= rva && rva < end) {
        return PdataRange{begin, end};
    }
    return std::nullopt;
}

bool contains_bytes(std::span<const uint8_t> hay, std::span<const uint8_t> needle) noexcept {
    if (needle.empty() || hay.size() < needle.size()) {
        return false;
    }
    return std::search(hay.begin(), hay.end(), needle.begin(), needle.end()) != hay.end();
}

bool is_aligned_pointer_in_data_section(const PeImageView& pe, uint64_t rva) noexcept {
    const auto* data_sec = pe.find_section(".data");
    if (data_sec == nullptr || (rva & 7ULL) != 0ULL) {
        return false;
    }
    const uint64_t sec_begin = data_sec->virtual_address;
    const uint64_t sec_size = std::max<uint64_t>(data_sec->virtual_size, data_sec->raw_size);
    return rva >= sec_begin && sec_size >= 8ULL && (rva - sec_begin) <= (sec_size - 8ULL);
}

void resolve_steam_relay_functions(
    const PeImageView& pe,
    const PeSection& text_sec,
    const std::optional<ResolvedVTable>& steam_conn_vt,
    ResolvedGameFunctions& out) {
    if (!steam_conn_vt.has_value() || steam_conn_vt->slots.size() < 4) {
        return;
    }
    if (pe.image_base > std::numeric_limits<uintptr_t>::max() - text_sec.virtual_address) {
        return;
    }

    const auto text_bytes = pe.section_bytes(text_sec);
    const uintptr_t text_base_va = pe.image_base + text_sec.virtual_address;
    const uintptr_t poll_va = steam_conn_vt->slots[3];
    if (poll_va < text_base_va || poll_va - text_base_va >= text_bytes.size()) {
        return;
    }
    const std::size_t poll_rel = static_cast<std::size_t>(poll_va - text_base_va);
    const std::size_t poll_window = std::min<std::size_t>(0x300, text_bytes.size() - poll_rel);
    const auto poll_slice = text_bytes.subspan(poll_rel, poll_window);

    // Verify SteamConnectionManager::PollP2P contains +0xB8 list load & +0x138 SteamID compare.
    constexpr std::array<uint8_t, 7> b8_pat = {0x48, 0x8B, 0x87, 0xB8, 0x00, 0x00, 0x00};
    constexpr std::array<uint8_t, 7> id_pat = {0x49, 0x39, 0x99, 0x38, 0x01, 0x00, 0x00};
    if (!contains_bytes(poll_slice, b8_pat) || !contains_bytes(poll_slice, id_pat)) {
        return;
    }
    out.steam_conn_mgr_poll_p2p_va = poll_va;

    auto deliver_pat = parse_aob_pattern(
        "E8 ?? ?? ?? ?? 48 85 C0 74 ?? 48 8B C8 44 8B 44 24 30 48 8D 54 24 40 E8 ?? ?? ?? ??");
    if (deliver_pat) {
        if (const auto hit = find_pattern_offset(poll_slice, deliver_pat.value())) {
            if (auto find_va = decode_rel32_call(text_bytes, text_base_va, poll_rel + *hit)) {
                out.steam_conn_find_or_create_va = *find_va;
            }
            if (auto deliver_va = decode_rel32_call(text_bytes, text_base_va, poll_rel + *hit + 23)) {
                out.steam_conn_deliver_inbound_va = *deliver_va;
            }
        }
    }

    const std::size_t send_search_start = (poll_rel > 0x200) ? (poll_rel - 0x200) : 0;
    const auto send_slice = text_bytes.subspan(send_search_start, poll_rel - send_search_start);
    auto send_pat = parse_aob_pattern("C7 44 24 20 00 00 00 00 4C 8B 11 41 FF 12");
    if (send_pat) {
        if (const auto hit = find_pattern_offset(send_slice, send_pat.value())) {
            if (const auto hit_rva = checked_add_rva(text_sec.virtual_address, send_search_start + *hit)) {
                if (const auto fn = find_pdata_range(pe, *hit_rva)) {
                    if (const auto va = checked_add_va(pe.image_base, fn->begin_rva)) {
                        out.steam_conn_mgr_send_p2p_va = *va;
                    }
                }
            }
        }
    }
}

void resolve_event_flag_functions(
    const PeImageView& pe,
    const PeSection& text_sec,
    ResolvedGameFunctions& out) {
    if (pe.image_base > std::numeric_limits<uintptr_t>::max() - text_sec.virtual_address) {
        return;
    }
    const auto text_bytes = pe.section_bytes(text_sec);
    const uintptr_t text_base_va = pe.image_base + text_sec.virtual_address;

    auto set_pat = parse_aob_pattern(
        "48 89 5C 24 08 44 8B 49 1C 44 8B D2 33 D2 41 8B C2 41 F7 F1 41 8B D8 4C 8B D9 4C 8B 41 38");
    if (set_pat) {
        if (const auto hit = find_pattern_offset(text_bytes, set_pat.value())) {
            const std::size_t body_len = std::min<std::size_t>(0xD0, text_bytes.size() - *hit);
            const auto body = text_bytes.subspan(*hit, body_len);
            constexpr std::array<uint8_t, 3> bts_op = {0x0F, 0xAB, 0xD0};
            constexpr std::array<uint8_t, 3> btr_op = {0x0F, 0xB3, 0xD0};
            if (contains_bytes(body, bts_op) && contains_bytes(body, btr_op)) {
                out.event_flag_set_va = text_base_va + *hit;
            }
        }
    }

    auto get_pat = parse_aob_pattern(
        "48 83 EC 38 44 8B 51 1C 44 8B DA 41 8B C3 44 89 4C 24 20 33 D2 45 8B C8 41 F7 F2");
    if (get_pat) {
        if (const auto hit = find_pattern_offset(text_bytes, get_pat.value())) {
            out.event_flag_get_va = text_base_va + *hit;
        }
    }
}

uintptr_t find_session_manager_global_va(
    const PeImageView& pe,
    const PeSection& text_sec,
    std::span<const uint8_t> text_bytes,
    uint32_t ctor_rva) noexcept {
    if (text_bytes.size() < 20) {
        return 0;
    }
    const std::size_t limit = text_bytes.size() - 20;
    for (std::size_t i = 0; i <= limit; ++i) {
        if (text_bytes[i] != 0xE8U) {
            continue;
        }
        const int32_t disp = read_i32_le(text_bytes, i + 1);
        const int64_t target_rva =
            static_cast<int64_t>(text_sec.virtual_address) + static_cast<int64_t>(i) + 5 + disp;
        if (target_rva != static_cast<int64_t>(ctor_rva)) {
            continue;
        }

        for (std::size_t k = 5; k + 7 <= 18 && i + k + 7 <= text_bytes.size(); ++k) {
            if (text_bytes[i + k] == 0x48U &&
                text_bytes[i + k + 1] == 0x89U &&
                text_bytes[i + k + 2] == 0x05U) {
                const int32_t g_disp = read_i32_le(text_bytes, i + k + 3);
                const int64_t global_rva = static_cast<int64_t>(text_sec.virtual_address) +
                                           static_cast<int64_t>(i + k) + 7 + g_disp;
                if (global_rva > 0 &&
                    is_aligned_pointer_in_data_section(pe, static_cast<uint64_t>(global_rva))) {
                    return pe.image_base + static_cast<uintptr_t>(global_rva);
                }
            }
        }
    }
    return 0;
}

std::optional<std::pair<uintptr_t, uintptr_t>> resolve_pdata_range_by_pattern(
    const PeImageView& pe,
    const PeSection& text_sec,
    std::span<const uint8_t> region,
    std::size_t region_start,
    std::string_view pattern_str) {
    auto pat = parse_aob_pattern(pattern_str);
    if (!pat) {
        return std::nullopt;
    }
    const auto hit = find_pattern_offset(region, pat.value());
    if (!hit) {
        return std::nullopt;
    }
    if (*hit > std::numeric_limits<std::size_t>::max() - region_start) {
        return std::nullopt;
    }
    const auto rva = checked_add_rva(text_sec.virtual_address, region_start + *hit);
    if (!rva) {
        return std::nullopt;
    }
    const auto fn = find_pdata_range(pe, *rva);
    if (!fn) {
        return std::nullopt;
    }
    const auto begin_va = checked_add_va(pe.image_base, fn->begin_rva);
    const auto end_va = checked_add_va(pe.image_base, fn->end_rva);
    if (!begin_va || !end_va) {
        return std::nullopt;
    }
    return std::make_pair(*begin_va, *end_va);
}

uintptr_t resolve_pdata_fn_by_pattern(
    const PeImageView& pe,
    const PeSection& text_sec,
    std::span<const uint8_t> region,
    std::size_t region_start,
    std::string_view pattern_str) {
    const auto range = resolve_pdata_range_by_pattern(pe, text_sec, region, region_start, pattern_str);
    return range ? range->first : 0;
}

void resolve_session_manager_functions(
    const PeImageView& pe,
    const PeSection& text_sec,
    const std::optional<ResolvedVTable>& session_mgr_vt,
    ResolvedGameFunctions& out) {
    if (!session_mgr_vt.has_value()) {
        return;
    }

    auto ctor_site = find_constructor_capture_site(pe, *session_mgr_vt);
    if (!ctor_site) {
        return;
    }
    const auto ctor_fn = find_pdata_range(pe, ctor_site.value().hook_rva);
    if (!ctor_fn || ctor_fn->begin_rva < text_sec.virtual_address) {
        return;
    }

    const auto text_bytes = pe.section_bytes(text_sec);
    const uint32_t ctor_rva = ctor_fn->begin_rva;
    out.session_mgr_global_va = find_session_manager_global_va(pe, text_sec, text_bytes, ctor_rva);

    const std::size_t ctor_rel = static_cast<std::size_t>(ctor_rva - text_sec.virtual_address);
    constexpr std::size_t pre_ctor_margin = 0x4000;
    constexpr std::size_t post_ctor_window = 0x15000;
    const std::size_t region_start = std::min(
        (ctor_rel > pre_ctor_margin) ? (ctor_rel - pre_ctor_margin) : 0, text_bytes.size());
    const std::size_t region_end = std::min(text_bytes.size(), region_start + post_ctor_window);
    const auto region = text_bytes.subspan(region_start, region_end - region_start);

    out.session_mgr_create_va = resolve_pdata_fn_by_pattern(
        pe, text_sec, region, region_start,
        "41 FF 51 08 89 43 24 85 C0 75 04 32 DB EB 0D C7 43 0C 01 00 00 00 C6 43 1B 01");
    out.session_mgr_join_va = resolve_pdata_fn_by_pattern(
        pe, text_sec, region, region_start,
        "4C 8B 07 4C 8B 4F 08 4D 2B C8 4C 8B 10 C7 44 24 20 00 00 00 00 48 8D 54 24 40 48 8B C8 41 FF 52 10 89 43 28");
    out.session_mgr_leave_va = resolve_pdata_fn_by_pattern(
        pe, text_sec, region, region_start,
        "48 8D 4B 60 C7 43 0C 07 00 00 00 E8 ?? ?? ?? ?? 8B 53 08 45 33 C0 48 8B C8 4C 8B 08 41 FF 51 18 89 43 2C");
    if (const auto update_range = resolve_pdata_range_by_pattern(
            pe, text_sec, region, region_start,
            "48 83 C1 48 41 B8 CE 00 00 00 E8 ?? ?? ?? ?? 48 8D 3D ?? ?? ?? ?? 41 39 76 24")) {
        out.session_mgr_update_va = update_range->first;
        out.session_mgr_update_end_va = update_range->second;
    }

    // Offline SteamSocketManager bring-up: enables CSSessionManager+0x48+0x20 and constructs
    // *(CSSessionManager->p60 + 0x708) locally without EAC or official matchmaking servers.
    out.session_sockets_set_enabled_va = resolve_pdata_fn_by_pattern(
        pe, text_sec, region, region_start,
        "40 53 48 83 EC 20 0F B6 D9 48 8B 0D ?? ?? ?? ?? 48 85 C9 74 0C 48 83 C1 60 0F B6 D3 E8");

    const auto text_base_va = checked_add_va(pe.image_base, text_sec.virtual_address);
    const auto region_start_va = text_base_va ? checked_add_va(*text_base_va, region_start) : std::nullopt;
    const auto region_end_va = text_base_va ? checked_add_va(*text_base_va, region_end) : std::nullopt;
    if (text_base_va && region_start_va && region_end_va) {
        auto init_pat = parse_aob_pattern(
            "48 83 EC 28 8B D1 48 8B 0D ?? ?? ?? ?? 48 85 C9 74 1B "
            "48 83 3D ?? ?? ?? ?? 00 74 11 E8 ?? ?? ?? ?? E8 ?? ?? ?? ?? B0 01 48 83 C4 28 C3");
        if (init_pat) {
            std::size_t search_pos = 0;
            while (search_pos < text_bytes.size()) {
                const auto rel_hit = find_pattern_offset(text_bytes.subspan(search_pos), init_pat.value());
                if (!rel_hit) {
                    break;
                }
                const std::size_t hit = search_pos + *rel_hit;
                // Verify the second call target (+33) resolves to InitAllSessionSockets inside the
                // CSSessionManagerImp code region.
                const auto init_all_va = decode_rel32_call(text_bytes, *text_base_va, hit + 33);
                if (init_all_va && *init_all_va >= *region_start_va && *init_all_va < *region_end_va) {
                    if (const auto init_rva = checked_add_rva(text_sec.virtual_address, hit)) {
                        if (const auto fn = find_pdata_range(pe, *init_rva)) {
                            if (const auto va = checked_add_va(pe.image_base, fn->begin_rva)) {
                                out.session_sockets_init_va = *va;
                                break;
                            }
                        }
                    }
                }
                search_pos = hit + 1;
            }
        }
    }

    out.session_set_on_be_join_va = resolve_pdata_fn_by_pattern(
        pe, text_sec, text_bytes, 0,
        "48 8B DA 8B 4A 18 E8 ?? ?? ?? ?? 0F B6 4B 1C E8 ?? ?? ?? ?? "
        "0F B6 4B 1D E8 ?? ?? ?? ?? 8B 03 F2 0F 10 43 04");
}

void resolve_session_steam_functions(
    const PeImageView& pe,
    const PeSection& text_sec,
    const std::optional<ResolvedVTable>& session_steam_vt,
    ResolvedGameFunctions& out) {
    if (!session_steam_vt.has_value() || session_steam_vt->slots.size() <= 35U) {
        return;
    }
    if (pe.image_base > std::numeric_limits<uintptr_t>::max() - text_sec.virtual_address) {
        return;
    }
    const auto text_bytes = pe.section_bytes(text_sec);
    const uintptr_t text_base_va = pe.image_base + text_sec.virtual_address;
    const uintptr_t fail_va = session_steam_vt->slots[35];
    if (text_bytes.size() < 16U ||
        fail_va < text_base_va ||
        fail_va - text_base_va > text_bytes.size() - 16U) {
        return;
    }

    const std::size_t fail_rel = static_cast<std::size_t>(fail_va - text_base_va);
    constexpr std::array<uint8_t, 16> fail_prologue = {
        0x48, 0x8B, 0x41, 0x18,  // mov rax, qword ptr [rcx+18h]
        0x48, 0x8B, 0x00,        // mov rax, qword ptr [rax]
        0x4C, 0x8B, 0x40, 0x10,  // mov r8, qword ptr [rax+10h]
        0x49, 0x83, 0x78, 0x28, 0x00,  // cmp qword ptr [r8+28h], 0
    };
    if (std::equal(fail_prologue.begin(), fail_prologue.end(), text_bytes.begin() + static_cast<std::ptrdiff_t>(fail_rel))) {
        out.session_steam_fail_request_va = fail_va;
    }
}

}  // namespace

ResolvedGameFunctions resolve_game_functions(
    const PeImageView& pe,
    const std::optional<ResolvedVTable>& steam_connection_manager_vt,
    const std::optional<ResolvedVTable>& session_manager_vt,
    const std::optional<ResolvedVTable>& session_steam_vt) {
    ResolvedGameFunctions out{};
    const auto* text_sec = pe.find_section(".text");
    if (text_sec == nullptr) {
        return out;
    }

    resolve_steam_relay_functions(pe, *text_sec, steam_connection_manager_vt, out);
    resolve_event_flag_functions(pe, *text_sec, out);
    resolve_session_manager_functions(pe, *text_sec, session_manager_vt, out);
    resolve_session_steam_functions(pe, *text_sec, session_steam_vt, out);
    return out;
}

}  // namespace tetherless::game
