#include "features/session_coordinator.hpp"

#include <chrono>
#include <deque>
#include <map>
#include <string>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

namespace tetherless::features {
namespace {

// Shared in-memory Steam lobby & P2P bus connecting two independent endpoints (Host & Guest).
struct PairedSteamBus {
    struct Lobby {
        uint64_t id{0};
        uint64_t owner_id{0};
        std::map<std::string, std::string> data{};
        std::vector<net::LobbyMember> members{};
    };
    struct Datagram {
        uint64_t sender_id{0};
        int channel{0};
        std::vector<uint8_t> bytes{};
    };

    uint64_t next_lobby_id{500001};
    std::unordered_map<uint64_t, Lobby> lobbies{};
    std::unordered_map<uint64_t, std::deque<Datagram>> inbox_by_peer{};
    // Optional deterministic packet drop trigger for testing retransmission recovery
    std::size_t drop_send_index_from_host{999999};
    std::size_t host_send_count{0};
};

class PairedSteamEndpoint final : public net::ISteamBackend {
public:
    PairedSteamEndpoint(PairedSteamBus& bus, uint64_t steam_id, std::string name)
        : bus_(bus), steam_id_(steam_id), name_(std::move(name)) {}

    bool is_ready() const override { return true; }
    uint64_t local_steam_id() const override { return steam_id_; }
    std::string local_persona_name() const override { return name_; }

    core::Result<uint64_t> create_lobby(uint32_t /*max_members*/) override {
        const uint64_t id = bus_.next_lobby_id++;
        PairedSteamBus::Lobby lobby{};
        lobby.id = id;
        lobby.owner_id = steam_id_;
        lobby.members.push_back(net::LobbyMember{steam_id_, name_, true});
        bus_.lobbies[id] = std::move(lobby);
        return core::Result<uint64_t>::ok(id);
    }

    bool set_lobby_data(uint64_t lobby_id, std::string_view key, std::string_view value) override {
        auto it = bus_.lobbies.find(lobby_id);
        if (it == bus_.lobbies.end()) {
            return false;
        }
        it->second.data[std::string(key)] = std::string(value);
        return true;
    }

    core::Result<std::vector<uint64_t>> find_matching_lobbies(std::string_view password_token) override {
        std::vector<uint64_t> out;
        for (const auto& [id, lobby] : bus_.lobbies) {
            const auto pw = lobby.data.find(std::string(net::lobby_key_password_hash));
            if (pw != lobby.data.end() && pw->second == password_token) {
                out.push_back(id);
            }
        }
        return core::Result<std::vector<uint64_t>>::ok(std::move(out));
    }

    bool join_lobby(uint64_t lobby_id) override {
        auto it = bus_.lobbies.find(lobby_id);
        if (it == bus_.lobbies.end()) {
            return false;
        }
        it->second.members.push_back(net::LobbyMember{steam_id_, name_, false});
        return true;
    }

    void leave_lobby(uint64_t lobby_id) override {
        auto it = bus_.lobbies.find(lobby_id);
        if (it == bus_.lobbies.end()) {
            return;
        }
        auto& members = it->second.members;
        members.erase(
            std::remove_if(members.begin(), members.end(),
                           [&](const net::LobbyMember& m) { return m.steam_id == steam_id_; }),
            members.end());
    }

    std::vector<net::LobbyMember> list_lobby_members(uint64_t lobby_id) const override {
        const auto it = bus_.lobbies.find(lobby_id);
        return it == bus_.lobbies.end() ? std::vector<net::LobbyMember>{} : it->second.members;
    }

    bool send_p2p_packet(
        uint64_t peer_steam_id,
        std::span<const uint8_t> bytes,
        bool /*reliable*/,
        int steam_channel) override {
        if (steam_id_ == 1001ULL) {
            const std::size_t idx = bus_.host_send_count++;
            if (idx == bus_.drop_send_index_from_host) {
                return true;  // Simulate network drop after send() returns true
            }
        }
        bus_.inbox_by_peer[peer_steam_id].push_back(PairedSteamBus::Datagram{
            steam_id_, steam_channel, std::vector<uint8_t>(bytes.begin(), bytes.end())});
        return true;
    }

    bool read_p2p_packet(
        int steam_channel,
        uint64_t& out_sender_steam_id,
        std::vector<uint8_t>& out_bytes) override {
        auto& q = bus_.inbox_by_peer[steam_id_];
        for (auto it = q.begin(); it != q.end(); ++it) {
            if (it->channel == steam_channel) {
                out_sender_steam_id = it->sender_id;
                out_bytes = std::move(it->bytes);
                q.erase(it);
                return true;
            }
        }
        return false;
    }

    bool accept_p2p_session(uint64_t peer_steam_id) override {
        accepted_peers.push_back(peer_steam_id);
        return true;
    }

