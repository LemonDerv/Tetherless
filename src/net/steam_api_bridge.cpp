#include "net/steam_api_bridge.hpp"

#include <algorithm>
#include <array>
#include <chrono>

namespace tetherless::net {

namespace {

using GetHSteamPipeFn = int32_t(__cdecl*)();
using GetHSteamUserFn = int32_t(__cdecl*)();
using FindOrCreateUserInterfaceFn = void*(__cdecl*)(int32_t h_user, const char* version);

constexpr int max_lobby_members_cap = 64;
constexpr uint32_t default_api_call_timeout_ms = 5000;

// Steamworks x64 callback structs (8-byte packed on Windows x64, matching steam_api64.dll)
#pragma pack(push, 8)
struct SteamLobbyCreatedResult {
    int32_t result{0};  // EResult: 1 == k_EResultOK
    uint64_t lobby_id{0};
};
struct SteamLobbyMatchListResult {
    uint32_t lobbies_matching{0};
};
struct SteamLobbyEnterResult {
    uint64_t lobby_id{0};
    uint32_t chat_permissions{0};
    bool locked{false};
    uint32_t chat_room_enter_response{0};  // 1 == k_EChatRoomEnterResponseSuccess
};
#pragma pack(pop)

static_assert(sizeof(SteamLobbyCreatedResult) == 16, "Steamworks LobbyCreated_t x64 layout mismatch");
static_assert(sizeof(SteamLobbyMatchListResult) == 4, "Steamworks LobbyMatchList_t x64 layout mismatch");
static_assert(sizeof(SteamLobbyEnterResult) == 24, "Steamworks LobbyEnter_t x64 layout mismatch");

constexpr int callback_id_lobby_enter = 504;
constexpr int callback_id_lobby_match_list = 510;
constexpr int callback_id_lobby_created = 513;

constexpr int lobby_type_public = 2;              // k_ELobbyTypePublic (filtered by password hash)
constexpr int lobby_comparison_equal = 0;         // k_ELobbyComparisonEqual
constexpr int lobby_distance_worldwide = 3;       // k_ELobbyDistanceFilterWorldwide

template <typename Fn>
Fn resolve_steam_export(HMODULE mod, const char* name) noexcept {
    return reinterpret_cast<Fn>(GetProcAddress(mod, name));
}

}  // namespace

LiveSteamApiBackend::BoundExports LiveSteamApiBackend::snapshot_exports() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return exports_;
}

