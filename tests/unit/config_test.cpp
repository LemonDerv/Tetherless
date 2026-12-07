#include <gtest/gtest.h>

#include <filesystem>

#include "core/config.hpp"
#include "test_config.hpp"

namespace tetherless::core {
namespace {

TEST(ConfigTest, ParsesShippedErscSettingsIni) {
    const auto path = std::filesystem::path(test_config::workspace_root) / "SeamlessCoop" / "ersc_settings.ini";
    if (!std::filesystem::exists(path)) {
        GTEST_SKIP() << "Workspace ersc_settings.ini not present";
    }

    const auto res = load_config_file(path);
    ASSERT_TRUE(res.is_ok()) << res.error();

    const auto& cfg = res.value();
    EXPECT_TRUE(cfg.gameplay.allow_invaders);
    EXPECT_TRUE(cfg.gameplay.death_debuffs);
    EXPECT_TRUE(cfg.gameplay.allow_summons);
    EXPECT_EQ(cfg.gameplay.overhead_player_display, OverheadDisplay::normal);
    EXPECT_EQ(cfg.gameplay.default_boot_master_volume, 5);
    EXPECT_EQ(cfg.scaling.enemy_health_scaling, 35U);
    EXPECT_EQ(cfg.scaling.boss_health_scaling, 100U);
    EXPECT_EQ(cfg.save_file_extension, "co2");
}

TEST(ConfigTest, RejectsInvalidVolumeSaveExtensionAndLanguageTraversal) {
    EXPECT_TRUE(parse_config_ini("[GAMEPLAY]\ndefault_boot_master_volume = 11\n").is_err());
    EXPECT_TRUE(parse_config_ini("[SAVE]\nsave_file_extension = ../evil\n").is_err());
    EXPECT_TRUE(parse_config_ini("[LANGUAGE]\nmod_language_override = ../../secret\n").is_err());
    EXPECT_TRUE(parse_config_ini("[GAMEPLAY]\noverhead_player_display = 99\n").is_err());
}

TEST(ConfigTest, ParsesCustomPasswordAndScaling) {
    const auto res = parse_config_ini(
        "[GAMEPLAY]\nallow_invaders = 0\noverhead_player_display = 5\n"
        "[SCALING]\nboss_health_scaling = 150\n"
        "[PASSWORD]\ncooppassword = my_friends_pw\n"
        "[SAVE]\nsave_file_extension = mycoop2\n"
        "[LANGUAGE]\nmod_language_override = pt_br\n");

    ASSERT_TRUE(res.is_ok()) << res.error();
    EXPECT_FALSE(res.value().gameplay.allow_invaders);
    EXPECT_EQ(res.value().gameplay.overhead_player_display, OverheadDisplay::soul_level_and_ping);
    EXPECT_EQ(res.value().scaling.boss_health_scaling, 150U);
    EXPECT_EQ(res.value().coop_password, "my_friends_pw");
    EXPECT_EQ(res.value().save_file_extension, "mycoop2");
    EXPECT_EQ(res.value().mod_language_override, "pt_br");
}

}  // namespace
}  // namespace tetherless::core
