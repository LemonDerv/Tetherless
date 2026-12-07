#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

#include "core/result.hpp"

namespace tetherless::net {

constexpr uint16_t protocol_magic = 0x544C;  // "TL"
constexpr uint8_t protocol_version = 1;
constexpr std::size_t wire_header_size = 16;
constexpr std::size_t max_single_packet_payload = 64 * 1024;
constexpr std::size_t default_chunk_payload_size = 16 * 1024;
constexpr std::size_t max_snapshot_total_bytes = 8 * 1024 * 1024;  // 8 MiB safety cap

enum class Channel : uint8_t {
    control = 1,
    game_unreliable = 5,
    game_reliable = 6,
    voice = 7,
};

enum class PacketId : uint16_t {
    vanilla_game_relay = 0x00,
    session_handshake = 0x01,
    session_settings = 0x02,
    event_flag_snapshot_chunk = 0x10,
    event_flag_snapshot_ack = 0x13,
    event_flag_delta = 0x11,
    event_flag_group_trigger = 0x12,
    buddy_sync = 0x15,
    speffect_remove = 0x1B,
    bonfire_warp_sync = 0x20,
    game_state_toggle = 0x21,
    voice_frame = 0xFA,
};

enum class PacketFlags : uint8_t {
    none = 0,
    reliable = 1 << 0,
    compressed = 1 << 1,
};

struct WireHeader {
    uint16_t magic{protocol_magic};
    uint8_t version{protocol_version};
    Channel channel{Channel::control};
    uint8_t flags{0};
    uint8_t reserved{0};  // Always zero-initialized (fixes ersc.dll uninitialized byte +2)
    PacketId packet_id{PacketId::vanilla_game_relay};
    uint32_t sequence{0};
    uint32_t payload_size{0};
};

struct DecodedPacket {
    WireHeader header{};
    std::vector<uint8_t> payload{};
};

struct SnapshotChunk {
    uint32_t snapshot_id{0};
    uint32_t total_bytes{0};
    uint16_t chunk_index{0};
    uint16_t chunk_count{0};
    std::vector<uint8_t> data{};
};

struct SnapshotAck {
    uint32_t snapshot_id{0};
    uint16_t chunk_index{0};
    uint16_t reserved{0};
};

[[nodiscard]] core::Result<std::vector<uint8_t>> encode_packet(
    Channel channel,
    PacketId packet_id,
    uint32_t sequence,
    uint8_t flags,
    std::span<const uint8_t> payload);

[[nodiscard]] core::Result<DecodedPacket> decode_packet(std::span<const uint8_t> raw);

[[nodiscard]] core::Result<std::vector<SnapshotChunk>> split_snapshot(
    uint32_t snapshot_id,
    std::span<const uint8_t> full_blob,
    std::size_t chunk_size = default_chunk_payload_size);

[[nodiscard]] std::vector<uint8_t> encode_snapshot_chunk(const SnapshotChunk& chunk);
[[nodiscard]] core::Result<SnapshotChunk> decode_snapshot_chunk(std::span<const uint8_t> payload);

[[nodiscard]] std::vector<uint8_t> encode_snapshot_ack(const SnapshotAck& ack);
[[nodiscard]] core::Result<SnapshotAck> decode_snapshot_ack(std::span<const uint8_t> payload);

// Out-of-order, bounds-checked chunk reassembler (fixes Bug #2 silent single-packet drop).
class SnapshotReassembler {
public:
    [[nodiscard]] core::Result<std::optional<std::vector<uint8_t>>> accept_chunk(
        const SnapshotChunk& chunk);

    [[nodiscard]] uint32_t active_snapshot_id() const noexcept { return active_snapshot_id_; }
    [[nodiscard]] std::size_t received_chunk_count() const noexcept { return received_count_; }
    void reset() noexcept;

private:
    bool has_active_snapshot_{false};
    uint32_t active_snapshot_id_{0};
    uint32_t expected_total_bytes_{0};
    uint32_t received_bytes_{0};
    uint16_t expected_chunk_count_{0};
    std::size_t received_count_{0};
    std::vector<bool> received_mask_{};
    std::vector<std::vector<uint8_t>> chunks_{};
};

}  // namespace tetherless::net
