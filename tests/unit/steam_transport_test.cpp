#include <gtest/gtest.h>

#include <deque>
#include <map>
#include <unordered_map>
#include <vector>

#include "net/steam_transport.hpp"

namespace tetherless::net {
namespace {

struct FakeSteamWorld {
    struct Lobby {
        uint64_t owner_id{0};
        uint32_t max_members{6};
        std::map<std::string, std::string> data{};
        std::vector<uint64_t> members{};
    };
    struct QueuedP2P {
        uint64_t sender_id{0};
        std::vector<uint8_t> bytes{};
    };

    uint64_t next_lobby_id{100};
    std::unordered_map<uint64_t, Lobby> lobbies{};
    std::unordered_map<uint64_t, std::string> names{};
    // inbox[receiver_steam_id][channel] -> queue
    std::unordered_map<uint64_t, std::unordered_map<int, std::deque<QueuedP2P>>> inboxes{};
};

class FakeSteamBackend final : public ISteamBackend {
public:
    FakeSteamBackend(FakeSteamWorld& world, uint64_t steam_id, std::string name)
        : world_(world), steam_id_(steam_id), name_(std::move(name)) {
        world_.names[steam_id_] = name_;
    }

    bool is_ready() const override { return ready_; }
    uint64_t local_steam_id() const override { return steam_id_; }
    std::string local_persona_name() const override { return name_; }

    core::Result<uint64_t> create_lobby(uint32_t max_members) override {
        const uint64_t id = world_.next_lobby_id++;
        world_.lobbies[id] = FakeSteamWorld::Lobby{steam_id_, max_members, {}, {steam_id_}};
        return core::Result<uint64_t>::ok(id);
    }

    bool set_lobby_data(uint64_t lobby_id, std::string_view key, std::string_view value) override {
        auto it = world_.lobbies.find(lobby_id);
        if (it == world_.lobbies.end()) return false;
        it->second.data[std::string(key)] = std::string(value);
        return true;
    }

    core::Result<std::vector<uint64_t>> find_matching_lobbies(std::string_view password_token) override {
        std::vector<uint64_t> matches;
        for (const auto& [id, lobby] : world_.lobbies) {
            const auto it = lobby.data.find(std::string(lobby_key_password_hash));
            if (it != lobby.data.end() && it->second == password_token) {
                matches.push_back(id);
            }
        }
        return core::Result<std::vector<uint64_t>>::ok(std::move(matches));
    }

    bool join_lobby(uint64_t lobby_id) override {
        auto it = world_.lobbies.find(lobby_id);
        if (it == world_.lobbies.end() || it->second.members.size() >= it->second.max_members) {
            return false;
        }
        it->second.members.push_back(steam_id_);
        return true;
    }

    void leave_lobby(uint64_t lobby_id) override {
        auto it = world_.lobbies.find(lobby_id);
        if (it == world_.lobbies.end()) return;
        auto& m = it->second.members;
        m.erase(std::remove(m.begin(), m.end(), steam_id_), m.end());
        if (m.empty()) {
            world_.lobbies.erase(it);
        }
    }

    std::vector<LobbyMember> list_lobby_members(uint64_t lobby_id) const override {
        std::vector<LobbyMember> out;
        const auto it = world_.lobbies.find(lobby_id);
        if (it == world_.lobbies.end()) return out;
        for (uint64_t id : it->second.members) {
            out.push_back(LobbyMember{id, world_.names[id], id == it->second.owner_id});
        }
        return out;
    }

    bool send_p2p_packet(
        uint64_t peer_steam_id,
        std::span<const uint8_t> bytes,
        bool /*reliable*/,
        int steam_channel) override {
        world_.inboxes[peer_steam_id][steam_channel].push_back(
            FakeSteamWorld::QueuedP2P{steam_id_, std::vector<uint8_t>(bytes.begin(), bytes.end())});
        return true;
    }

