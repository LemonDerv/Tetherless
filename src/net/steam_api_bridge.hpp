#pragma once

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "core/logging.hpp"
#include "net/steam_transport.hpp"

namespace tetherless::net {

// Dynamic runtime binding to Elden Ring's already-loaded `steam_api64.dll`.
// Binds SteamUser021, SteamFriends017, SteamMatchMaking009, SteamNetworking006, and SteamUtils010
// via flat C exports (ABI-safe on MSVC x64) and never holds mutex_ across Steamworks calls.
class LiveSteamApiBackend final : public ISteamBackend {
public:
    explicit LiveSteamApiBackend(core::Logger& logger) noexcept : logger_(logger) {}

    LiveSteamApiBackend(const LiveSteamApiBackend&) = delete;
    LiveSteamApiBackend& operator=(const LiveSteamApiBackend&) = delete;
    LiveSteamApiBackend(LiveSteamApiBackend&&) = delete;
    LiveSteamApiBackend& operator=(LiveSteamApiBackend&&) = delete;

    [[nodiscard]] bool try_bind();
    void request_stop() noexcept { stop_requested_.store(true, std::memory_order_release); }

    [[nodiscard]] bool is_ready() const override;
    [[nodiscard]] uint64_t local_steam_id() const override;
    [[nodiscard]] std::string local_persona_name() const override;

    [[nodiscard]] core::Result<uint64_t> create_lobby(uint32_t max_members) override;
    [[nodiscard]] bool set_lobby_data(
        uint64_t lobby_id, std::string_view key, std::string_view value) override;
    [[nodiscard]] core::Result<std::vector<uint64_t>> find_matching_lobbies(
        std::string_view password_token) override;
    [[nodiscard]] bool join_lobby(uint64_t lobby_id) override;
    void leave_lobby(uint64_t lobby_id) override;
    [[nodiscard]] std::vector<LobbyMember> list_lobby_members(uint64_t lobby_id) const override;

    [[nodiscard]] bool send_p2p_packet(
        uint64_t peer_steam_id,
        std::span<const uint8_t> bytes,
        bool reliable,
        int steam_channel) override;

    [[nodiscard]] bool read_p2p_packet(
        int steam_channel,
        uint64_t& out_sender_steam_id,
        std::vector<uint8_t>& out_bytes) override;

    bool accept_p2p_session(uint64_t peer_steam_id) override;
    void close_p2p_session(uint64_t peer_steam_id) override;

private:
    struct BoundExports {
        bool bound{false};
        void* steam_user{nullptr};
        void* steam_friends{nullptr};
        void* steam_matchmaking{nullptr};
        void* steam_networking{nullptr};
        void* steam_utils{nullptr};

        uint64_t(__cdecl* get_steam_id)(void*){nullptr};
        const char*(__cdecl* get_persona_name)(void*){nullptr};
        const char*(__cdecl* get_friend_persona_name)(void*, uint64_t){nullptr};

        uint64_t(__cdecl* create_lobby)(void*, int, int){nullptr};
        void(__cdecl* add_lobby_string_filter)(void*, const char*, const char*, int){nullptr};
        void(__cdecl* add_lobby_distance_filter)(void*, int){nullptr};
        uint64_t(__cdecl* request_lobby_list)(void*){nullptr};
        uint64_t(__cdecl* get_lobby_by_index)(void*, int){nullptr};
        uint64_t(__cdecl* join_lobby)(void*, uint64_t){nullptr};
        bool(__cdecl* set_lobby_data)(void*, uint64_t, const char*, const char*){nullptr};
        void(__cdecl* leave_lobby)(void*, uint64_t){nullptr};
        int(__cdecl* get_num_lobby_members)(void*, uint64_t){nullptr};
        uint64_t(__cdecl* get_lobby_member_by_index)(void*, uint64_t, int){nullptr};
        uint64_t(__cdecl* get_lobby_owner)(void*, uint64_t){nullptr};

        bool(__cdecl* send_p2p)(void*, uint64_t, const void*, uint32_t, int, int){nullptr};
        bool(__cdecl* is_p2p_available)(void*, uint32_t*, int){nullptr};
        bool(__cdecl* read_p2p)(void*, void*, uint32_t, uint32_t*, uint64_t*, int){nullptr};
        bool(__cdecl* accept_p2p)(void*, uint64_t){nullptr};
        bool(__cdecl* close_p2p)(void*, uint64_t){nullptr};

        bool(__cdecl* is_api_call_completed)(void*, uint64_t, bool*){nullptr};
        bool(__cdecl* get_api_call_result)(void*, uint64_t, void*, int, int, bool*){nullptr};
    };

    [[nodiscard]] BoundExports snapshot_exports() const;

    template <typename TResult>
    [[nodiscard]] core::Result<TResult> await_api_call(
        const BoundExports& ex,
        uint64_t api_call,
        int expected_callback_id,
        uint32_t timeout_ms) const;

    core::Logger& logger_;
    std::atomic<bool> stop_requested_{false};
    mutable std::mutex mutex_{};             // Guards bound export table only
    mutable std::mutex steam_call_mutex_{};  // Serializes multi-step Steamworks calls / static buffers
    BoundExports exports_{};
};

}  // namespace tetherless::net
