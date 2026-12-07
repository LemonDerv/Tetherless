#include "net/steam_transport.hpp"

#include <array>
#include <cstdio>
#include <unordered_set>

namespace tetherless::net {

namespace {

constexpr int steam_channel_control = 1;
constexpr int steam_channel_game = 2;

int to_steam_channel(Channel ch) noexcept {
    if (ch == Channel::game_reliable || ch == Channel::game_unreliable) {
        return steam_channel_game;
    }
    return steam_channel_control;
}

}  // namespace

std::string derive_lobby_password_token(std::string_view password) {
    // Domain-separated FNV-1a 64-bit hash so raw passwords aren't stored in Steam lobby metadata.
    uint64_t hash = 0xCBF29CE484222325ULL;
    auto mix = [&](std::string_view s) {
        for (char c : s) {
            hash ^= static_cast<uint8_t>(c);
            hash *= 0x100000001B3ULL;
        }
    };
    mix("tetherless:v1:lobby:");
    mix(password);

    char hex[17]{};
    std::snprintf(hex, sizeof(hex), "%016llx", static_cast<unsigned long long>(hash));
    return std::string(hex);
}

void SteamSessionTransport::set_vanilla_relay_callback(VanillaRelayCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    vanilla_relay_cb_ = std::move(cb);
}

core::Result<uint64_t> SteamSessionTransport::host_session(
    std::string_view password,
    uint32_t max_members) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!backend_.is_ready()) {
        return core::Result<uint64_t>::err("Steam backend is not ready");
    }
    if (password.empty()) {
        return core::Result<uint64_t>::err("Co-op password cannot be empty");
    }
    if (max_members < 2 || max_members > 16) {
        return core::Result<uint64_t>::err("max_members must be between 2 and 16");
    }

    {
        uint64_t old_lobby{0};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            old_lobby = active_lobby_id_;
            active_lobby_id_ = 0;
            state_ = SessionState::idle;
        }
        if (old_lobby != 0) {
            backend_.leave_lobby(old_lobby);
        }
        for (const auto& p : peers_.snapshot_peers()) {
            peers_.remove_peer(p.steam_id);
        }
    }

    auto created = backend_.create_lobby(max_members);
    if (!created) {
        return core::Result<uint64_t>::err(created.error());
    }

    const uint64_t lobby_id = created.value();
    const std::string token = derive_lobby_password_token(password);
    const std::string host_name = backend_.local_persona_name();

    if (!backend_.set_lobby_data(lobby_id, lobby_key_protocol, "1") ||
        !backend_.set_lobby_data(lobby_id, lobby_key_password_hash, token) ||
        !backend_.set_lobby_data(lobby_id, lobby_key_host_name, host_name)) {
        backend_.leave_lobby(lobby_id);
        return core::Result<uint64_t>::err("Failed to write Steam lobby metadata");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_lobby_id_ = lobby_id;
        state_ = SessionState::hosting;
    }
    return core::Result<uint64_t>::ok(lobby_id);
}

core::Result<uint64_t> SteamSessionTransport::join_session_by_password(std::string_view password) {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    if (!backend_.is_ready()) {
        return core::Result<uint64_t>::err("Steam backend is not ready");
    }
    if (password.empty()) {
        return core::Result<uint64_t>::err("Co-op password cannot be empty");
    }

    {
        uint64_t old_lobby{0};
        {
            std::lock_guard<std::mutex> lock(mutex_);
            old_lobby = active_lobby_id_;
            active_lobby_id_ = 0;
            state_ = SessionState::idle;
        }
        if (old_lobby != 0) {
            backend_.leave_lobby(old_lobby);
        }
        for (const auto& p : peers_.snapshot_peers()) {
            peers_.remove_peer(p.steam_id);
        }
    }

    const std::string token = derive_lobby_password_token(password);
    auto found = backend_.find_matching_lobbies(token);
    if (!found) {
        return core::Result<uint64_t>::err(found.error());
    }
    if (found.value().empty()) {
        return core::Result<uint64_t>::err("No matching Tetherless session found for that password");
    }

    const uint64_t target_lobby = found.value().front();
    if (!backend_.join_lobby(target_lobby)) {
        return core::Result<uint64_t>::err("Failed to join Steam lobby");
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        active_lobby_id_ = target_lobby;
        state_ = SessionState::connected;
    }
    const uint64_t local_id = backend_.local_steam_id();
    for (const auto& m : backend_.list_lobby_members(target_lobby)) {
        if (m.steam_id != 0 && m.steam_id != local_id) {
            peers_.upsert_peer(PeerInfo{
                m.steam_id, m.is_owner ? PeerRole::host : PeerRole::wanderer, m.display_name, true, false});
        }
    }
    return core::Result<uint64_t>::ok(target_lobby);
}

