#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "features/save_isolation.hpp"

namespace tetherless::features {
namespace {

TEST(SaveIsolationTest, FormatsValidExtensionsAndRejectsUnsafeInputs) {
    const auto ok_tl2 = format_wide_save_extension("tl2");
    ASSERT_TRUE(ok_tl2.is_ok());
    EXPECT_EQ(ok_tl2.value(), L".tl2");

    const auto ok_co2 = format_wide_save_extension("co2");
    ASSERT_TRUE(ok_co2.is_ok());
    EXPECT_EQ(ok_co2.value(), L".co2");

    EXPECT_TRUE(format_wide_save_extension("").is_err());
    EXPECT_TRUE(format_wide_save_extension("../sl2").is_err());
    EXPECT_TRUE(format_wide_save_extension("bad.ext").is_err());
    EXPECT_TRUE(format_wide_save_extension(std::string(121, 'a')).is_err());
}

TEST(SaveIsolationTest, LocatesAndVerifiesSl2SiteInSyntheticPe64) {
    std::vector<uint8_t> img(0x3000, 0U);
    auto write = [&](std::size_t off, const auto& pod) {
        std::memcpy(img.data() + off, &pod, sizeof(pod));
    };

    const uintptr_t base = 0x140000000ULL;
    write(0x00, uint16_t{0x5A4D});
    write(0x3C, uint32_t{0x80});
    write(0x80, uint32_t{0x00004550});
    write(0x86, uint16_t{2});
    write(0x94, uint16_t{0xF0});
    write(0x98, uint16_t{0x020B});
    write(0xB0, static_cast<uint64_t>(base));

    const std::size_t sec0 = 0x80 + 24 + 0xF0;
    std::memcpy(img.data() + sec0, ".text", 5);
    write(sec0 + 8, uint32_t{0x1000});
    write(sec0 + 12, uint32_t{0x1000});
    write(sec0 + 16, uint32_t{0x1000});
    write(sec0 + 20, uint32_t{0x1000});

    const std::size_t sec1 = sec0 + 40;
    std::memcpy(img.data() + sec1, ".rdata", 6);
    write(sec1 + 8, uint32_t{0x1000});
    write(sec1 + 12, uint32_t{0x2000});
    write(sec1 + 16, uint32_t{0x1000});
    write(sec1 + 20, uint32_t{0x2000});

    // Place UTF-16LE L".sl2\0" at RVA 0x2400
    const uint8_t sl2[] = {0x2E, 0x00, 0x73, 0x00, 0x6C, 0x00, 0x32, 0x00, 0x00, 0x00};
    std::memcpy(img.data() + 0x2400, sl2, sizeof(sl2));

    // Place `mov r8d, 4; lea rdx, [rip+disp]; mov rcx, rdi; call ...` at RVA 0x1100
    // Next IP after LEA is 0x110D -> disp = 0x2400 - 0x110D = 0x12F3
    const uint8_t code[] = {
        0x41, 0xB8, 0x04, 0x00, 0x00, 0x00,
        0x48, 0x8D, 0x15, 0xF3, 0x12, 0x00, 0x00,
        0x48, 0x8B, 0xCF,
        0xE8, 0x00, 0x00, 0x00, 0x00,
    };
    std::memcpy(img.data() + 0x1100, code, sizeof(code));

    const auto pe = game::parse_pe64_image(img, base, game::ImageLayout::mapped_memory);
    ASSERT_TRUE(pe.is_ok());

    const auto site = locate_sl2_append_site(pe.value());
    ASSERT_TRUE(site.is_ok()) << site.error();
    EXPECT_EQ(site.value().patch_site_rva, 0x110DU);
    EXPECT_EQ(site.value().patch_site_va, base + 0x110DULL);
    EXPECT_EQ(site.value().sl2_string_rva, 0x2400U);
}

TEST(SaveIsolationTest, LocatesRealSl2AppendSiteInInstalledEldenRing) {
    const std::filesystem::path er_exe =
        R"(C:\Program Files (x86)\Steam\steamapps\common\ELDEN RING\Game\eldenring.exe)";
    if (!std::filesystem::exists(er_exe)) {
        GTEST_SKIP() << "Local eldenring.exe not present";
    }

    std::ifstream f(er_exe, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(f.is_open());
    const auto sz = static_cast<std::size_t>(f.tellg());
    f.seekg(0);
    std::vector<uint8_t> bytes(sz);
    ASSERT_TRUE(f.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(sz)));

    const auto pe = game::parse_pe64_image(bytes, 0, game::ImageLayout::raw_file);
    ASSERT_TRUE(pe.is_ok()) << pe.error();

    const auto site = locate_sl2_append_site(pe.value());
    ASSERT_TRUE(site.is_ok()) << site.error();
    EXPECT_GT(site.value().patch_site_rva, 0U);
    EXPECT_GT(site.value().sl2_string_rva, 0U);
}

}  // namespace
}  // namespace tetherless::features
