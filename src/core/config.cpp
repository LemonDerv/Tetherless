#include "core/config.hpp"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <fstream>
#include <sstream>

namespace tetherless::core {

namespace {

std::string_view trim(std::string_view sv) noexcept {
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.front())) != 0) {
        sv.remove_prefix(1);
    }
    while (!sv.empty() && std::isspace(static_cast<unsigned char>(sv.back())) != 0) {
        sv.remove_suffix(1);
    }
    return sv;
}

std::string to_lower_ascii(std::string_view sv) {
    std::string out(sv);
    std::transform(out.begin(), out.end(), out.begin(), [](unsigned char c) {
        return static_cast<char>(std::tolower(c));
    });
    return out;
}

bool parse_uint32(std::string_view sv, uint32_t& out) noexcept {
    if (sv.empty()) {
        return false;
    }
    uint32_t val{0};
    const auto [ptr, ec] = std::from_chars(sv.data(), sv.data() + sv.size(), val);
    if (ec != std::errc{} || ptr != sv.data() + sv.size()) {
        return false;
    }
    out = val;
    return true;
}

bool parse_bool_flag(std::string_view sv, bool& out) {
    uint32_t num{0};
    if (parse_uint32(sv, num) && (num == 0 || num == 1)) {
        out = (num == 1);
        return true;
    }
    const std::string lower = to_lower_ascii(sv);
    if (lower == "true") {
        out = true;
        return true;
    }
    if (lower == "false") {
        out = false;
        return true;
    }
    return false;
}

bool is_valid_language_name(std::string_view lang) noexcept {
    if (lang.size() > 64) {
        return false;
    }
    return std::all_of(lang.begin(), lang.end(), [](unsigned char c) {
        return std::isalnum(c) != 0 || c == '_' || c == '-';
    });
}

bool is_valid_save_extension(std::string_view ext) noexcept {
    if (ext.empty() || ext.size() > max_save_extension_length) {
        return false;
    }
    return std::all_of(ext.begin(), ext.end(), [](unsigned char c) {
        return std::isalnum(c) != 0;
    });
}

