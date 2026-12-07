#include <gtest/gtest.h>

#include <algorithm>
#include <numeric>
#include <vector>

#include "net/protocol.hpp"

namespace tetherless::net {
namespace {

TEST(ProtocolTest, EncodesAndDecodesCleanZeroInitializedHeader) {
    const std::vector<uint8_t> payload{0xDE, 0xAD, 0xBE, 0xEF};
    const auto encoded = encode_packet(
        Channel::control,
        PacketId::event_flag_delta,
        42U,
        static_cast<uint8_t>(PacketFlags::reliable),
        payload);

    ASSERT_TRUE(encoded.is_ok()) << encoded.error();
    ASSERT_EQ(encoded.value().size(), wire_header_size + payload.size());
    EXPECT_EQ(encoded.value()[5], 0U);

    const auto decoded = decode_packet(encoded.value());
    ASSERT_TRUE(decoded.is_ok()) << decoded.error();
    EXPECT_EQ(decoded.value().header.magic, protocol_magic);
    EXPECT_EQ(decoded.value().header.version, protocol_version);
    EXPECT_EQ(decoded.value().header.channel, Channel::control);
    EXPECT_EQ(decoded.value().header.packet_id, PacketId::event_flag_delta);
    EXPECT_EQ(decoded.value().header.sequence, 42U);
    EXPECT_EQ(decoded.value().header.reserved, 0U);
    EXPECT_EQ(decoded.value().payload, payload);
}

TEST(ProtocolTest, RejectsMalformedReservedChannelAndTruncatedPackets) {
    const std::vector<uint8_t> tiny{0x4C, 0x54};
    EXPECT_TRUE(decode_packet(tiny).is_err());

    const std::vector<uint8_t> payload{1, 2, 3, 4};
    auto encoded = encode_packet(Channel::control, PacketId::session_handshake, 1, 0, payload);
    ASSERT_TRUE(encoded.is_ok());

    auto bad_reserved = encoded.value();
    bad_reserved[5] = 0x7F;
    EXPECT_TRUE(decode_packet(bad_reserved).is_err());

    auto bad_channel = encoded.value();
    bad_channel[3] = 0x99;
    EXPECT_TRUE(decode_packet(bad_channel).is_err());

    auto truncated = encoded.value();
    truncated.pop_back();
    EXPECT_TRUE(decode_packet(truncated).is_err());

    std::vector<uint8_t> huge(max_single_packet_payload + 1, 0xAB);
    EXPECT_TRUE(encode_packet(Channel::control, PacketId::event_flag_snapshot_chunk, 1, 0, huge).is_err());
}

TEST(ProtocolTest, RejectsZeroSnapshotIdAndMemoryExhaustionChunks) {
    const std::vector<uint8_t> blob{1, 2, 3, 4};
    EXPECT_TRUE(split_snapshot(0U, blob).is_err());

    SnapshotReassembler reassembler;
    SnapshotChunk bad_chunk{1U, 4U, 0U, 100U, {1, 2}};  // chunk_count > total_bytes
    EXPECT_TRUE(reassembler.accept_chunk(bad_chunk).is_err());

    const SnapshotAck ack{5U, 2U, 0U};
    const auto ack_bytes = encode_snapshot_ack(ack);
    const auto decoded_ack = decode_snapshot_ack(ack_bytes);
    ASSERT_TRUE(decoded_ack.is_ok());
    EXPECT_EQ(decoded_ack.value().snapshot_id, 5U);
    EXPECT_EQ(decoded_ack.value().chunk_index, 2U);
}

TEST(ProtocolTest, SplitsAndReassemblesLargeSnapshotOutOfOrder) {
    std::vector<uint8_t> blob(100000);
    std::iota(blob.begin(), blob.end(), uint8_t{0});

    const auto split = split_snapshot(7U, blob, 16384);
    ASSERT_TRUE(split.is_ok()) << split.error();
    ASSERT_EQ(split.value().size(), 7U);

    std::vector<SnapshotChunk> reversed = split.value();
    std::reverse(reversed.begin(), reversed.end());
    reversed.insert(reversed.begin() + 2, reversed[0]);

    SnapshotReassembler reassembler;
    std::optional<std::vector<uint8_t>> final_blob;
    for (const auto& chunk : reversed) {
        const auto wire = encode_snapshot_chunk(chunk);
        const auto decoded = decode_snapshot_chunk(wire);
        ASSERT_TRUE(decoded.is_ok());

        auto res = reassembler.accept_chunk(decoded.value());
        ASSERT_TRUE(res.is_ok()) << res.error();
        if (res.value().has_value()) {
            final_blob = std::move(res.value());
        }
    }

    ASSERT_TRUE(final_blob.has_value());
    EXPECT_EQ(*final_blob, blob);
}

}  // namespace
}  // namespace tetherless::net
