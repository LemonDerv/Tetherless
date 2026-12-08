#include "features/session_coordinator.hpp"

#include <algorithm>
#include <array>
#include <vector>

namespace tetherless::features {

std::vector<uint8_t> encode_event_flag_delta(EventFlagDelta delta) {
    std::vector<uint8_t> out(5, 0);
    out[0] = static_cast<uint8_t>(delta.flag_id & 0xFFU);
    out[1] = static_cast<uint8_t>((delta.flag_id >> 8U) & 0xFFU);
    out[2] = static_cast<uint8_t>((delta.flag_id >> 16U) & 0xFFU);
    out[3] = static_cast<uint8_t>((delta.flag_id >> 24U) & 0xFFU);
    out[4] = delta.state ? 1U : 0U;
    return out;
}

core::Result<EventFlagDelta> decode_event_flag_delta(std::span<const uint8_t> payload) {
    if (payload.size() != 5) {
        return core::Result<EventFlagDelta>::err("Invalid event_flag_delta payload size");
    }
    if (payload[4] > 1U) {
        return core::Result<EventFlagDelta>::err("Invalid event_flag_delta boolean byte");
    }
    EventFlagDelta d{};
    d.flag_id = static_cast<uint32_t>(payload[0]) |
                (static_cast<uint32_t>(payload[1]) << 8U) |
                (static_cast<uint32_t>(payload[2]) << 16U) |
                (static_cast<uint32_t>(payload[3]) << 24U);
    d.state = (payload[4] != 0U);
    return core::Result<EventFlagDelta>::ok(d);
}

std::vector<uint8_t> encode_world_join_info(WorldJoinInfo info) {
    std::vector<uint8_t> out(8, 0);
    for (std::size_t i = 0; i < 8; ++i) {
        out[i] = static_cast<uint8_t>((info.er_session_lobby_id >> (i * 8U)) & 0xFFULL);
    }
    return out;
}

core::Result<WorldJoinInfo> decode_world_join_info(std::span<const uint8_t> payload) {
    if (payload.size() != 8) {
        return core::Result<WorldJoinInfo>::err("Invalid world_join_info payload size");
    }
    uint64_t lobby_id = 0;
    for (std::size_t i = 0; i < 8; ++i) {
        lobby_id |= (static_cast<uint64_t>(payload[i]) << (i * 8U));
    }
    if (!is_valid_steam_lobby_id(lobby_id)) {
        return core::Result<WorldJoinInfo>::err("Invalid Steam Lobby CSteamID in world_join_info");
    }
    return core::Result<WorldJoinInfo>::ok(WorldJoinInfo{lobby_id});
}

void SessionCoordinator::set_snapshot_provider(SnapshotProvider provider) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_provider_ = std::move(provider);
}

void SessionCoordinator::set_snapshot_applied_callback(SnapshotAppliedCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    snapshot_applied_cb_ = std::move(cb);
}

void SessionCoordinator::set_flag_delta_callback(FlagDeltaCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    flag_delta_cb_ = std::move(cb);
}

void SessionCoordinator::set_peer_event_callback(PeerEventCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    peer_event_cb_ = std::move(cb);
}

void SessionCoordinator::set_handshake_callback(HandshakeCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    handshake_cb_ = std::move(cb);
}

void SessionCoordinator::set_world_join_info_callback(WorldJoinInfoCallback cb) {
    std::lock_guard<std::mutex> lock(mutex_);
    world_join_info_cb_ = std::move(cb);
}

void SessionCoordinator::set_host_world_join_info(std::optional<WorldJoinInfo> info) {
    if (info.has_value() && !is_valid_steam_lobby_id(info->er_session_lobby_id)) {
        return;
    }
    {
        std::lock_guard<std::mutex> lock(mutex_);
        host_world_join_info_ = info;
    }
    if (info.has_value() && transport_.state() == net::SessionState::hosting) {
        const auto wire = encode_world_join_info(*info);
        (void)transport_.broadcast_packet(
            net::Channel::control, net::PacketId::session_settings, true, wire);
    }
}

std::size_t SessionCoordinator::broadcast_flag_delta(EventFlagDelta delta) {
    if (!flag_sync_.should_broadcast_flag(delta.flag_id)) {
        return 0;
    }
    const auto bytes = encode_event_flag_delta(delta);
    const std::size_t sent = transport_.broadcast_packet(
        net::Channel::control, net::PacketId::event_flag_delta, true, bytes);
    if (sent > 0) {
        std::lock_guard<std::mutex> lock(mutex_);
        stats_.deltas_sent += sent;
    }
    return sent;
}