Result<bool> apply_key_value(ModConfig& cfg,
                             std::string_view section,
                             std::string_view key,
                             std::string_view value) {
    if (section == "gameplay") {
        if (key == "allow_invaders") {
            if (!parse_bool_flag(value, cfg.gameplay.allow_invaders)) {
                return Result<bool>::err("Invalid boolean for allow_invaders");
            }
        } else if (key == "death_debuffs") {
            if (!parse_bool_flag(value, cfg.gameplay.death_debuffs)) {
                return Result<bool>::err("Invalid boolean for death_debuffs");
            }
        } else if (key == "allow_summons") {
            if (!parse_bool_flag(value, cfg.gameplay.allow_summons)) {
                return Result<bool>::err("Invalid boolean for allow_summons");
            }
        } else if (key == "overhead_player_display") {
            uint32_t mode{0};
            if (!parse_uint32(value, mode) || mode > static_cast<uint32_t>(OverheadDisplay::soul_level_and_ping)) {
                return Result<bool>::err("Invalid overhead_player_display (expected 0..5)");
            }
            cfg.gameplay.overhead_player_display = static_cast<OverheadDisplay>(mode);
        } else if (key == "skip_splash_screens") {
            if (!parse_bool_flag(value, cfg.gameplay.skip_splash_screens)) {
                return Result<bool>::err("Invalid boolean for skip_splash_screens");
            }
        } else if (key == "append_steam_id_to_players") {
            if (!parse_bool_flag(value, cfg.gameplay.append_steam_id_to_players)) {
                return Result<bool>::err("Invalid boolean for append_steam_id_to_players");
            }
        } else if (key == "always_spectate_on_death") {
            if (!parse_bool_flag(value, cfg.gameplay.always_spectate_on_death)) {
                return Result<bool>::err("Invalid boolean for always_spectate_on_death");
            }
        } else if (key == "default_boot_master_volume") {
            uint32_t vol{0};
            if (!parse_uint32(value, vol) || vol > max_boot_volume) {
                return Result<bool>::err("Invalid default_boot_master_volume (expected 0..10)");
            }
            cfg.gameplay.default_boot_master_volume = static_cast<uint8_t>(vol);
        }
    } else if (section == "scaling") {
        if (key == "enemy_health_scaling") {
            if (!parse_uint32(value, cfg.scaling.enemy_health_scaling)) {
                return Result<bool>::err("Invalid enemy_health_scaling");
            }
        } else if (key == "enemy_damage_scaling") {
            if (!parse_uint32(value, cfg.scaling.enemy_damage_scaling)) {
                return Result<bool>::err("Invalid enemy_damage_scaling");
            }
        } else if (key == "enemy_posture_scaling") {
            if (!parse_uint32(value, cfg.scaling.enemy_posture_scaling)) {
                return Result<bool>::err("Invalid enemy_posture_scaling");
            }
        } else if (key == "boss_health_scaling") {
            if (!parse_uint32(value, cfg.scaling.boss_health_scaling)) {
                return Result<bool>::err("Invalid boss_health_scaling");
            }
        } else if (key == "boss_damage_scaling") {
            if (!parse_uint32(value, cfg.scaling.boss_damage_scaling)) {
                return Result<bool>::err("Invalid boss_damage_scaling");
            }
        } else if (key == "boss_posture_scaling") {
            if (!parse_uint32(value, cfg.scaling.boss_posture_scaling)) {
                return Result<bool>::err("Invalid boss_posture_scaling");
            }
        }
    } else if (section == "password") {
        if (key == "cooppassword") {
            cfg.coop_password = std::string(value);
        }
    } else if (section == "save") {
        if (key == "save_file_extension") {
            if (!is_valid_save_extension(value)) {
                return Result<bool>::err("Invalid save_file_extension (must be 1..120 alphanumeric chars)");
            }
            cfg.save_file_extension = std::string(value);
        }
    } else if (section == "language") {
        if (key == "mod_language_override") {
            if (!is_valid_language_name(value)) {
                return Result<bool>::err("Invalid mod_language_override (must be alphanumeric/_/-)");
            }
            cfg.mod_language_override = std::string(value);
        }
    }

    return Result<bool>::ok(true);
}

}  // namespace

Result<ModConfig> parse_config_ini(std::string_view ini_text) {
    ModConfig cfg{};
    std::string current_section{};

    std::size_t pos{0};
    while (pos < ini_text.size()) {
        std::size_t nl = ini_text.find('\n', pos);
        if (nl == std::string_view::npos) {
            nl = ini_text.size();
        }
        std::string_view line = trim(ini_text.substr(pos, nl - pos));
        pos = nl + 1;

        if (line.empty() || line.front() == ';' || line.front() == '#') {
            continue;
        }
        if (line.front() == '[' && line.back() == ']') {
            current_section = to_lower_ascii(trim(line.substr(1, line.size() - 2)));
            continue;
        }

        const std::size_t eq = line.find('=');
        if (eq == std::string_view::npos) {
            return Result<ModConfig>::err("Malformed INI line (missing '='): " + std::string(line));
        }

        const std::string key = to_lower_ascii(trim(line.substr(0, eq)));
        const std::string_view val = trim(line.substr(eq + 1));

        auto applied = apply_key_value(cfg, current_section, key, val);
        if (!applied) {
            return Result<ModConfig>::err(applied.error());
        }
    }

    return Result<ModConfig>::ok(std::move(cfg));
}

Result<ModConfig> load_config_file(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        return Result<ModConfig>::err("Failed to open config file: " + path.string());
    }
    std::ostringstream ss;
    ss << file.rdbuf();
    return parse_config_ini(ss.str());
}

}  // namespace tetherless::core
