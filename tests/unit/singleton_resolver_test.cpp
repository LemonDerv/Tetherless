#include "game/singleton_resolver.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include <gtest/gtest.h>

namespace tetherless::game {
namespace {

void write_u16(std::vector<uint8_t>& buf, std::size_t off, uint16_t v) {
    std::memcpy(buf.data() + off, &v, sizeof(v));
}

void write_u32(std::vector<uint8_t>& buf, std::size_t off, uint32_t v) {
    std::memcpy(buf.data() + off, &v, sizeof(v));
}

void write_i32(std::vector<uint8_t>& buf, std::size_t off, int32_t v) {
    std::memcpy(buf.data() + off, &v, sizeof(v));
}

std::vector<uint8_t> build_synthetic_ctor_pe(uint8_t mov_rex, uint8_t mov_modrm, uint32_t& out_vtable_rva) {
    // Minimal raw PE64 with .text at RVA 0x1000 (file 0x400), .rdata at RVA 0x2000 (file 0x800).
    std::vector<uint8_t> img(0x1000, 0);
    img[0] = 'M';
    img[1] = 'Z';
    write_u32(img, 0x3C, 0x80);

    const std::size_t pe_off = 0x80;
    img[pe_off] = 'P';
    img[pe_off + 1] = 'E';
    write_u16(img, pe_off + 4, 0x8664);   // AMD64
    write_u16(img, pe_off + 6, 2);        // 2 sections
    write_u16(img, pe_off + 20, 0xF0);    // OptionalHeader64 size
    write_u16(img, pe_off + 24, 0x20B);   // PE32+

    const std::size_t sec0 = pe_off + 24 + 0xF0;
    std::memcpy(img.data() + sec0, ".text", 5);
    write_u32(img, sec0 + 8, 0x400);   // VirtualSize
    write_u32(img, sec0 + 12, 0x1000); // VirtualAddress
    write_u32(img, sec0 + 16, 0x400);  // SizeOfRawData
    write_u32(img, sec0 + 20, 0x400);  // PointerToRawData

    const std::size_t sec1 = sec0 + 40;
    std::memcpy(img.data() + sec1, ".rdata", 6);
    write_u32(img, sec1 + 8, 0x400);
    write_u32(img, sec1 + 12, 0x2000);
    write_u32(img, sec1 + 16, 0x400);
    write_u32(img, sec1 + 20, 0x800);

    out_vtable_rva = 0x2100;
    // Place `lea rax, [rip + disp32]` at .text+0x20 (RVA 0x1020)
    const std::size_t code_off = 0x420;
    const uint32_t lea_rva = 0x1020;
    const int32_t disp = static_cast<int32_t>(out_vtable_rva - (lea_rva + 7));
    img[code_off] = 0x48;
    img[code_off + 1] = 0x8D;
    img[code_off + 2] = 0x05;  // lea rax, [rip+disp32]
    write_i32(img, code_off + 3, disp);
    img[code_off + 7] = mov_rex;
    img[code_off + 8] = 0x89;
    img[code_off + 9] = mov_modrm;

    return img;
}

TEST(SingletonResolverTest, DecodesThisRegisterAcrossCommonRegisters) {
    struct Case {
        uint8_t mov_rex;
        uint8_t mov_modrm;
        CaptureRegister expected;
    };
    const std::vector<Case> cases = {
        {0x48, 0x01, CaptureRegister::rcx},  // mov [rcx], rax
        {0x48, 0x03, CaptureRegister::rbx},  // mov [rbx], rax
        {0x48, 0x07, CaptureRegister::rdi},  // mov [rdi], rax
        {0x49, 0x06, CaptureRegister::r14},  // mov [r14], rax
    };

    for (const auto& c : cases) {
        uint32_t vt_rva = 0;
        auto img = build_synthetic_ctor_pe(c.mov_rex, c.mov_modrm, vt_rva);
        auto pe = parse_pe64_image(img, 0x140000000ULL, ImageLayout::raw_file);
        ASSERT_TRUE(pe) << pe.error();

        ResolvedVTable vt{};
        vt.rtti_name = ".?AVTestManager@@";
        vt.vtable_rva = vt_rva;
        vt.vtable_va = 0x140000000ULL + vt_rva;

        auto site = find_constructor_capture_site(pe.value(), vt);
        ASSERT_TRUE(site) << site.error();
        EXPECT_EQ(site.value().hook_rva, 0x1020U);
        EXPECT_EQ(site.value().hook_va, 0x140001020ULL);
        EXPECT_EQ(site.value().this_register, c.expected);
    }
}

TEST(SingletonResolverTest, IgnoresNonDirectStoreInstructions) {
    uint32_t vt_rva = 0;
    // 48 89 44 24 40 -> mod=01, rm=4 (SIB stack store), must be skipped.
    auto img = build_synthetic_ctor_pe(0x48, 0x44, vt_rva);
    auto pe = parse_pe64_image(img, 0x140000000ULL, ImageLayout::raw_file);
    ASSERT_TRUE(pe);

    ResolvedVTable vt{};
    vt.rtti_name = ".?AVStackOnly@@";
    vt.vtable_rva = vt_rva;
    vt.vtable_va = 0x140000000ULL + vt_rva;

    auto site = find_constructor_capture_site(pe.value(), vt);
    EXPECT_FALSE(static_cast<bool>(site));
}

TEST(SingletonResolverTest, RegistryPublishesReadsAndClearsLockFree) {
    SingletonRegistry reg;
    EXPECT_EQ(reg.captured_count(), 0U);
    EXPECT_EQ(reg.get(SingletonId::session_manager), 0U);

    reg.publish(SingletonId::session_manager, 0x1122334455ULL);
    reg.publish(SingletonId::world_chr_man, 0xAABBCCDDEEULL);
    EXPECT_EQ(reg.captured_count(), 2U);
    EXPECT_EQ(reg.get(SingletonId::session_manager), 0x1122334455ULL);
    EXPECT_EQ(reg.get(SingletonId::world_chr_man), 0xAABBCCDDEEULL);

    reg.clear_all();
    EXPECT_EQ(reg.captured_count(), 0U);
    EXPECT_EQ(reg.get(SingletonId::session_manager), 0U);
}

TEST(SingletonResolverTest, ResolvesLiveEldenRingConstructorsWhenInstalled) {
    const std::filesystem::path game_path =
        R"(C:\Program Files (x86)\Steam\steamapps\common\ELDEN RING\Game\eldenring.exe)";
    if (!std::filesystem::exists(game_path)) {
        GTEST_SKIP() << "eldenring.exe not installed at default Steam path";
    }

    std::ifstream in(game_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(in.is_open());
    const auto size = static_cast<std::size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(size);
    ASSERT_TRUE(in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)));

