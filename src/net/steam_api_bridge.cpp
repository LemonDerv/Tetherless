#include "net/steam_api_bridge.hpp"

#include <algorithm>
#include <array>

namespace tetherless::net {

namespace {

using GetHSteamPipeFn = int32_t(__cdecl*)();
using GetHSteamUserFn = int32_t(__cdecl*)();
using FindOrCreateUserInterfaceFn = void*(__cdecl*)(int32_t h_user, const char* version);

constexpr int max_lobby_members_cap = 64;

template <typename Fn>
Fn resolve_steam_export(HMODULE mod, const char* name) noexcept {
    return reinterpret_cast<Fn>(GetProcAddress(mod, name));
}

}  // namespace

LiveSteamApiBackend::BoundExports LiveSteamApiBackend::snapshot_exports() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return exports_;
}

bool LiveSteamApiBackend::try_bind() {
    if (is_ready()) {
        return true;
    }

    const HMODULE steam_mod = GetModuleHandleW(L"steam_api64.dll");
    if (steam_mod == nullptr) {
        return false;
    }

    const auto get_pipe = resolve_steam_export<GetHSteamPipeFn>(steam_mod, "SteamAPI_GetHSteamPipe");
    const auto get_user = resolve_steam_export<GetHSteamUserFn>(steam_mod, "SteamAPI_GetHSteamUser");
    const auto find_iface = resolve_steam_export<FindOrCreateUserInterfaceFn>(
        steam_mod, "SteamInternal_FindOrCreateUserInterface");

    if (get_pipe == nullptr || get_user == nullptr || find_iface == nullptr) {
        logger_.warning("SteamBridge", "steam_api64.dll missing expected SteamAPI exports");
        return false;
    }

    const int32_t pipe = get_pipe();
    const int32_t user = get_user();
    if (pipe == 0 || user == 0) {
        return false;
    }

    BoundExports resolved{};
    resolved.steam_user = find_iface(user, "SteamUser021");
    resolved.steam_friends = find_iface(user, "SteamFriends017");
    resolved.steam_matchmaking = find_iface(user, "SteamMatchMaking009");
    resolved.steam_networking = find_iface(user, "SteamNetworking006");

    resolved.get_steam_id = resolve_steam_export<decltype(resolved.get_steam_id)>(
        steam_mod, "SteamAPI_ISteamUser_GetSteamID");
    resolved.get_persona_name = resolve_steam_export<decltype(resolved.get_persona_name)>(
        steam_mod, "SteamAPI_ISteamFriends_GetPersonaName");
    resolved.get_friend_persona_name = resolve_steam_export<decltype(resolved.get_friend_persona_name)>(
        steam_mod, "SteamAPI_ISteamFriends_GetFriendPersonaName");
    resolved.set_lobby_data = resolve_steam_export<decltype(resolved.set_lobby_data)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_SetLobbyData");
    resolved.leave_lobby = resolve_steam_export<decltype(resolved.leave_lobby)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_LeaveLobby");
    resolved.get_num_lobby_members = resolve_steam_export<decltype(resolved.get_num_lobby_members)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_GetNumLobbyMembers");
    resolved.get_lobby_member_by_index = resolve_steam_export<decltype(resolved.get_lobby_member_by_index)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_GetLobbyMemberByIndex");
    resolved.get_lobby_owner = resolve_steam_export<decltype(resolved.get_lobby_owner)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_GetLobbyOwner");
    resolved.send_p2p = resolve_steam_export<decltype(resolved.send_p2p)>(
        steam_mod, "SteamAPI_ISteamNetworking_SendP2PPacket");
    resolved.is_p2p_available = resolve_steam_export<decltype(resolved.is_p2p_available)>(
        steam_mod, "SteamAPI_ISteamNetworking_IsP2PPacketAvailable");
    resolved.read_p2p = resolve_steam_export<decltype(resolved.read_p2p)>(
        steam_mod, "SteamAPI_ISteamNetworking_ReadP2PPacket");

    if (resolved.steam_user == nullptr ||
        resolved.steam_matchmaking == nullptr ||
        resolved.steam_networking == nullptr ||
        resolved.send_p2p == nullptr ||
        resolved.is_p2p_available == nullptr ||
        resolved.read_p2p == nullptr) {
        logger_.warning("SteamBridge", "Failed to bind required Steamworks flat exports");
        return false;
    }

    resolved.bound = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        exports_ = resolved;
    }
    logger_.info("SteamBridge", "Bound live Steamworks flat exports from steam_api64.dll");
    return true;
}

bool LiveSteamApiBackend::is_ready() const {
    return snapshot_exports().bound;
}

uint64_t LiveSteamApiBackend::local_steam_id() const {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_user == nullptr || ex.get_steam_id == nullptr) {
        return 0;
    }
    return ex.get_steam_id(ex.steam_user);
}

