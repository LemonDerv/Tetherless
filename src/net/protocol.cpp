#include "net/protocol.hpp"

#include <algorithm>

namespace tetherless::net {

namespace {

void write_u16_le(std::vector<uint8_t>& out, uint16_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
}

void write_u32_le(std::vector<uint8_t>& out, uint32_t v) {
    out.push_back(static_cast<uint8_t>(v & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
    out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
}

uint16_t read_u16_le(std::span<const uint8_t> buf, std::size_t offset) noexcept {
    return static_cast<uint16_t>(
        static_cast<uint16_t>(buf[offset]) |
        static_cast<uint16_t>(static_cast<uint16_t>(buf[offset + 1]) << 8U));
}

uint32_t read_u32_le(std::span<const uint8_t> buf, std::size_t offset) noexcept {
    return static_cast<uint32_t>(buf[offset]) |
           (static_cast<uint32_t>(buf[offset + 1]) << 8U) |
           (static_cast<uint32_t>(buf[offset + 2]) << 16U) |
           (static_cast<uint32_t>(buf[offset + 3]) << 24U);
}

bool is_valid_channel(uint8_t raw_ch) noexcept {
    switch (static_cast<Channel>(raw_ch)) {
        case Channel::control:
        case Channel::game_unreliable:
        case Channel::game_reliable:
        case Channel::voice:
            return true;
    }
    return false;
}

bool is_valid_packet_id(uint16_t raw_id) noexcept {
    switch (static_cast<PacketId>(raw_id)) {
        case PacketId::vanilla_game_relay:
        case PacketId::session_handshake:
        case PacketId::session_settings:
        case PacketId::event_flag_snapshot_chunk:
        case PacketId::event_flag_snapshot_ack:
        case PacketId::event_flag_delta:
        case PacketId::event_flag_group_trigger:
        case PacketId::buddy_sync:
        case PacketId::speffect_remove:
        case PacketId::bonfire_warp_sync:
        case PacketId::game_state_toggle:
        case PacketId::voice_frame:
            return true;
    }
    return false;
}

}  // namespace

core::Result<std::vector<uint8_t>> encode_packet(
    Channel channel,
    PacketId packet_id,
    uint32_t sequence,
    uint8_t flags,
    std::span<const uint8_t> payload) {
    if (payload.size() > max_single_packet_payload) {
        return core::Result<std::vector<uint8_t>>::err(
            "Payload exceeds max_single_packet_payload; use chunked snapshot transfer");
    }

    std::vector<uint8_t> out;
    out.reserve(wire_header_size + payload.size());

    write_u16_le(out, protocol_magic);
    out.push_back(protocol_version);
    out.push_back(static_cast<uint8_t>(channel));
    out.push_back(flags);
    out.push_back(0U);  // reserved: always zero
    write_u16_le(out, static_cast<uint16_t>(packet_id));
    write_u32_le(out, sequence);
    write_u32_le(out, static_cast<uint32_t>(payload.size()));

    out.insert(out.end(), payload.begin(), payload.end());
    return core::Result<std::vector<uint8_t>>::ok(std::move(out));
}

core::Result<DecodedPacket> decode_packet(std::span<const uint8_t> raw) {
    if (raw.size() < wire_header_size) {
        return core::Result<DecodedPacket>::err("Packet shorter than 16-byte wire header");
    }

    WireHeader hdr{};
    hdr.magic = read_u16_le(raw, 0);
    hdr.version = raw[2];
    const uint8_t raw_channel = raw[3];
    hdr.flags = raw[4];
    hdr.reserved = raw[5];
    const uint16_t raw_pid = read_u16_le(raw, 6);
    hdr.sequence = read_u32_le(raw, 8);
    hdr.payload_size = read_u32_le(raw, 12);

    if (hdr.magic != protocol_magic) {
        return core::Result<DecodedPacket>::err("Invalid protocol magic");
    }
    if (hdr.version != protocol_version) {
        return core::Result<DecodedPacket>::err("Unsupported protocol version");
    }
    if (hdr.reserved != 0) {
        return core::Result<DecodedPacket>::err("Non-zero reserved byte in wire header");
    }
    if (!is_valid_channel(raw_channel)) {
        return core::Result<DecodedPacket>::err("Unknown wire channel");
    }
    if (!is_valid_packet_id(raw_pid)) {
        return core::Result<DecodedPacket>::err("Unknown packet_id");
    }
    if (hdr.payload_size > max_single_packet_payload) {
        return core::Result<DecodedPacket>::err("Payload length exceeds protocol maximum");
    }
    if (raw.size() != wire_header_size + hdr.payload_size) {
        return core::Result<DecodedPacket>::err("Packet truncated or trailing garbage present");
    }

    hdr.channel = static_cast<Channel>(raw_channel);
    hdr.packet_id = static_cast<PacketId>(raw_pid);

    DecodedPacket pkt{};
    pkt.header = hdr;
    pkt.payload.assign(raw.begin() + static_cast<std::ptrdiff_t>(wire_header_size), raw.end());
    return core::Result<DecodedPacket>::ok(std::move(pkt));
}

core::Result<std::vector<SnapshotChunk>> split_snapshot(
    uint32_t snapshot_id,
    std::span<const uint8_t> full_blob,
    std::size_t chunk_size) {
    if (snapshot_id == 0) {
        return core::Result<std::vector<SnapshotChunk>>::err("snapshot_id must be non-zero");
    }
    if (full_blob.empty()) {
        return core::Result<std::vector<SnapshotChunk>>::err("Cannot split empty snapshot");
    }
    if (full_blob.size() > max_snapshot_total_bytes) {
        return core::Result<std::vector<SnapshotChunk>>::err("Snapshot exceeds maximum allowed size");
    }
    if (chunk_size == 0 || chunk_size > max_single_packet_payload - 12) {
        return core::Result<std::vector<SnapshotChunk>>::err("Invalid chunk size");
    }

    const std::size_t count = (full_blob.size() + chunk_size - 1) / chunk_size;
    if (count > UINT16_MAX) {
        return core::Result<std::vector<SnapshotChunk>>::err("Too many chunks for snapshot");
    }

    std::vector<SnapshotChunk> chunks;
    chunks.reserve(count);

    for (std::size_t i = 0; i < count; ++i) {
        const std::size_t offset = i * chunk_size;
        const std::size_t len = std::min(chunk_size, full_blob.size() - offset);

        SnapshotChunk chunk{};
        chunk.snapshot_id = snapshot_id;
        chunk.total_bytes = static_cast<uint32_t>(full_blob.size());
        chunk.chunk_index = static_cast<uint16_t>(i);
        chunk.chunk_count = static_cast<uint16_t>(count);
        chunk.data.assign(full_blob.begin() + static_cast<std::ptrdiff_t>(offset),
                          full_blob.begin() + static_cast<std::ptrdiff_t>(offset + len));
        chunks.push_back(std::move(chunk));
    }
    return core::Result<std::vector<SnapshotChunk>>::ok(std::move(chunks));
}

std::vector<uint8_t> encode_snapshot_chunk(const SnapshotChunk& chunk) {
    std::vector<uint8_t> out;
    out.reserve(12 + chunk.data.size());
    write_u32_le(out, chunk.snapshot_id);
    write_u32_le(out, chunk.total_bytes);
    write_u16_le(out, chunk.chunk_index);
    write_u16_le(out, chunk.chunk_count);
    out.insert(out.end(), chunk.data.begin(), chunk.data.end());
    return out;
}

core::Result<SnapshotChunk> decode_snapshot_chunk(std::span<const uint8_t> payload) {
    if (payload.size() < 12) {
        return core::Result<SnapshotChunk>::err("Snapshot chunk payload shorter than 12 bytes");
    }
    SnapshotChunk chunk{};
    chunk.snapshot_id = read_u32_le(payload, 0);
    chunk.total_bytes = read_u32_le(payload, 4);
    chunk.chunk_index = read_u16_le(payload, 8);
    chunk.chunk_count = read_u16_le(payload, 10);

    if (chunk.snapshot_id == 0) {
        return core::Result<SnapshotChunk>::err("snapshot_id must be non-zero");
    }
    if (chunk.chunk_count == 0 || chunk.chunk_index >= chunk.chunk_count) {
        return core::Result<SnapshotChunk>::err("Invalid snapshot chunk index/count");
    }
    if (chunk.total_bytes == 0 || chunk.total_bytes > max_snapshot_total_bytes) {
        return core::Result<SnapshotChunk>::err("Invalid snapshot total_bytes");
    }
    if (chunk.chunk_count > chunk.total_bytes) {
        return core::Result<SnapshotChunk>::err("Chunk count exceeds declared total_bytes");
    }

    chunk.data.assign(payload.begin() + 12, payload.end());
    if (chunk.data.empty() || chunk.data.size() > chunk.total_bytes) {
        return core::Result<SnapshotChunk>::err("Invalid snapshot chunk payload length");
    }
    return core::Result<SnapshotChunk>::ok(std::move(chunk));
}

std::vector<uint8_t> encode_snapshot_ack(const SnapshotAck& ack) {
    std::vector<uint8_t> out;
    out.reserve(8);
    write_u32_le(out, ack.snapshot_id);
    write_u16_le(out, ack.chunk_index);
    write_u16_le(out, 0U);
    return out;
}

core::Result<SnapshotAck> decode_snapshot_ack(std::span<const uint8_t> payload) {
    if (payload.size() != 8) {
        return core::Result<SnapshotAck>::err("Snapshot ACK must be exactly 8 bytes");
    }
    SnapshotAck ack{};
    ack.snapshot_id = read_u32_le(payload, 0);
    ack.chunk_index = read_u16_le(payload, 4);
    ack.reserved = read_u16_le(payload, 6);
    if (ack.snapshot_id == 0) {
        return core::Result<SnapshotAck>::err("SnapshotAck snapshot_id must be non-zero");
    }
    if (ack.reserved != 0) {
        return core::Result<SnapshotAck>::err("Non-zero reserved field in SnapshotAck");
    }
    return core::Result<SnapshotAck>::ok(ack);
}

void SnapshotReassembler::reset() noexcept {
    has_active_snapshot_ = false;
    active_snapshot_id_ = 0;
    expected_total_bytes_ = 0;
    received_bytes_ = 0;
    expected_chunk_count_ = 0;
    received_count_ = 0;
    received_mask_.clear();
    chunks_.clear();
}

core::Result<std::optional<std::vector<uint8_t>>> SnapshotReassembler::accept_chunk(
    const SnapshotChunk& chunk) {
    if (chunk.snapshot_id == 0) {
        return core::Result<std::optional<std::vector<uint8_t>>>::err("snapshot_id must be non-zero");
    }
    if (chunk.chunk_count == 0 || chunk.chunk_index >= chunk.chunk_count) {
        return core::Result<std::optional<std::vector<uint8_t>>>::err("Chunk index out of range");
    }
    if (chunk.total_bytes == 0 || chunk.total_bytes > max_snapshot_total_bytes) {
        return core::Result<std::optional<std::vector<uint8_t>>>::err("Snapshot size out of range");
    }
    if (chunk.chunk_count > chunk.total_bytes || chunk.data.empty() || chunk.data.size() > chunk.total_bytes) {
        return core::Result<std::optional<std::vector<uint8_t>>>::err("Malformed snapshot chunk bounds");
    }

    // Newer snapshot supersedes any incomplete previous snapshot
    if (!has_active_snapshot_ || chunk.snapshot_id > active_snapshot_id_) {
        has_active_snapshot_ = true;
        active_snapshot_id_ = chunk.snapshot_id;
        expected_total_bytes_ = chunk.total_bytes;
        received_bytes_ = 0;
        expected_chunk_count_ = chunk.chunk_count;
        received_count_ = 0;
        received_mask_.assign(chunk.chunk_count, false);
        chunks_.assign(chunk.chunk_count, {});
    } else if (chunk.snapshot_id < active_snapshot_id_) {
        // Stale chunk from an older snapshot: ignore cleanly
        return core::Result<std::optional<std::vector<uint8_t>>>::ok(std::nullopt);
    } else if (chunk.chunk_count != expected_chunk_count_ || chunk.total_bytes != expected_total_bytes_) {
        return core::Result<std::optional<std::vector<uint8_t>>>::err(
            "Inconsistent snapshot metadata for active snapshot_id");
    }

    if (!received_mask_[chunk.chunk_index]) {
        if (chunk.data.size() > expected_total_bytes_ - received_bytes_) {
            reset();
            return core::Result<std::optional<std::vector<uint8_t>>>::err(
                "Cumulative chunk bytes exceed declared total_bytes");
        }
        received_bytes_ += static_cast<uint32_t>(chunk.data.size());
        chunks_[chunk.chunk_index] = chunk.data;
        received_mask_[chunk.chunk_index] = true;
        ++received_count_;
    }

    if (received_count_ < expected_chunk_count_) {
        return core::Result<std::optional<std::vector<uint8_t>>>::ok(std::nullopt);
    }

    if (received_bytes_ != expected_total_bytes_) {
        reset();
        return core::Result<std::optional<std::vector<uint8_t>>>::err(
            "Reassembled snapshot byte count does not match declared total_bytes");
    }

    std::vector<uint8_t> combined;
    combined.reserve(expected_total_bytes_);
    for (const auto& c : chunks_) {
        combined.insert(combined.end(), c.begin(), c.end());
    }
    reset();
    return core::Result<std::optional<std::vector<uint8_t>>>::ok(std::move(combined));
}

}  // namespace tetherless::net
