#include <gtest/gtest.h>

#include <chrono>
#include <vector>

#include "features/event_flag_sync.hpp"

namespace tetherless::features {
namespace {

TEST(EventFlagSyncTest, DeterministicFilterPreventsSoloAndLocalOnlyBroadcast) {
    EventFlagSyncEngine engine;
    engine.add_local_only_flag(11102790U);
    engine.add_group_coordinated_flag(9001U);

    EXPECT_FALSE(engine.should_broadcast_flag(1000U));  // solo mode
    EXPECT_TRUE(engine.is_group_coordinated_flag(9001U));

    engine.set_mode(SyncMode::host);
    EXPECT_TRUE(engine.should_broadcast_flag(1000U));
    EXPECT_FALSE(engine.should_broadcast_flag(11102790U));  // local-only
    EXPECT_FALSE(engine.should_broadcast_flag(0U));

    engine.set_mode(SyncMode::invader);
    EXPECT_FALSE(engine.should_broadcast_flag(1000U));
}

TEST(EventFlagSyncTest, IsolatesPerPeerSnapshotsAndRetransmitsOnlyMissingChunks) {
    using namespace std::chrono_literals;
    const auto t0 = EventFlagSyncEngine::Clock::now();

    EventFlagSyncEngine host(500ms, 3U);
    EventFlagSyncEngine guest_a(500ms);
    EventFlagSyncEngine guest_b(500ms);

    const std::vector<uint8_t> world_flags(35000, 0x5A);
    const auto batch_a = host.begin_outbound_snapshot(1001ULL, world_flags, t0, 16384);
    const auto batch_b = host.begin_outbound_snapshot(1002ULL, world_flags, t0, 16384);
    ASSERT_TRUE(batch_a.is_ok());
    ASSERT_TRUE(batch_b.is_ok());
    ASSERT_EQ(batch_a.value().size(), 3U);
    EXPECT_FALSE(host.is_outbound_complete(1001ULL));
    EXPECT_FALSE(host.is_outbound_complete(1002ULL));

    // Guest A receives chunks 0 and 2 (chunk 1 lost)
    for (std::size_t idx : {0U, 2U}) {
        const auto res = guest_a.on_inbound_chunk(batch_a.value()[idx]);
        ASSERT_TRUE(res.is_ok());
        ASSERT_TRUE(res.value().ack_to_send.has_value());
        EXPECT_FALSE(res.value().completed_snapshot.has_value());
        host.on_snapshot_ack(1001ULL, *res.value().ack_to_send);
    }

    // Guest B still has all 3 chunks un-ACK'd (not clobbered by Guest A)
    EXPECT_EQ(host.collect_retransmits(1001ULL, t0 + 600ms).size(), 1U);
    EXPECT_EQ(host.collect_retransmits(1002ULL, t0 + 600ms).size(), 3U);

    // Deliver missing chunk #1 to Guest A
    const auto done_a = guest_a.on_inbound_chunk(batch_a.value()[1]);
    ASSERT_TRUE(done_a.is_ok());
    ASSERT_TRUE(done_a.value().completed_snapshot.has_value());
    EXPECT_EQ(*done_a.value().completed_snapshot, world_flags);
    ASSERT_TRUE(done_a.value().ack_to_send.has_value());
    host.on_snapshot_ack(1001ULL, *done_a.value().ack_to_send);

    EXPECT_TRUE(host.is_outbound_complete(1001ULL));
    EXPECT_FALSE(host.is_outbound_complete(1002ULL));

    // Deliver all chunks to Guest B
    for (const auto& c : batch_b.value()) {
        const auto r = guest_b.on_inbound_chunk(c);
        ASSERT_TRUE(r.is_ok());
        ASSERT_TRUE(r.value().ack_to_send.has_value());
        host.on_snapshot_ack(1002ULL, *r.value().ack_to_send);
    }
    EXPECT_TRUE(host.is_outbound_complete(1002ULL));
}

}  // namespace
}  // namespace tetherless::features