std::string LiveSteamApiBackend::local_persona_name() const {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_friends == nullptr || ex.get_persona_name == nullptr) {
        return "Tarnished";
    }
    const char* name = ex.get_persona_name(ex.steam_friends);
    return (name != nullptr && name[0] != '\0') ? std::string(name) : "Tarnished";
}

core::Result<uint64_t> LiveSteamApiBackend::create_lobby(uint32_t /*max_members*/) {
    return core::Result<uint64_t>::err("Live async Steam lobby creation requires SteamCallback pump (Milestone 3)");
}

bool LiveSteamApiBackend::set_lobby_data(
    uint64_t lobby_id, std::string_view key, std::string_view value) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.set_lobby_data == nullptr) {
        return false;
    }
    const std::string key_z(key);
    const std::string val_z(value);
    return ex.set_lobby_data(ex.steam_matchmaking, lobby_id, key_z.c_str(), val_z.c_str());
}

core::Result<std::vector<uint64_t>> LiveSteamApiBackend::find_matching_lobbies(
    std::string_view /*password_token*/) {
    return core::Result<std::vector<uint64_t>>::err(
        "Live async Steam lobby search requires SteamCallback pump (Milestone 3)");
}

bool LiveSteamApiBackend::join_lobby(uint64_t /*lobby_id*/) {
    return false;
}

void LiveSteamApiBackend::leave_lobby(uint64_t lobby_id) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.leave_lobby == nullptr || lobby_id == 0) {
        return;
    }
    ex.leave_lobby(ex.steam_matchmaking, lobby_id);
}

std::vector<LobbyMember> LiveSteamApiBackend::list_lobby_members(uint64_t lobby_id) const {
    std::vector<LobbyMember> out;
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || lobby_id == 0 ||
        ex.get_num_lobby_members == nullptr || ex.get_lobby_member_by_index == nullptr ||
        ex.get_lobby_owner == nullptr) {
        return out;
    }

    const int raw_count = ex.get_num_lobby_members(ex.steam_matchmaking, lobby_id);
    if (raw_count <= 0) {
        return out;
    }
    const int count = std::min(raw_count, max_lobby_members_cap);
    const uint64_t owner = ex.get_lobby_owner(ex.steam_matchmaking, lobby_id);

    out.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const uint64_t id = ex.get_lobby_member_by_index(ex.steam_matchmaking, lobby_id, i);
        LobbyMember member{};
        member.steam_id = id;
        member.is_owner = (id == owner);
        if (ex.get_friend_persona_name != nullptr && ex.steam_friends != nullptr) {
            const char* n = ex.get_friend_persona_name(ex.steam_friends, id);
            member.display_name = (n != nullptr) ? std::string(n) : "Wanderer";
        }
        out.push_back(std::move(member));
    }
    return out;
}

bool LiveSteamApiBackend::send_p2p_packet(
    uint64_t peer_steam_id,
    std::span<const uint8_t> bytes,
    bool reliable,
    int steam_channel) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_networking == nullptr || ex.send_p2p == nullptr ||
        bytes.empty() || bytes.size() > wire_header_size + max_single_packet_payload) {
        return false;
    }
    // EP2PSend: 0 = Unreliable, 2 = Reliable
    const int send_type = reliable ? 2 : 0;
    return ex.send_p2p(
        ex.steam_networking, peer_steam_id, bytes.data(), static_cast<uint32_t>(bytes.size()), send_type, steam_channel);
}

bool LiveSteamApiBackend::read_p2p_packet(
    int steam_channel,
    uint64_t& out_sender_steam_id,
    std::vector<uint8_t>& out_bytes) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_networking == nullptr ||
        ex.is_p2p_available == nullptr || ex.read_p2p == nullptr) {
        return false;
    }

    uint32_t msg_size{0};
    if (!ex.is_p2p_available(ex.steam_networking, &msg_size, steam_channel) || msg_size == 0) {
        return false;
    }
    if (msg_size > wire_header_size + max_single_packet_payload) {
        // Drain oversized packet using a fixed small stack buffer (never allocate untrusted msg_size).
        std::array<uint8_t, 256> discard{};
        uint32_t discarded{0};
        uint64_t dummy_sender{0};
        (void)ex.read_p2p(
            ex.steam_networking, discard.data(), static_cast<uint32_t>(discard.size()),
            &discarded, &dummy_sender, steam_channel);
        return false;
    }

    out_bytes.resize(msg_size);
    uint32_t bytes_read{0};
    uint64_t sender{0};
    if (!ex.read_p2p(ex.steam_networking, out_bytes.data(), msg_size, &bytes_read, &sender, steam_channel) ||
        bytes_read > out_bytes.size()) {
        out_bytes.clear();
        return false;
    }
    out_bytes.resize(bytes_read);
    out_sender_steam_id = sender;
    return true;
}

}  // namespace tetherless::net
