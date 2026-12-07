#include <gtest/gtest.h>

#include <vector>

#include "game/scanner.hpp"

namespace tetherless::game {
namespace {

TEST(ScannerTest, ParsesAndFindsPatternWithWildcards) {
    const std::vector<uint8_t> code{
        0x90, 0x90,
        0x48, 0x8B, 0x05, 0x10, 0x00, 0x00, 0x00,  // mov rax, [rip + 0x10] at offset 2
        0x48, 0x85, 0xC0,
        0xE8, 0x20, 0x00, 0x00, 0x00               // call rip + 0x20 at offset 12
    };

    const SignatureSpec mov_spec{
        "WorldChrMan",
        "48 8B 05 ? ? ? ? 48 85 C0",
        "",
        0,
        ResolveMode::rip_rel32_7,
    };
    const auto mov_res = resolve_signature(code, 0x140000000ULL, mov_spec);
    ASSERT_TRUE(mov_res.is_ok()) << mov_res.error();
    EXPECT_EQ(mov_res.value(), 0x140000000ULL + 2 + 7 + 0x10);

    const SignatureSpec call_spec{
        "InitFn",
        "FF FF FF",                 // primary misses -> exercises fallback
        "48 85 C0 E8 ?? ?? ?? ??",
        3,
        ResolveMode::rip_rel32_5,
    };
    const auto call_res = resolve_signature(code, 0x140000000ULL, call_spec);
    ASSERT_TRUE(call_res.is_ok()) << call_res.error();
    EXPECT_EQ(call_res.value(), 0x140000000ULL + 12 + 5 + 0x20);
}

TEST(ScannerTest, RejectsMalformedPatternsAndOutOfBoundsReads) {
    EXPECT_TRUE(parse_aob_pattern("").is_err());
    EXPECT_TRUE(parse_aob_pattern("48 ZZ 05").is_err());

    const std::vector<uint8_t> short_buf{0xE8, 0x01};
    const SignatureSpec bad_spec{"TruncatedCall", "E8 01", "", 0, ResolveMode::rip_rel32_5};
    EXPECT_TRUE(resolve_signature(short_buf, 0x140000000ULL, bad_spec).is_err());
}

}  // namespace
}  // namespace tetherless::game