bool SessionCoordinator::sync_outbound_snapshot_for_peer(uint64_t peer_id, TimePoint now) {
    SnapshotProvider provider{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        provider = snapshot_provider_;
    }
    if (!provider) {
        return false;
    }

    const std::vector<uint8_t> blob = provider();
    if (blob.empty()) {
        return false;
    }

    auto chunks_res = flag_sync_.begin_outbound_snapshot(peer_id, blob, now);
    if (!chunks_res) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        ++stats_.snapshots_started;
    }
    for (const auto& chunk : chunks_res.value()) {
        const auto wire = net::encode_snapshot_chunk(chunk);
        const auto sent = transport_.send_packet(
            peer_id, net::Channel::control, net::PacketId::event_flag_snapshot_chunk, true, wire);
        if (sent && sent.value()) {
            std::lock_guard<std::mutex> lock(mutex_);
            ++stats_.chunks_sent;
        }
    }
    return true;
}

void SessionCoordinator::handle_peer_packet(
    net::SessionState session_state,
    const net::PeerInfo& sender,
    const net::DecodedPacket& pkt) {
    switch (pkt.header.packet_id) {
        case net::PacketId::session_handshake: {
            if (session_state != net::SessionState::hosting &&
                session_state != net::SessionState::connected) {
                return;
            }
            HandshakeCallback cb{};
            std::optional<WorldJoinInfo> join_info{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                cb = handshake_cb_;
                if (session_state == net::SessionState::hosting) {
                    join_info = host_world_join_info_;
                }
            }
            if (cb) {
                cb(sender.steam_id, sender.display_name);
            }
            if (join_info.has_value()) {
                const auto wire = encode_world_join_info(*join_info);
                (void)transport_.send_packet(
                    sender.steam_id, net::Channel::control, net::PacketId::session_settings, true, wire);
            }
            break;
        }
        case net::PacketId::session_settings: {
            // Only guests accept world-session join info, and strictly from the lobby host.
            if (session_state != net::SessionState::connected || sender.role != net::PeerRole::host) {
                return;
            }
            auto info = decode_world_join_info(pkt.payload);
            if (!info) {
                return;
            }
            WorldJoinInfoCallback cb{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                cb = world_join_info_cb_;
            }
            if (cb) {
                cb(sender.steam_id, info.value());
            }
            break;
        }
        case net::PacketId::event_flag_snapshot_chunk: {
            // Only guests accept full world snapshots, and strictly from the session host.
            if (session_state != net::SessionState::connected || sender.role != net::PeerRole::host) {
                return;
            }
            auto chunk = net::decode_snapshot_chunk(pkt.payload);
            if (!chunk) {
                return;
            }
            auto res = flag_sync_.on_inbound_chunk(chunk.value());
            if (!res) {
                return;
            }
            if (res.value().ack_to_send.has_value()) {
                const auto ack_wire = net::encode_snapshot_ack(*res.value().ack_to_send);
                const auto sent = transport_.send_packet(
                    sender.steam_id, net::Channel::control, net::PacketId::event_flag_snapshot_ack, true, ack_wire);
                if (sent && sent.value()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.acks_sent;
                }
            }
            if (res.value().completed_snapshot.has_value()) {
                SnapshotAppliedCallback cb{};
                {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.snapshots_completed;
                    cb = snapshot_applied_cb_;
                }
                if (cb) {
                    cb(sender.steam_id, *res.value().completed_snapshot);
                }
            }
            break;
        }
        case net::PacketId::event_flag_snapshot_ack: {
            if (session_state != net::SessionState::hosting) {
                return;
            }
            auto ack = net::decode_snapshot_ack(pkt.payload);
            if (ack) {
                flag_sync_.on_snapshot_ack(sender.steam_id, ack.value());
            }
            break;
        }
        case net::PacketId::event_flag_delta: {
            if (session_state != net::SessionState::hosting &&
                session_state != net::SessionState::connected) {
                return;
            }
            auto delta = decode_event_flag_delta(pkt.payload);
            if (!delta) {
                return;
            }
            FlagDeltaCallback cb{};
            {
                std::lock_guard<std::mutex> lock(mutex_);
                ++stats_.deltas_received;
                cb = flag_delta_cb_;
            }
            if (cb) {
                cb(sender.steam_id, delta.value());
            }
            break;
        }
        default:
            break;
    }
}

