#include <gtest/gtest.h>

#include <filesystem>

#include "core/locale.hpp"
#include "test_config.hpp"

namespace tetherless::core {
namespace {

TEST(LocaleTest, LoadsShippedEnglishJsonAndFormatsPlaceholders) {
    const auto path = std::filesystem::path(test_config::workspace_root) / "SeamlessCoop" / "locale" / "english.json";
    if (!std::filesystem::exists(path)) {
        GTEST_SKIP() << "Workspace locale/english.json not present";
    }

    const auto res = LocaleTable::load_file(path);
    ASSERT_TRUE(res.is_ok()) << res.error();
    EXPECT_GT(res.value().size(), 80U);
    EXPECT_EQ(res.value().get("MODGOODSNAME_HOSTINGITEM"), "Tiny Great Pot");
    EXPECT_EQ(res.value().format("YKNX3_PLAYERJOIN", {"Tarnished"}), "Wanderer Tarnished has joined");
}

TEST(LocaleTest, MissingKeyReturnsFallbackWithoutAbort) {
    const auto res = LocaleTable::parse_json(R"({"HELLO": "Hi {}"})");
    ASSERT_TRUE(res.is_ok());
    EXPECT_EQ(res.value().get("NON_EXISTENT"), "[MISSING:NON_EXISTENT]");
    EXPECT_EQ(res.value().format("HELLO", {"Alice"}), "Hi Alice");
}

TEST(LocaleTest, RejectsNonObjectOrNonStringValues) {
    EXPECT_TRUE(LocaleTable::parse_json("[1, 2, 3]").is_err());
    EXPECT_TRUE(LocaleTable::parse_json(R"({"KEY": 123})").is_err());
}

}  // namespace
}  // namespace tetherless::core
