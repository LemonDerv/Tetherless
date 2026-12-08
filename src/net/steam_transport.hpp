#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "core/result.hpp"
#include "net/peer_manager.hpp"
#include "net/protocol.hpp"

namespace tetherless::net {

constexpr std::string_view lobby_key_protocol = "tetherless_proto";
constexpr std::string_view lobby_key_password_hash = "tetherless_pw";
constexpr std::string_view lobby_key_host_name = "tetherless_host";
constexpr uint32_t default_max_lobby_members = 6;

enum class SessionState : uint8_t {
    idle = 0,
    hosting = 1,
    joining = 2,
    connected = 3,
};

struct LobbyMember {
    uint64_t steam_id{0};
    std::string display_name{};
    bool is_owner{false};
};

// Abstract backend over Steamworks APIs (ISteamMatchmaking + ISteamNetworking + ISteamUser/Friends).
// Enables deterministic unit tests without needing a live Steam client.
class ISteamBackend {
public:
    virtual ~ISteamBackend() = default;

    [[nodiscard]] virtual bool is_ready() const = 0;
    [[nodiscard]] virtual uint64_t local_steam_id() const = 0;
    [[nodiscard]] virtual std::string local_persona_name() const = 0;

    [[nodiscard]] virtual core::Result<uint64_t> create_lobby(uint32_t max_members) = 0;
    [[nodiscard]] virtual bool set_lobby_data(
        uint64_t lobby_id, std::string_view key, std::string_view value) = 0;
    [[nodiscard]] virtual core::Result<std::vector<uint64_t>> find_matching_lobbies(
        std::string_view password_token) = 0;
    [[nodiscard]] virtual bool join_lobby(uint64_t lobby_id) = 0;
    virtual void leave_lobby(uint64_t lobby_id) = 0;
    [[nodiscard]] virtual std::vector<LobbyMember> list_lobby_members(uint64_t lobby_id) const = 0;

    [[nodiscard]] virtual bool send_p2p_packet(
        uint64_t peer_steam_id,
        std::span<const uint8_t> bytes,
        bool reliable,
        int steam_channel) = 0;

    [[nodiscard]] virtual bool read_p2p_packet(
        int steam_channel,
        uint64_t& out_sender_steam_id,
        std::vector<uint8_t>& out_bytes) = 0;

    virtual bool accept_p2p_session(uint64_t /*peer_steam_id*/) { return true; }
    virtual void close_p2p_session(uint64_t /*peer_steam_id*/) {}
};

// Derives a non-plaintext 64-bit domain-separated FNV-1a lookup token for Steam lobby password matching.
[[nodiscard]] std::string derive_lobby_password_token(std::string_view password);

// High-level Tetherless Steam lobby & P2P transport layer.
// Replaces ersc.dll's virtualized yui_neuxs_3.cpp + coarse-locked networking.cpp send path.
class SteamSessionTransport {
public:
    using VanillaRelayCallback = std::function<void(uint64_t sender_steam_id, std::span<const uint8_t> payload)>;

    SteamSessionTransport(ISteamBackend& backend, PeerManager& peers) noexcept
        : backend_(backend), peers_(peers) {}

    SteamSessionTransport(const SteamSessionTransport&) = delete;
    SteamSessionTransport& operator=(const SteamSessionTransport&) = delete;
    SteamSessionTransport(SteamSessionTransport&&) = delete;
    SteamSessionTransport& operator=(SteamSessionTransport&&) = delete;

    void set_vanilla_relay_callback(VanillaRelayCallback cb);

    [[nodiscard]] core::Result<uint64_t> host_session(
        std::string_view password,
        uint32_t max_members = default_max_lobby_members);

    [[nodiscard]] core::Result<uint64_t> join_session_by_password(std::string_view password);
    void leave_session();

    // Synchronizes Steam lobby roster into PeerManager (adds new peers, removes departed peers).
    void sync_lobby_peers();

    // Sends a framed Tetherless packet to one peer.
    [[nodiscard]] core::Result<bool> send_packet(
        uint64_t peer_steam_id,
        Channel channel,
        PacketId packet_id,
        bool reliable,
        std::span<const uint8_t> payload);

    // Broadcasts a framed packet to all currently connected peers (safe immutable snapshot).
    std::size_t broadcast_packet(
        Channel channel,
        PacketId packet_id,
        bool reliable,
        std::span<const uint8_t> payload);

    // Bounded per-frame P2P receive pump across control & game channels.
    std::size_t poll_inbound(std::size_t max_packets_per_tick = 64);

    [[nodiscard]] SessionState state() const;
    [[nodiscard]] uint64_t active_lobby_id() const;

private:
    void reset_active_session_locked();

    ISteamBackend& backend_;
    PeerManager& peers_;
    mutable std::mutex lifecycle_mutex_{};
    mutable std::mutex mutex_{};
    SessionState state_{SessionState::idle};
    uint64_t active_lobby_id_{0};
    std::atomic<uint32_t> next_sequence_{1};
    VanillaRelayCallback vanilla_relay_cb_{};
};

}  // namespace tetherless::net
