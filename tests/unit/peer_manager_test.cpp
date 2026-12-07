#include <gtest/gtest.h>

#include <atomic>
#include <thread>
#include <vector>

#include "net/peer_manager.hpp"

namespace tetherless::net {
namespace {

TEST(PeerManagerTest, SnapshotRemainsSafeUnderConcurrentMutations) {
    // Regression test for Bug #1 (crash-on-disconnect out-of-bounds abort in FUN_180021500)
    PeerManager mgr(8);
    std::atomic<bool> done{false};

    std::thread writer([&] {
        for (int round = 0; round < 200; ++round) {
            for (uint64_t id = 1; id <= 8; ++id) {
                mgr.upsert_peer(PeerInfo{id, PeerRole::wanderer, "P", true, true});
            }
            for (uint64_t id = 1; id <= 8; ++id) {
                mgr.remove_peer(id);
            }
        }
        done.store(true);
    });

    while (!done.load()) {
        const auto snapshot = mgr.snapshot_connected_peers();
        EXPECT_LE(snapshot.size(), 8U);
    }
    writer.join();
    EXPECT_EQ(mgr.peer_count(), 0U);
}

TEST(PeerManagerTest, ClampsZeroCapacityAndRejectsZeroSteamId) {
    PeerManager mgr(0);  // must clamp to >= 1 instead of UB pop_front()
    EXPECT_FALSE(mgr.upsert_peer(PeerInfo{0, PeerRole::wanderer, "Invalid", true, false}));
    EXPECT_TRUE(mgr.upsert_peer(PeerInfo{77, PeerRole::wanderer, "Valid", true, true}));

    DecodedPacket p1{};
    p1.header.sequence = 1;
    DecodedPacket p2{};
    p2.header.sequence = 2;
    EXPECT_TRUE(mgr.enqueue_inbound(77, std::move(p1)));
    EXPECT_TRUE(mgr.enqueue_inbound(77, std::move(p2)));

    const auto drained = mgr.drain_inbound(77, 10);
    ASSERT_EQ(drained.size(), 1U);
    EXPECT_EQ(drained[0].header.sequence, 2U);
}

TEST(PeerManagerTest, EnforcesBoundedPerFrameDrainAndQueueCap) {
    PeerManager mgr(4);
    ASSERT_TRUE(mgr.upsert_peer(PeerInfo{42, PeerRole::wanderer, "Guest", true, true}));

    for (uint32_t seq = 1; seq <= 10; ++seq) {
        DecodedPacket pkt{};
        pkt.header.sequence = seq;
        pkt.header.packet_id = PacketId::speffect_remove;
        EXPECT_TRUE(mgr.enqueue_inbound(42, std::move(pkt)));
    }

    const auto batch1 = mgr.drain_inbound(42, 2);
    ASSERT_EQ(batch1.size(), 2U);
    EXPECT_EQ(batch1[0].header.sequence, 7U);
    EXPECT_EQ(batch1[1].header.sequence, 8U);

    const auto batch2 = mgr.drain_inbound(42, 10);
    ASSERT_EQ(batch2.size(), 2U);
    EXPECT_EQ(batch2[0].header.sequence, 9U);
    EXPECT_EQ(batch2[1].header.sequence, 10U);
}

}  // namespace
}  // namespace tetherless::net