template <typename TResult>
core::Result<TResult> LiveSteamApiBackend::await_api_call(
    const BoundExports& ex,
    uint64_t api_call,
    int expected_callback_id,
    uint32_t timeout_ms) const {
    if (api_call == 0 || ex.steam_utils == nullptr ||
        ex.is_api_call_completed == nullptr || ex.get_api_call_result == nullptr) {
        return core::Result<TResult>::err("Invalid SteamAPICall handle or SteamUtils interface");
    }

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    bool failed = false;
    while (!ex.is_api_call_completed(ex.steam_utils, api_call, &failed)) {
        if (failed) {
            return core::Result<TResult>::err("Steam API call reported failure");
        }
        if (stop_requested_.load(std::memory_order_acquire)) {
            return core::Result<TResult>::err("Steam API call cancelled during shutdown");
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return core::Result<TResult>::err("Steam API call timed out");
        }
        Sleep(10);
    }

    if (failed) {
        return core::Result<TResult>::err("Steam API call reported failure");
    }

    TResult result{};
    bool result_failed = false;
    if (!ex.get_api_call_result(
            ex.steam_utils, api_call, &result, static_cast<int>(sizeof(TResult)),
            expected_callback_id, &result_failed) ||
        result_failed) {
        return core::Result<TResult>::err("Steam GetAPICallResult failed");
    }

    return core::Result<TResult>::ok(result);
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
    resolved.steam_utils = find_iface(user, "SteamUtils010");

    resolved.get_steam_id = resolve_steam_export<decltype(resolved.get_steam_id)>(
        steam_mod, "SteamAPI_ISteamUser_GetSteamID");
    resolved.get_persona_name = resolve_steam_export<decltype(resolved.get_persona_name)>(
        steam_mod, "SteamAPI_ISteamFriends_GetPersonaName");
    resolved.get_friend_persona_name = resolve_steam_export<decltype(resolved.get_friend_persona_name)>(
        steam_mod, "SteamAPI_ISteamFriends_GetFriendPersonaName");

    resolved.create_lobby = resolve_steam_export<decltype(resolved.create_lobby)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_CreateLobby");
    resolved.add_lobby_string_filter = resolve_steam_export<decltype(resolved.add_lobby_string_filter)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListStringFilter");
    resolved.add_lobby_distance_filter = resolve_steam_export<decltype(resolved.add_lobby_distance_filter)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_AddRequestLobbyListDistanceFilter");
    resolved.request_lobby_list = resolve_steam_export<decltype(resolved.request_lobby_list)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_RequestLobbyList");
    resolved.get_lobby_by_index = resolve_steam_export<decltype(resolved.get_lobby_by_index)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_GetLobbyByIndex");
    resolved.join_lobby = resolve_steam_export<decltype(resolved.join_lobby)>(
        steam_mod, "SteamAPI_ISteamMatchmaking_JoinLobby");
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
    resolved.accept_p2p = resolve_steam_export<decltype(resolved.accept_p2p)>(
        steam_mod, "SteamAPI_ISteamNetworking_AcceptP2PSessionWithUser");
    resolved.close_p2p = resolve_steam_export<decltype(resolved.close_p2p)>(
        steam_mod, "SteamAPI_ISteamNetworking_CloseP2PSessionWithUser");

    resolved.is_api_call_completed = resolve_steam_export<decltype(resolved.is_api_call_completed)>(
        steam_mod, "SteamAPI_ISteamUtils_IsAPICallCompleted");
    resolved.get_api_call_result = resolve_steam_export<decltype(resolved.get_api_call_result)>(
        steam_mod, "SteamAPI_ISteamUtils_GetAPICallResult");

    if (resolved.steam_user == nullptr ||
        resolved.steam_matchmaking == nullptr ||
        resolved.steam_networking == nullptr ||
        resolved.steam_utils == nullptr ||
        resolved.send_p2p == nullptr ||
        resolved.is_p2p_available == nullptr ||
        resolved.read_p2p == nullptr ||
        resolved.create_lobby == nullptr ||
        resolved.request_lobby_list == nullptr ||
        resolved.join_lobby == nullptr ||
        resolved.is_api_call_completed == nullptr ||
        resolved.get_api_call_result == nullptr) {
        logger_.warning("SteamBridge", "Failed to bind required Steamworks flat exports");
        return false;
    }

    resolved.bound = true;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        exports_ = resolved;
    }
    logger_.info("SteamBridge", "Bound live Steamworks flat exports + SteamUtils010 from steam_api64.dll");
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
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    const char* name = ex.get_persona_name(ex.steam_friends);
    return (name != nullptr && name[0] != '\0') ? std::string(name) : "Tarnished";
}

core::Result<uint64_t> LiveSteamApiBackend::create_lobby(uint32_t max_members) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.create_lobby == nullptr) {
        return core::Result<uint64_t>::err("SteamMatchMaking009 not bound");
    }
    if (max_members < 2U || max_members > static_cast<uint32_t>(max_lobby_members_cap)) {
        return core::Result<uint64_t>::err("Invalid max_members for Steam CreateLobby");
    }

    uint64_t call{0};
    {
        std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
        call = ex.create_lobby(ex.steam_matchmaking, lobby_type_public, static_cast<int>(max_members));
    }
    auto res = await_api_call<SteamLobbyCreatedResult>(
        ex, call, callback_id_lobby_created, default_api_call_timeout_ms);
    if (!res) {
        return core::Result<uint64_t>::err("CreateLobby failed: " + res.error());
    }
    if (res.value().result != 1 || res.value().lobby_id == 0) {
        return core::Result<uint64_t>::err(
            "Steam CreateLobby rejected (EResult=" + std::to_string(res.value().result) + ")");
    }
    return core::Result<uint64_t>::ok(res.value().lobby_id);
}

bool LiveSteamApiBackend::set_lobby_data(
    uint64_t lobby_id, std::string_view key, std::string_view value) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.set_lobby_data == nullptr || lobby_id == 0) {
        return false;
    }
    const std::string key_z(key);
    const std::string val_z(value);
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    return ex.set_lobby_data(ex.steam_matchmaking, lobby_id, key_z.c_str(), val_z.c_str());
}