    void close_p2p_session(uint64_t peer_steam_id) override {
        closed_peers.push_back(peer_steam_id);
    }

    std::vector<uint64_t> accepted_peers{};
    std::vector<uint64_t> closed_peers{};

private:
    PairedSteamBus& bus_;
    uint64_t steam_id_;
    std::string name_;
};

TEST(SessionCoordinatorTest, EncodesAndDecodesFlagDeltaStrictly) {
    const EventFlagDelta original{1043380800U, true};
    const auto wire = encode_event_flag_delta(original);
    ASSERT_EQ(wire.size(), 5U);

    auto decoded = decode_event_flag_delta(wire);
    ASSERT_TRUE(decoded) << decoded.error();
    EXPECT_EQ(decoded.value().flag_id, original.flag_id);
    EXPECT_EQ(decoded.value().state, original.state);

    // Reject truncated and invalid-bool payloads
    EXPECT_FALSE(static_cast<bool>(decode_event_flag_delta(std::span<const uint8_t>(wire.data(), 4))));
    std::vector<uint8_t> bad = wire;
    bad[4] = 2U;
    EXPECT_FALSE(static_cast<bool>(decode_event_flag_delta(bad)));
}

TEST(SessionCoordinatorTest, EndToEndChunkedSnapshotWithRetransmitAndDeltaSync) {
    PairedSteamBus bus;
    bus.drop_send_index_from_host = 1;  // Deterministically drop chunk #1 on first send

    PairedSteamEndpoint host_steam(bus, 1001ULL, "HostTarnished");
    PairedSteamEndpoint guest_steam(bus, 2002ULL, "GuestTarnished");

    net::PeerManager host_peers;
    net::PeerManager guest_peers;
    EventFlagSyncEngine host_flags(std::chrono::milliseconds{250}, 5);
    EventFlagSyncEngine guest_flags(std::chrono::milliseconds{250}, 5);
    host_flags.add_local_only_flag(999999U);

    net::SteamSessionTransport host_transport(host_steam, host_peers);
    net::SteamSessionTransport guest_transport(guest_steam, guest_peers);

    SessionCoordinator host_coord(host_peers, host_flags, host_transport);
    SessionCoordinator guest_coord(guest_peers, guest_flags, guest_transport);

    // Build a 40 KiB synthetic world event-flag blob (3 chunks at 16 KiB each)
    std::vector<uint8_t> world_flags(40 * 1024);
    for (std::size_t i = 0; i < world_flags.size(); ++i) {
        world_flags[i] = static_cast<uint8_t>((i * 31U + 7U) & 0xFFU);
    }
    host_coord.set_snapshot_provider([&]() { return world_flags; });

    std::vector<uint8_t> guest_received_snapshot;
    uint64_t snapshot_host_id = 0;
    guest_coord.set_snapshot_applied_callback([&](uint64_t from_id, std::span<const uint8_t> blob) {
        snapshot_host_id = from_id;
        guest_received_snapshot.assign(blob.begin(), blob.end());
    });

    std::vector<EventFlagDelta> guest_deltas;
    guest_coord.set_flag_delta_callback([&](uint64_t /*from*/, EventFlagDelta d) {
        guest_deltas.push_back(d);
    });

    // 1. Host creates lobby and Guest joins by password
    auto hosted = host_transport.host_session("tetherless-test-pw");
    ASSERT_TRUE(hosted) << hosted.error();
    auto joined = guest_transport.join_session_by_password("tetherless-test-pw");
    ASSERT_TRUE(joined) << joined.error();
    EXPECT_EQ(hosted.value(), joined.value());
    // Guest must accept P2P session with host immediately upon joining
    ASSERT_EQ(guest_steam.accepted_peers.size(), 1U);
    EXPECT_EQ(guest_steam.accepted_peers[0], 1001ULL);

    const auto t0 = SessionCoordinator::Clock::now();

    // 2. Host tick discovers Guest and sends 3 chunks (chunk #1 dropped by bus)
    host_coord.tick(t0);
    EXPECT_EQ(host_coord.stats().snapshots_started, 1U);
    EXPECT_EQ(host_coord.stats().chunks_sent, 3U);

    // 3. Guest receives chunks #0 and #2, ACKs both, snapshot not yet complete
    guest_coord.tick(t0);
    EXPECT_TRUE(guest_received_snapshot.empty());
    EXPECT_EQ(guest_coord.stats().acks_sent, 2U);

    // 4. Host processes ACKs for #0 and #2; before timeout, no retransmit yet
    host_coord.tick(t0 + std::chrono::milliseconds{100});
    EXPECT_FALSE(host_flags.is_outbound_complete(2002ULL));
    EXPECT_EQ(host_coord.stats().chunks_retransmitted, 0U);

    // 5. After retransmit timeout, Host retransmits ONLY chunk #1
    host_coord.tick(t0 + std::chrono::milliseconds{300});
    EXPECT_EQ(host_coord.stats().chunks_retransmitted, 1U);

    // 6. Guest receives retransmitted chunk #1 -> completes exact 40 KiB snapshot and ACKs #1
    guest_coord.tick(t0 + std::chrono::milliseconds{310});
    EXPECT_EQ(snapshot_host_id, 1001ULL);
    EXPECT_EQ(guest_received_snapshot, world_flags);
    EXPECT_EQ(guest_coord.stats().snapshots_completed, 1U);

    // 7. Host processes final ACK -> outbound snapshot marked complete
    host_coord.tick(t0 + std::chrono::milliseconds{320});
    EXPECT_TRUE(host_flags.is_outbound_complete(2002ULL));

    // 8. Live event-flag delta sync: local-only flag filtered, normal flag delivered
    EXPECT_EQ(host_coord.broadcast_flag_delta(EventFlagDelta{999999U, true}), 0U);
    EXPECT_EQ(host_coord.broadcast_flag_delta(EventFlagDelta{1043380800U, true}), 1U);
    guest_coord.tick(t0 + std::chrono::milliseconds{350});
    ASSERT_EQ(guest_deltas.size(), 1U);
    EXPECT_EQ(guest_deltas[0].flag_id, 1043380800U);
    EXPECT_TRUE(guest_deltas[0].state);

    // 9. Guest leaves -> Guest closes P2P session, Host cleans up peer state cleanly
    guest_transport.leave_session();
    guest_coord.reset();
    ASSERT_EQ(guest_steam.closed_peers.size(), 1U);
    EXPECT_EQ(guest_steam.closed_peers[0], 1001ULL);
    host_coord.tick(t0 + std::chrono::milliseconds{400});
    EXPECT_EQ(host_peers.peer_count(), 0U);
    ASSERT_EQ(host_steam.closed_peers.size(), 1U);
    EXPECT_EQ(host_steam.closed_peers[0], 2002ULL);
}

TEST(SessionCoordinatorTest, RejectsSpoofedSnapshotsAndResetsReassemblerAcrossSessions) {
    PairedSteamBus bus;
    PairedSteamEndpoint host_steam(bus, 1001ULL, "Host");
    PairedSteamEndpoint guest_steam(bus, 2002ULL, "Guest");

    net::PeerManager host_peers;
    net::PeerManager guest_peers;
    EventFlagSyncEngine host_flags;
    EventFlagSyncEngine guest_flags;
    net::SteamSessionTransport host_transport(host_steam, host_peers);
    net::SteamSessionTransport guest_transport(guest_steam, guest_peers);
    SessionCoordinator host_coord(host_peers, host_flags, host_transport);
    SessionCoordinator guest_coord(guest_peers, guest_flags, guest_transport);

    bool host_applied_spoof = false;
    host_coord.set_snapshot_applied_callback([&](uint64_t, std::span<const uint8_t>) {
        host_applied_spoof = true;
    });

    ASSERT_TRUE(host_transport.host_session("auth-pw"));
    ASSERT_TRUE(guest_transport.join_session_by_password("auth-pw"));
    const auto t0 = SessionCoordinator::Clock::now();
    host_coord.tick(t0);

    // Guest attempts to spoof an inbound snapshot chunk to the Host — must be ignored!
    net::SnapshotChunk spoof{1U, 4U, 0U, 1U, {1, 2, 3, 4}};
    const auto wire = net::encode_snapshot_chunk(spoof);
    ASSERT_TRUE(guest_transport.send_packet(
        1001ULL, net::Channel::control, net::PacketId::event_flag_snapshot_chunk, true, wire));
    host_coord.tick(t0 + std::chrono::milliseconds{10});
    EXPECT_FALSE(host_applied_spoof);
    EXPECT_EQ(host_coord.stats().acks_sent, 0U);

    // Verify reset() clears guest inbound reassembler so joining a new host with snapshot_id=1 works.
    net::SnapshotChunk old_host_chunk{5U, 4U, 0U, 1U, {9, 9, 9, 9}};
    ASSERT_TRUE(guest_flags.on_inbound_chunk(old_host_chunk));
    guest_coord.reset();

    net::SnapshotChunk new_host_chunk{1U, 4U, 0U, 1U, {7, 8, 9, 10}};
    auto res = guest_flags.on_inbound_chunk(new_host_chunk);
    ASSERT_TRUE(res);
    ASSERT_TRUE(res.value().completed_snapshot.has_value());
    EXPECT_EQ(*res.value().completed_snapshot, (std::vector<uint8_t>{7, 8, 9, 10}));
}

}  // namespace
}  // namespace tetherless::features
