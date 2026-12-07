#include <gtest/gtest.h>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include "game/rtti_resolver.hpp"

namespace tetherless::game {
namespace {

std::vector<uint8_t> build_synthetic_pe64_with_rtti(
    uintptr_t image_base,
    std::string_view rtti_name,
    uintptr_t slot0_va,
    uintptr_t slot1_va) {
    std::vector<uint8_t> img(0x4000, 0U);
    auto write = [&](std::size_t off, const auto& pod) {
        std::memcpy(img.data() + off, &pod, sizeof(pod));
    };

    // DOS header
    write(0x00, uint16_t{0x5A4D});
    write(0x3C, uint32_t{0x80});

    // PE32+ header
    write(0x80, uint32_t{0x00004550});
    write(0x86, uint16_t{2});       // NumberOfSections = 2 (.text, .rdata)
    write(0x94, uint16_t{0xF0});    // SizeOfOptionalHeader
    write(0x98, uint16_t{0x020B});  // PE32+
    write(0xB0, static_cast<uint64_t>(image_base));

    // Section 0: .text at RVA 0x1000, size 0x1000
    const std::size_t sec0 = 0x80 + 24 + 0xF0;
    std::memcpy(img.data() + sec0, ".text", 5);
    write(sec0 + 8, uint32_t{0x1000});
    write(sec0 + 12, uint32_t{0x1000});
    write(sec0 + 16, uint32_t{0x1000});
    write(sec0 + 20, uint32_t{0x1000});

    // Section 1: .rdata at RVA 0x2000, size 0x2000
    const std::size_t sec1 = sec0 + 40;
    std::memcpy(img.data() + sec1, ".rdata", 6);
    write(sec1 + 8, uint32_t{0x2000});
    write(sec1 + 12, uint32_t{0x2000});
    write(sec1 + 16, uint32_t{0x2000});
    write(sec1 + 20, uint32_t{0x2000});

    // TypeDescriptor at RVA 0x2100 (name at 0x2110)
    const uint32_t td_rva = 0x2100;
    std::memcpy(img.data() + td_rva + 0x10, rtti_name.data(), rtti_name.size());

    // CompleteObjectLocator at RVA 0x2200
    const uint32_t col_rva = 0x2200;
    write(col_rva + 0, uint32_t{1});       // signature = 1 (x64)
    write(col_rva + 4, uint32_t{0});       // offset
    write(col_rva + 8, uint32_t{0});       // cdOffset
    write(col_rva + 12, td_rva);           // pTypeDescriptor RVA

    // VTable metadata pointer at RVA 0x2300, slot 0 at 0x2308
    const uint64_t col_va = static_cast<uint64_t>(image_base + col_rva);
    write(0x2300, col_va);
    write(0x2308, static_cast<uint64_t>(slot0_va));
    write(0x2310, static_cast<uint64_t>(slot1_va));

    return img;
}

TEST(RttiResolverTest, ResolvesSyntheticPe64VTableAndSlots) {
    const uintptr_t base = 0x140000000ULL;
    const auto img = build_synthetic_pe64_with_rtti(
        base, ".?AVFakeManager@CS@@", base + 0x1100, base + 0x1200);

    const auto pe = parse_pe64_image(img, base, ImageLayout::mapped_memory);
    ASSERT_TRUE(pe.is_ok()) << pe.error();

    const auto vt = resolve_rtti_vtable(pe.value(), ".?AVFakeManager@CS@@");
    ASSERT_TRUE(vt.is_ok()) << vt.error();
    EXPECT_EQ(vt.value().vtable_rva, 0x2308U);
    EXPECT_EQ(vt.value().vtable_va, base + 0x2308ULL);
    ASSERT_EQ(vt.value().slots.size(), 2U);
    EXPECT_EQ(vt.value().slots[0], base + 0x1100);
    EXPECT_EQ(vt.value().slots[1], base + 0x1200);
}

TEST(RttiResolverTest, ResolvesLiveEldenRingVTablesWhenInstalled) {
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

    const auto pe = parse_pe64_image(bytes, 0, ImageLayout::raw_file);
    ASSERT_TRUE(pe.is_ok()) << pe.error();

    for (std::string_view rtti : {
             ".?AVMTInternalThreadSteamSocketManager@DLNW3D@@",
             ".?AVSteamConnectionManager@DLNW3D@@",
             ".?AVCSSessionManagerImp@CS@@",
             ".?AVCSEventFlagMan@CS@@",
             ".?AVWorldChrManImp@CS@@",
             ".?AVCSRegulationManagerImp@CS@@",
         }) {
        const auto vt = resolve_rtti_vtable(pe.value(), rtti);
        ASSERT_TRUE(vt.is_ok()) << rtti << ": " << vt.error();
        EXPECT_FALSE(vt.value().slots.empty()) << rtti;
    }
}

}  // namespace
}  // namespace tetherless::game