core::Result<std::vector<uint64_t>> LiveSteamApiBackend::find_matching_lobbies(
    std::string_view password_token) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.request_lobby_list == nullptr ||
        ex.add_lobby_string_filter == nullptr || ex.get_lobby_by_index == nullptr) {
        return core::Result<std::vector<uint64_t>>::err("SteamMatchMaking009 search APIs not bound");
    }

    const std::string proto_key(lobby_key_protocol);
    const std::string pw_key(lobby_key_password_hash);
    const std::string pw_val(password_token);

    uint64_t call{0};
    {
        // Serialize filter registration + RequestLobbyList so concurrent searches cannot interleave.
        std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
        if (ex.add_lobby_distance_filter != nullptr) {
            ex.add_lobby_distance_filter(ex.steam_matchmaking, lobby_distance_worldwide);
        }
        ex.add_lobby_string_filter(ex.steam_matchmaking, proto_key.c_str(), "1", lobby_comparison_equal);
        ex.add_lobby_string_filter(ex.steam_matchmaking, pw_key.c_str(), pw_val.c_str(), lobby_comparison_equal);
        call = ex.request_lobby_list(ex.steam_matchmaking);
    }

    auto res = await_api_call<SteamLobbyMatchListResult>(
        ex, call, callback_id_lobby_match_list, default_api_call_timeout_ms);
    if (!res) {
        return core::Result<std::vector<uint64_t>>::err("RequestLobbyList failed: " + res.error());
    }

    const uint32_t count = std::min<uint32_t>(res.value().lobbies_matching, 50U);
    std::vector<uint64_t> lobbies;
    lobbies.reserve(count);
    {
        std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
        for (uint32_t i = 0; i < count; ++i) {
            const uint64_t id = ex.get_lobby_by_index(ex.steam_matchmaking, static_cast<int>(i));
            if (id != 0) {
                lobbies.push_back(id);
            }
        }
    }
    return core::Result<std::vector<uint64_t>>::ok(std::move(lobbies));
}

bool LiveSteamApiBackend::join_lobby(uint64_t lobby_id) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.join_lobby == nullptr || lobby_id == 0) {
        return false;
    }

    uint64_t call{0};
    {
        std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
        call = ex.join_lobby(ex.steam_matchmaking, lobby_id);
    }
    auto res = await_api_call<SteamLobbyEnterResult>(
        ex, call, callback_id_lobby_enter, default_api_call_timeout_ms);
    if (!res) {
        logger_.warning("SteamBridge", "JoinLobby failed: " + res.error());
        return false;
    }
    return res.value().chat_room_enter_response == 1U && res.value().lobby_id == lobby_id;
}

void LiveSteamApiBackend::leave_lobby(uint64_t lobby_id) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_matchmaking == nullptr || ex.leave_lobby == nullptr || lobby_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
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

    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    const int raw_count = ex.get_num_lobby_members(ex.steam_matchmaking, lobby_id);
    if (raw_count <= 0) {
        return out;
    }
    const int count = std::min(raw_count, max_lobby_members_cap);
    const uint64_t owner = ex.get_lobby_owner(ex.steam_matchmaking, lobby_id);

    out.reserve(static_cast<std::size_t>(count));
    for (int i = 0; i < count; ++i) {
        const uint64_t id = ex.get_lobby_member_by_index(ex.steam_matchmaking, lobby_id, i);
        if (id == 0) {
            continue;
        }
        LobbyMember member{};
        member.steam_id = id;
        member.is_owner = (owner != 0 && id == owner);
        member.display_name = "Wanderer";
        if (ex.get_friend_persona_name != nullptr && ex.steam_friends != nullptr) {
            const char* n = ex.get_friend_persona_name(ex.steam_friends, id);
            if (n != nullptr && n[0] != '\0') {
                member.display_name = n;
            }
        }
        out.push_back(std::move(member));
    }
    return out;
}

bool LiveSteamApiBackend::accept_p2p_session(uint64_t peer_steam_id) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_networking == nullptr || ex.accept_p2p == nullptr || peer_steam_id == 0) {
        return false;
    }
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    return ex.accept_p2p(ex.steam_networking, peer_steam_id);
}

void LiveSteamApiBackend::close_p2p_session(uint64_t peer_steam_id) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_networking == nullptr || ex.close_p2p == nullptr || peer_steam_id == 0) {
        return;
    }
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    (void)ex.close_p2p(ex.steam_networking, peer_steam_id);
}

bool LiveSteamApiBackend::send_p2p_packet(
    uint64_t peer_steam_id,
    std::span<const uint8_t> bytes,
    bool reliable,
    int steam_channel) {
    const auto ex = snapshot_exports();
    if (!ex.bound || ex.steam_networking == nullptr || ex.send_p2p == nullptr ||
        peer_steam_id == 0 || bytes.empty() || bytes.size() > wire_header_size + max_single_packet_payload) {
        return false;
    }
    const int send_type = reliable ? 2 : 0;
    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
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

    std::lock_guard<std::mutex> call_lock(steam_call_mutex_);
    uint32_t msg_size{0};
    if (!ex.is_p2p_available(ex.steam_networking, &msg_size, steam_channel) || msg_size == 0) {
        return false;
    }
    if (msg_size > wire_header_size + max_single_packet_payload) {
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
        bytes_read == 0 || bytes_read > out_bytes.size()) {
        out_bytes.clear();
        return false;
    }
    out_bytes.resize(bytes_read);
    out_sender_steam_id = sender;
    return true;
}

}  // namespace tetherless::net
