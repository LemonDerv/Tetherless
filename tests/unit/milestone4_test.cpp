#include "features/event_flag_memory.hpp"
#include "game/game_functions.hpp"
#include "game/main_thread_queue.hpp"
#include "net/vanilla_relay.hpp"

#include <array>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <vector>

#include <gtest/gtest.h>

namespace tetherless {
namespace {

TEST(VanillaRelayQueueTest, ValidatesBoundsDropsOldestAndTracksStats) {
    net::VanillaRelayQueue q(2);
    const std::vector<uint8_t> ok_pkt{0x01, 0x02, 0x03};
    const std::array<uint8_t, 1> tiny_pkt{0x01};
    const std::vector<uint8_t> oversized(net::max_vanilla_datagram_bytes + 1, 0xAA);

    EXPECT_FALSE(q.enqueue_inbound(0, ok_pkt));
    EXPECT_FALSE(q.enqueue_inbound(1001, {}));
    EXPECT_FALSE(q.enqueue_inbound(1001, tiny_pkt));
    EXPECT_FALSE(q.enqueue_inbound(1001, oversized));
    EXPECT_EQ(q.queued_count(), 0U);
    EXPECT_EQ(q.stats().inbound_dropped, 4U);

    const std::array<uint8_t, 2> p1{0x10, 0x00};
    const std::array<uint8_t, 2> p2{0x20, 0x00};
    const std::array<uint8_t, 2> p3{0x30, 0x00};
    EXPECT_TRUE(q.enqueue_inbound(1001, p1));
    EXPECT_TRUE(q.enqueue_inbound(1002, p2));
    EXPECT_TRUE(q.enqueue_inbound(1003, p3));  // Drops oldest (1001)
    EXPECT_EQ(q.queued_count(), 2U);
    EXPECT_EQ(q.stats().inbound_dropped, 5U);

    const auto drained = q.drain_inbound(10);
    ASSERT_EQ(drained.size(), 2U);
    EXPECT_EQ(drained[0].sender_steam_id, 1002ULL);
    EXPECT_EQ(drained[1].sender_steam_id, 1003ULL);

    q.record_outbound_relayed();
    q.record_inbound_delivered(2);
    const auto st = q.stats();
    EXPECT_EQ(st.outbound_relayed, 1U);
    EXPECT_EQ(st.inbound_delivered, 2U);
}

TEST(EventFlagMemoryTest, ValidatesDescriptorCapturesAppliesAndGuardsRecursion) {
    std::array<uint8_t, 64> raw_flags{};
    for (std::size_t i = 0; i < raw_flags.size(); ++i) {
        raw_flags[i] = static_cast<uint8_t>(i + 1);
    }

    // Fake CSFD4VirtualMemoryFlag memory layout (+0x20=block_size, +0x24=block_count, +0x28=buffer)
    alignas(8) std::array<uint8_t, 0x40> fake_flag_man{};
    const uint32_t block_size = 16;
    const uint32_t block_count = 4;
    uint8_t* buf_ptr = raw_flags.data();
    std::memcpy(fake_flag_man.data() + features::offset_event_flag_block_size, &block_size, 4);
    std::memcpy(fake_flag_man.data() + features::offset_event_flag_block_count, &block_count, 4);
    std::memcpy(fake_flag_man.data() + features::offset_event_flag_buffer_ptr, &buf_ptr, sizeof(buf_ptr));

    const auto desc = features::inspect_event_flag_man(reinterpret_cast<uintptr_t>(fake_flag_man.data()));
    ASSERT_TRUE(desc.has_value());
    EXPECT_EQ(desc->total_bytes, 64U);

    const auto snap = features::capture_event_flag_snapshot(*desc);
    ASSERT_EQ(snap.size(), 64U);
    EXPECT_EQ(snap[0], 1U);
    EXPECT_EQ(snap[63], 64U);

    // Reject size mismatch; accept exact-size snapshot
    EXPECT_FALSE(features::apply_event_flag_snapshot(*desc, std::vector<uint8_t>(63, 0xFF)));
    std::vector<uint8_t> host_snap(64, 0xAB);
    EXPECT_TRUE(features::apply_event_flag_snapshot(*desc, host_snap));
    EXPECT_EQ(raw_flags[0], 0xABU);
    EXPECT_EQ(raw_flags[63], 0xABU);

    // Reject overflow / excessive size (> 8 MiB)
    EXPECT_FALSE(features::validate_event_flag_memory(0x100000U, 0x1000U, raw_flags.data()).has_value());
    EXPECT_FALSE(features::validate_event_flag_memory(16, 4, nullptr).has_value());

    // Thread-local recursion guard supports nesting
    EXPECT_FALSE(features::is_applying_remote_event_flag());
    {
        features::ScopedRemoteFlagApplyGuard outer;
        EXPECT_TRUE(features::is_applying_remote_event_flag());
        {
            features::ScopedRemoteFlagApplyGuard inner;
            EXPECT_TRUE(features::is_applying_remote_event_flag());
        }
        EXPECT_TRUE(features::is_applying_remote_event_flag());
    }
    EXPECT_FALSE(features::is_applying_remote_event_flag());
}

TEST(MainThreadActionQueueTest, DrainsPriorityFirstAndAllowsReentrantEnqueue) {
    game::MainThreadActionQueue q(2, 4);
    std::vector<int> order;

    EXPECT_TRUE(q.enqueue([&](void* mgr) {
        EXPECT_NE(mgr, nullptr);
        order.push_back(1);
        // Re-entrant enqueue proves mutex is NOT held during action execution
        EXPECT_TRUE(q.enqueue([&](void*) { order.push_back(3); }));
    }));
    EXPECT_TRUE(q.enqueue([&](void*) { order.push_back(2); }));
    // Normal queue is now full (cap=2), but priority lane MUST still accept critical session commands!
    EXPECT_FALSE(q.enqueue([&](void*) { order.push_back(99); }));
    EXPECT_TRUE(q.enqueue_priority([&](void*) { order.push_back(0); }));

    int dummy_mgr = 42;
    EXPECT_EQ(q.drain_and_execute(&dummy_mgr, 2), 2U);
    EXPECT_EQ(order, (std::vector<int>{0, 1}));
    EXPECT_EQ(q.pending_count(), 2U);

    EXPECT_EQ(q.drain_and_execute(&dummy_mgr, 4), 2U);
    EXPECT_EQ(order, (std::vector<int>{0, 1, 2, 3}));
}

TEST(MainThreadActionQueueTest, ReentrantPriorityRetryDefersStrictlyToNextFrame) {
    game::MainThreadActionQueue q(4, 4);
    int frame_runs = 0;

    std::function<void(int)> schedule_retry = [&](int remaining) {
        ASSERT_TRUE(q.enqueue_priority([&, remaining](void*) {
            ++frame_runs;
            if (remaining > 0) {
                schedule_retry(remaining - 1);
            }
        }));
    };

    schedule_retry(2);
    int dummy_mgr = 1;
    // Each drain_and_execute snapshots its batch first, so a re-queued priority retry
    // MUST NOT run again in the same frame even when max_per_frame is large (32).
    EXPECT_EQ(q.drain_and_execute(&dummy_mgr, 32), 1U);
    EXPECT_EQ(frame_runs, 1);
    EXPECT_EQ(q.drain_and_execute(&dummy_mgr, 32), 1U);
    EXPECT_EQ(frame_runs, 2);
    EXPECT_EQ(q.drain_and_execute(&dummy_mgr, 32), 1U);
    EXPECT_EQ(frame_runs, 3);
    EXPECT_EQ(q.pending_count(), 0U);
}

TEST(GameFunctionsTest, ResolvesAllLiveEldenRingMilestone4TargetsWhenInstalled) {
    const std::filesystem::path game_path =
        R"(C:\Program Files (x86)\Steam\steamapps\common\ELDEN RING\Game\eldenring.exe)";
    if (!std::filesystem::exists(game_path)) {
        GTEST_SKIP() << "eldenring.exe not installed at default Steam path";
    }

    std::ifstream in(game_path, std::ios::binary | std::ios::ate);
    ASSERT_TRUE(in.is_open());
    const auto size = static_cast<std::size_t>(in.tellg());
    in.seekg(0, std::ios::beg);
    std::vector<uint8_t> bytes(size);
    ASSERT_TRUE(in.read(reinterpret_cast<char*>(bytes.data()), static_cast<std::streamsize>(size)));

    auto pe = game::parse_pe64_image(bytes, 0x140000000ULL, game::ImageLayout::raw_file);
    ASSERT_TRUE(pe) << pe.error();

    auto conn_vt = game::resolve_rtti_vtable(pe.value(), ".?AVSteamConnectionManager@DLNW3D@@");
    ASSERT_TRUE(conn_vt) << conn_vt.error();
    auto sess_vt = game::resolve_rtti_vtable(pe.value(), ".?AVCSSessionManagerImp@CS@@");
    ASSERT_TRUE(sess_vt) << sess_vt.error();

    const auto fns = game::resolve_game_functions(pe.value(), conn_vt.value(), sess_vt.value());
    EXPECT_TRUE(fns.has_steam_relay_targets());
    EXPECT_TRUE(fns.has_event_flag_targets());
    EXPECT_TRUE(fns.has_session_lifecycle_targets());
    EXPECT_TRUE(fns.has_offline_socket_init_targets());
    EXPECT_NE(fns.session_mgr_global_va, 0U);
    EXPECT_NE(fns.steam_conn_mgr_send_p2p_va, 0U);
    EXPECT_NE(fns.steam_conn_mgr_poll_p2p_va, 0U);
    EXPECT_NE(fns.steam_conn_find_or_create_va, 0U);
    EXPECT_NE(fns.steam_conn_deliver_inbound_va, 0U);
    EXPECT_NE(fns.event_flag_set_va, 0U);
    EXPECT_NE(fns.event_flag_get_va, 0U);
    EXPECT_NE(fns.session_mgr_update_va, 0U);
    EXPECT_NE(fns.session_mgr_create_va, 0U);
    EXPECT_NE(fns.session_mgr_join_va, 0U);
    EXPECT_NE(fns.session_mgr_leave_va, 0U);
    EXPECT_NE(fns.session_sockets_set_enabled_va, 0U);
    EXPECT_NE(fns.session_sockets_init_va, 0U);
    EXPECT_NE(fns.session_set_on_be_join_va, 0U);
}

}  // namespace
}  // namespace tetherless