    bool read_p2p_packet(
        int steam_channel,
        uint64_t& out_sender_steam_id,
        std::vector<uint8_t>& out_bytes) override {
        auto& q = world_.inboxes[steam_id_][steam_channel];
        if (q.empty()) return false;
        out_sender_steam_id = q.front().sender_id;
        out_bytes = std::move(q.front().bytes);
        q.pop_front();
        return true;
    }

    bool ready_{true};

private:
    FakeSteamWorld& world_;
    uint64_t steam_id_;
    std::string name_;
};

TEST(SteamTransportTest, PasswordTokenIsDeterministicAndNonPlaintext) {
    const std::string t1 = derive_lobby_password_token("sunbro123");
    const std::string t2 = derive_lobby_password_token("sunbro123");
    const std::string t3 = derive_lobby_password_token("sunbro124");
    EXPECT_EQ(t1, t2);
    EXPECT_NE(t1, t3);
    EXPECT_EQ(t1.size(), 16U);
    EXPECT_EQ(t1.find("sunbro"), std::string::npos);
}

TEST(SteamTransportTest, HostAndGuestConnectRelayPacketsAndPruneOnLeave) {
    FakeSteamWorld world;
    FakeSteamBackend host_steam(world, 76561198000000001ULL, "HostTarnished");
    FakeSteamBackend guest_steam(world, 76561198000000002ULL, "FriendTarnished");

    PeerManager host_peers;
    PeerManager guest_peers;
    SteamSessionTransport host(host_steam, host_peers);
    SteamSessionTransport guest(guest_steam, guest_peers);

    // Host creates password-protected lobby
    const auto hosted = host.host_session("praise_the_sun");
    ASSERT_TRUE(hosted.is_ok()) << hosted.error();
    EXPECT_EQ(host.state(), SessionState::hosting);

    // Wrong password fails cleanly
    EXPECT_TRUE(guest.join_session_by_password("wrong_pw").is_err());

    // Correct password joins and syncs peers on both sides
    const auto joined = guest.join_session_by_password("praise_the_sun");
    ASSERT_TRUE(joined.is_ok()) << joined.error();
    EXPECT_EQ(joined.value(), hosted.value());

    host.sync_lobby_peers();
    ASSERT_EQ(host_peers.peer_count(), 1U);
    ASSERT_EQ(guest_peers.peer_count(), 1U);

    // Host broadcasts a control packet -> Guest receives it in PeerManager
    const std::vector<uint8_t> flag_payload{0x11, 0x22, 0x33, 0x44};
    EXPECT_EQ(host.broadcast_packet(Channel::control, PacketId::event_flag_delta, true, flag_payload), 1U);
    EXPECT_EQ(guest.poll_inbound(16), 1U);

    const auto control_pkts = guest_peers.drain_inbound(76561198000000001ULL, 16);
    ASSERT_EQ(control_pkts.size(), 1U);
    EXPECT_EQ(control_pkts[0].header.packet_id, PacketId::event_flag_delta);
    EXPECT_EQ(control_pkts[0].payload, flag_payload);

    // Guest sends a vanilla Elden Ring relay packet -> Host's relay callback receives it
    std::vector<uint8_t> relayed;
    uint64_t relayed_from{0};
    host.set_vanilla_relay_callback([&](uint64_t sender, std::span<const uint8_t> data) {
        relayed_from = sender;
        relayed.assign(data.begin(), data.end());
    });

    const std::vector<uint8_t> game_pkt{0xAA, 0xBB, 0xCC};
    const auto sent = guest.send_packet(
        76561198000000001ULL, Channel::game_reliable, PacketId::vanilla_game_relay, true, game_pkt);
    ASSERT_TRUE(sent.is_ok());
    EXPECT_TRUE(sent.value());
    EXPECT_EQ(host.poll_inbound(16), 1U);
    EXPECT_EQ(relayed_from, 76561198000000002ULL);
    EXPECT_EQ(relayed, game_pkt);

    // Guest leaves -> Host's next lobby sync cleanly prunes Guest (no crash!)
    guest.leave_session();
    host.sync_lobby_peers();
    EXPECT_EQ(host_peers.peer_count(), 0U);
}

}  // namespace
}  // namespace tetherless::net
