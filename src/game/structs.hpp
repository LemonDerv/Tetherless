#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <type_traits>

namespace tetherless::game::offsets {

// Offsets observed statically from ersc.dll v2.0.3 analysis (target: eldenring.exe 2.7.2.0).
// All accesses MUST check for nullptr before dereferencing (fixes Bug #7 abort-on-null).

namespace world_chr_man {
constexpr std::size_t main_player = 0x1E508;
constexpr std::size_t enemy_generator_set = 0x1E538;
constexpr std::size_t player_chr_type_a = 0x10EE8;
constexpr std::size_t player_chr_type_b = 0x10F98;
}  // namespace world_chr_man

namespace player_ins {
constexpr std::size_t delta_time = 0xB0;
constexpr std::size_t sp_effect_list = 0x178;
constexpr std::size_t steam_info_holder = 0x580;
constexpr std::size_t net_player_ctx = 0x5B0;
constexpr std::size_t current_map_id = 0x5C0;
}  // namespace player_ins

namespace session_manager {
constexpr std::size_t steam_session_wrapper = 0x60;
constexpr std::size_t steam_socket_manager = 0x708;  // inside steam_session_wrapper
constexpr std::size_t player_entries_begin = 0xB8;
constexpr std::size_t player_entries_end = 0xC0;
constexpr std::size_t entry_socket_ctx = 0x58;
constexpr std::size_t entry_steam_id = 0x138;
}  // namespace session_manager

namespace event_flag_man {
constexpr std::size_t block_size = 0x20;
constexpr std::size_t block_count = 0x24;
constexpr std::size_t raw_flag_buffer = 0x28;
constexpr std::size_t event_state = 0x78;
constexpr std::size_t dirty_flag = 0x7C;
}  // namespace event_flag_man

namespace game_data_man {
constexpr std::size_t player_game_data = 0x08;
constexpr std::size_t equip_inventory_data = 0x2B0;
}  // namespace game_data_man

namespace mod_goods_ids {
constexpr uint32_t tiny_great_pot = 0x007FDE61;
constexpr uint32_t effigy_of_malenia = 0x007FDE62;
constexpr uint32_t separation_mist = 0x007FDE63;
constexpr uint32_t judicators_rulebook = 0x007FDE64;
constexpr uint32_t challengers_lynchpin = 0x007FDE65;
constexpr uint32_t rune_decanter = 0x007FDE66;
constexpr uint32_t rot_essence_first = 0x007FDE67;
constexpr uint32_t rot_essence_last = 0x007FDE6B;
}  // namespace mod_goods_ids

template <typename T>
requires(!std::is_void_v<T> && std::is_trivially_copyable_v<T>)
[[nodiscard]] inline T* safe_ptr_at(uintptr_t base, std::size_t offset) noexcept {
    if (base == 0 || offset > std::numeric_limits<uintptr_t>::max() - base) {
        return nullptr;
    }
    return reinterpret_cast<T*>(base + offset);
}

}  // namespace tetherless::game::offsets
