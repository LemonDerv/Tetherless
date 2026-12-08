#include "game/rtti_resolver.hpp"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

namespace tetherless::net {
namespace {

uint32_t read_u32(std::span<const uint8_t> bytes, std::size_t off) {
    uint32_t v = 0;
    std::memcpy(&v, bytes.data() + off, sizeof(v));
    return v;
}

TEST(SteamExportsTest, EldenRingSteamApiExportsAllRequiredFlatFunctions) {
    const std::filesystem::path steam_dll =
        R"(C:\Program Files (x86)\Steam\steamapps\common\ELDEN RING\Game\steam_api64.dll)";
    if (!std::filesystem::exists(steam_dll)) {
        GTEST_SKIP() << "steam_api64.dll not installed at default Steam path";
    }

    std::ifstream in(steam_dll, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(in.is_open());
    const auto size = static_cast<std::size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(size);
    ASSERT_TRUE(in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)));

    auto pe_res = game::parse_pe64_image(bytes, 0x180000000ULL, game::ImageLayout::raw_file);
    ASSERT_TRUE(pe_res) << pe_res.error();
    const auto& pe = pe_res.value();

    // Locate PE64 Export Directory (DataDirectory[0] at OptionalHeader + 112)
    const uint32_t e_lfanew = read_u32(bytes, 0x3C);
    const std::size_t exp_dir_entry_off = static_cast<std::size_t>(e_lfanew) + 24 + 112;
    ASSERT_LE(exp_dir_entry_off + 8, bytes.size());
    const uint32_t exp_rva = read_u32(bytes, exp_dir_entry_off);
    ASSERT_GT(exp_rva, 0U);

    const auto exp_off_opt = pe.rva_to_offset(exp_rva);
    ASSERT_TRUE(exp_off_opt.has_value());
    const std::size_t exp_off = *exp_off_opt;
    ASSERT_LE(exp_off + 40, bytes.size());

    const uint32_t num_names = read_u32(bytes, exp_off + 24);
    const uint32_t names_rva = read_u32(bytes, exp_off + 32);
    const auto names_off_opt = pe.rva_to_offset(names_rva);
    ASSERT_TRUE(names_off_opt.has_value());

    std::unordered_set<std::string> exported_names;
    exported_names.reserve(num_names);
    for (uint32_t i = 0; i < num_names; ++i) {
        const std::size_t rva_slot = *names_off_opt + static_cast<std::size_t>(i) * 4;
        ASSERT_LE(rva_slot + 4, bytes.size());
        const uint32_t name_rva = read_u32(bytes, rva_slot);
        const auto name_off_opt = pe.rva_to_offset(name_rva);
        if (!name_off_opt || *name_off_opt >= bytes.size()) {
            continue;
        }
        const char* str_ptr = reinterpret_cast<const char*>(bytes.data() + *name_off_opt);
        const std::size_t max_len = bytes.size() - *name_off_opt;
        const std::size_t len = ::strnlen(str_ptr, max_len);
        exported_names.emplace(str_ptr, len);
    }

    const std::vector<std::string> required = {
        "SteamAPI_GetHSteamPipe",
        "SteamAPI_GetHSteamUser",
        "SteamInternal_FindOrCreateUserInterface",
        "SteamAPI_ISteamUser_GetSteamID",
        "SteamAPI_ISteamFriends_GetPersonaName",
        "SteamAPI_ISteamFriends_GetFriendPersonaName",
        "SteamAPI_ISteamMatchmaking_CreateLobby",
        "SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter",
        "SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter",
        "SteamAPI_ISteamMatchmaking_RequestLobbyList",
        "SteamAPI_ISteamMatchmaking_GetLobbyByIndex",
        "SteamAPI_ISteamMatchmaking_JoinLobby",
        "SteamAPI_ISteamMatchmaking_SetLobbyData",
        "SteamAPI_ISteamMatchmaking_LeaveLobby",
        "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers",
        "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex",
        "SteamAPI_ISteamMatchmaking_GetLobbyOwner",
        "SteamAPI_ISteamNetworking_SendP2PPacket",
        "SteamAPI_ISteamNetworking_IsP2PPacketAvailable",
        "SteamAPI_ISteamNetworking_ReadP2PPacket",
        "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser",
        "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser",
        "SteamAPI_ISteamUtils_IsAPICallCompleted",
        "SteamAPI_ISteamUtils_GetAPICallResult",
    };

    for (const auto& sym : required) {
        EXPECT_TRUE(exported_names.contains(sym)) << "Missing required steam_api64.dll export: " << sym;
    }
}

}  // namespace
}  // namespace tetherless::net