    auto pe = parse_pe64_image(bytes, 0x140000000ULL, ImageLayout::raw_file);
    ASSERT_TRUE(pe) << pe.error();

    const std::vector<const char*> targets = {
        ".?AVMTInternalThreadSteamSocketManager@DLNW3D@@",
        ".?AVCSSessionManagerImp@CS@@",
        ".?AVCSFD4VirtualMemoryFlag@CS@@",
        ".?AVWorldChrManImp@CS@@",
        ".?AVCSRegulationManagerImp@CS@@",
        ".?AVSoloParamRepositoryImp@CS@@",
    };

    for (const char* rtti : targets) {
        auto vt = resolve_rtti_vtable(pe.value(), rtti);
        ASSERT_TRUE(vt) << rtti << ": " << vt.error();
        const auto all_sites = find_all_constructor_capture_sites(pe.value(), vt.value());
        ASSERT_EQ(all_sites.size(), 1U) << rtti << " should match exactly 1 constructor (destructors filtered out)";
        EXPECT_TRUE(all_sites[0].is_post_construction) << rtti;
        EXPECT_EQ(all_sites[0].this_register, CaptureRegister::rax) << rtti;
        EXPECT_GT(all_sites[0].hook_rva, 0x1000U) << rtti;
    }
}

}  // namespace
}  // namespace tetherless::game