void SessionCoordinator::tick(TimePoint now, std::size_t max_packets_per_tick) {
    std::lock_guard<std::mutex> tick_lock(tick_mutex_);
    transport_.sync_lobby_peers();
    if (max_packets_per_tick > 0) {
        (void)transport_.poll_inbound(max_packets_per_tick);
    }

    const auto session_state = transport_.state();
    if (session_state == net::SessionState::hosting) {
        flag_sync_.set_mode(SyncMode::host);
    } else if (session_state == net::SessionState::connected) {
        flag_sync_.set_mode(SyncMode::guest);
    } else {
        flag_sync_.set_mode(SyncMode::solo);
    }

    const auto current_peers = peers_.snapshot_connected_peers();
    std::unordered_set<uint64_t> active_ids;
    active_ids.reserve(current_peers.size());
    for (const auto& p : current_peers) {
        active_ids.insert(p.steam_id);
    }

    std::vector<net::PeerInfo> newly_joined_peers;
    std::vector<uint64_t> pending_snapshot_peers;
    std::vector<uint64_t> departed;
    PeerEventCallback peer_cb{};
    std::optional<WorldJoinInfo> host_join_info{};
    {
        std::lock_guard<std::mutex> lock(mutex_);
        peer_cb = peer_event_cb_;
        if (session_state == net::SessionState::hosting) {
            host_join_info = host_world_join_info_;
        }
        for (const auto& p : current_peers) {
            if (!known_peers_.contains(p.steam_id)) {
                known_peers_.insert(p.steam_id);
                newly_joined_peers.push_back(p);
                if (session_state == net::SessionState::hosting) {
                    peers_needing_snapshot_.insert(p.steam_id);
                }
            }
        }
        for (auto it = known_peers_.begin(); it != known_peers_.end();) {
            if (!active_ids.contains(*it)) {
                departed.push_back(*it);
                peers_needing_snapshot_.erase(*it);
                it = known_peers_.erase(it);
            } else {
                ++it;
            }
        }
        if (session_state == net::SessionState::hosting) {
            pending_snapshot_peers.assign(
                peers_needing_snapshot_.begin(), peers_needing_snapshot_.end());
        }
    }

    // Notify and send a Tetherless P2P handshake to every newly discovered lobby peer
    constexpr std::array<uint8_t, 4> handshake_payload = {'T', 'L', 'H', 'S'};
    for (const auto& p : newly_joined_peers) {
        if (peer_cb) {
            peer_cb(p.steam_id, p.display_name, true);
        }
        (void)transport_.send_packet(
            p.steam_id, net::Channel::control, net::PacketId::session_handshake, true, handshake_payload);
        if (host_join_info.has_value()) {
            const auto wire = encode_world_join_info(*host_join_info);
            (void)transport_.send_packet(
                p.steam_id, net::Channel::control, net::PacketId::session_settings, true, wire);
        }
    }

    // Clean up departed peers immediately (prevents stale retransmit work / leaks)
    for (uint64_t id : departed) {
        if (peer_cb) {
            peer_cb(id, "", false);
        }
        flag_sync_.clear_peer_outbound(id);
    }

    // Host initiates chunked snapshot transfer for each peer awaiting initial snapshot
    if (session_state == net::SessionState::hosting) {
        for (uint64_t id : pending_snapshot_peers) {
            if (sync_outbound_snapshot_for_peer(id, now)) {
                std::lock_guard<std::mutex> lock(mutex_);
                peers_needing_snapshot_.erase(id);
            }
        }
    }

    // Drain bounded inbound control packets across peers without starving busy peers
    std::size_t remaining_budget = max_packets_per_tick;
    for (const auto& peer : current_peers) {
        if (remaining_budget > 0) {
            const auto packets = peers_.drain_inbound(peer.steam_id, remaining_budget);
            remaining_budget = (packets.size() >= remaining_budget) ? 0 : (remaining_budget - packets.size());
            for (const auto& pkt : packets) {
                handle_peer_packet(session_state, peer, pkt);
            }
        }

        if (session_state == net::SessionState::hosting && !flag_sync_.is_outbound_complete(peer.steam_id)) {
            const auto retransmits = flag_sync_.collect_retransmits(peer.steam_id, now);
            for (const auto& chunk : retransmits) {
                const auto wire = net::encode_snapshot_chunk(chunk);
                const auto sent = transport_.send_packet(
                    peer.steam_id, net::Channel::control, net::PacketId::event_flag_snapshot_chunk, true, wire);
                if (sent && sent.value()) {
                    std::lock_guard<std::mutex> lock(mutex_);
                    ++stats_.chunks_retransmitted;
                }
            }
        }
    }
}

void SessionCoordinator::reset() {
    std::lock_guard<std::mutex> tick_lock(tick_mutex_);
    std::vector<uint64_t> prev_peers;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        prev_peers.assign(known_peers_.begin(), known_peers_.end());
        known_peers_.clear();
        peers_needing_snapshot_.clear();
        host_world_join_info_.reset();
    }
    for (uint64_t id : prev_peers) {
        flag_sync_.clear_peer_outbound(id);
    }
    flag_sync_.reset_inbound();
    flag_sync_.set_mode(SyncMode::solo);
}

CoordinatorStats SessionCoordinator::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return stats_;
}

}  // namespace tetherless::features
