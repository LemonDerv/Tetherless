#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>

#include "core/result.hpp"

namespace tetherless::core {

enum class OverheadDisplay : uint8_t {
    normal = 0,
    none = 1,
    ping = 2,
    soul_level = 3,
    death_count = 4,
    soul_level_and_ping = 5,
};

struct GameplayConfig {
    bool allow_invaders{true};
    bool death_debuffs{true};
    bool allow_summons{true};
    OverheadDisplay overhead_player_display{OverheadDisplay::normal};
    bool skip_splash_screens{false};
    bool append_steam_id_to_players{false};
    bool always_spectate_on_death{false};
    uint8_t default_boot_master_volume{5};
};

struct ScalingConfig {
    uint32_t enemy_health_scaling{35};
    uint32_t enemy_damage_scaling{0};
    uint32_t enemy_posture_scaling{15};
    uint32_t boss_health_scaling{100};
    uint32_t boss_damage_scaling{0};
    uint32_t boss_posture_scaling{20};
};

struct ModConfig {
    GameplayConfig gameplay{};
    ScalingConfig scaling{};
    std::string coop_password{};
    std::string save_file_extension{"co2"};
    std::string mod_language_override{};
};

constexpr std::size_t max_save_extension_length = 120;
constexpr uint8_t max_boot_volume = 10;

[[nodiscard]] Result<ModConfig> parse_config_ini(std::string_view ini_text);
[[nodiscard]] Result<ModConfig> load_config_file(const std::filesystem::path& path);

}  // namespace tetherless::core