void SteamSessionTransport::leave_session() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    uint64_t old_lobby{0};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_lobby = active_lobby_id_;
        active_lobby_id_ = 0;
        state_ = SessionState::idle;
    }
    if (old_lobby != 0) {
        backend_.leave_lobby(old_lobby);
    }
    const auto existing = peers_.snapshot_peers();
    for (const auto& p : existing) {
        peers_.remove_peer(p.steam_id);
    }
}

void SteamSessionTransport::sync_lobby_peers() {
    std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
    const uint64_t lobby_id = active_lobby_id();
    if (lobby_id == 0 || !backend_.is_ready()) {
        return;
    }

    const uint64_t local_id = backend_.local_steam_id();
    const auto members = backend_.list_lobby_members(lobby_id);

    std::unordered_set<uint64_t> active_remote_ids;
    active_remote_ids.reserve(members.size());

    for (const auto& m : members) {
        if (m.steam_id == 0 || m.steam_id == local_id) {
            continue;
        }
        active_remote_ids.insert(m.steam_id);
        PeerInfo info{};
        info.steam_id = m.steam_id;
        info.role = m.is_owner ? PeerRole::host : PeerRole::wanderer;
        info.display_name = m.display_name;
        info.connected = true;
        if (const auto existing = peers_.find_peer(m.steam_id)) {
            info.in_world = existing->in_world;
        }
        peers_.upsert_peer(std::move(info));
    }

    // Prune peers who left the Steam lobby
    for (const auto& prev : peers_.snapshot_peers()) {
        if (!active_remote_ids.contains(prev.steam_id)) {
            peers_.remove_peer(prev.steam_id);
        }
    }
}

core::Result<bool> SteamSessionTransport::send_packet(
    uint64_t peer_steam_id,
    Channel channel,
    PacketId packet_id,
    bool reliable,
    std::span<const uint8_t> payload) {
    if (!backend_.is_ready()) {
        return core::Result<bool>::err("Steam backend not ready");
    }
    if (peer_steam_id == 0) {
        return core::Result<bool>::err("Invalid peer_steam_id");
    }

    uint32_t seq{0};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        seq = next_sequence_++;
    }

    const uint8_t flags = reliable ? static_cast<uint8_t>(PacketFlags::reliable) : 0U;
    auto wire = encode_packet(channel, packet_id, seq, flags, payload);
    if (!wire) {
        return core::Result<bool>::err(wire.error());
    }

    const bool ok = backend_.send_p2p_packet(
        peer_steam_id, wire.value(), reliable, to_steam_channel(channel));
    return core::Result<bool>::ok(ok);
}

std::size_t SteamSessionTransport::broadcast_packet(
    Channel channel,
    PacketId packet_id,
    bool reliable,
    std::span<const uint8_t> payload) {
    const auto targets = peers_.snapshot_connected_peers();
    std::size_t sent{0};
    for (const auto& peer : targets) {
        const auto res = send_packet(peer.steam_id, channel, packet_id, reliable, payload);
        if (res && res.value()) {
            ++sent;
        }
    }
    return sent;
}

std::size_t SteamSessionTransport::poll_inbound(std::size_t max_packets_per_tick) {
    if (!backend_.is_ready() || max_packets_per_tick == 0) {
        return 0;
    }

    VanillaRelayCallback relay_cb{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        relay_cb = vanilla_relay_cb_;
    }

    // Poll control channel first so high-rate game relay traffic never starves sync/ACK packets.
    constexpr std::array<int, 2> channels = {steam_channel_control, steam_channel_game};
    std::size_t processed{0};
    std::vector<uint8_t> raw_buf;

    for (int ch : channels) {
        while (processed < max_packets_per_tick) {
            uint64_t sender_id{0};
            raw_buf.clear();
            if (!backend_.read_p2p_packet(ch, sender_id, raw_buf)) {
                break;
            }
            ++processed;

            // Ignore packets from unknown peers not in our current session
            if (!peers_.find_peer(sender_id).has_value()) {
                continue;
            }

            auto decoded = decode_packet(raw_buf);
            if (!decoded) {
                continue;
            }

            if (decoded.value().header.packet_id == PacketId::vanilla_game_relay) {
                if (relay_cb) {
                    relay_cb(sender_id, decoded.value().payload);
                }
            } else {
                peers_.enqueue_inbound(sender_id, std::move(decoded).value());
            }
        }
    }

    return processed;
}

SessionState SteamSessionTransport::state() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return state_;
}

uint64_t SteamSessionTransport::active_lobby_id() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return active_lobby_id_;
}

}  // namespace tetherless::net
