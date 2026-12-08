#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>
#include <span>
#include <vector>

namespace tetherless::net {

// Matches Elden Ring's SteamConnectionManager::PollP2P datagram bounds (2 .. 0x4B0 bytes).
constexpr std::size_t min_vanilla_datagram_bytes = 2;
constexpr std::size_t max_vanilla_datagram_bytes = 0x4B0;

struct VanillaRelayFrame {
    uint64_t sender_steam_id{0};
    std::vector<uint8_t> payload{};
};

struct VanillaRelayStats {
    uint64_t outbound_relayed{0};
    uint64_t inbound_queued{0};
    uint64_t inbound_delivered{0};
    uint64_t inbound_dropped{0};
};

// Thread-safe, bounded queue decoupling Tetherless's Steam P2P pump from Elden Ring's
// SteamConnectionManager network thread so inbound vanilla frames are always injected on
// the game's own network thread.
class VanillaRelayQueue {
public:
    explicit VanillaRelayQueue(std::size_t max_frames = 512)
        : max_frames_(max_frames == 0 ? 1 : max_frames) {}

    VanillaRelayQueue(const VanillaRelayQueue&) = delete;
    VanillaRelayQueue& operator=(const VanillaRelayQueue&) = delete;
    VanillaRelayQueue(VanillaRelayQueue&&) = delete;
    VanillaRelayQueue& operator=(VanillaRelayQueue&&) = delete;

    // Enqueues an inbound vanilla datagram (validates sender != 0 and 2 <= len <= 0x4B0).
    // Drops oldest frame if full so a flooded peer can never cause unbounded heap growth.
    [[nodiscard]] bool enqueue_inbound(uint64_t sender_steam_id, std::span<const uint8_t> payload);

    // Drains up to `max_count` frames for delivery on Elden Ring's network thread.
    [[nodiscard]] std::vector<VanillaRelayFrame> drain_inbound(std::size_t max_count);

    void record_outbound_relayed() noexcept;
    void record_inbound_delivered(uint64_t count = 1) noexcept;
    void clear();

    [[nodiscard]] std::size_t queued_count() const;
    [[nodiscard]] VanillaRelayStats stats() const noexcept;

private:
    mutable std::mutex mutex_{};
    std::size_t max_frames_;
    std::deque<VanillaRelayFrame> queue_{};
    std::atomic<uint64_t> outbound_relayed_{0};
    std::atomic<uint64_t> inbound_queued_{0};
    std::atomic<uint64_t> inbound_delivered_{0};
    std::atomic<uint64_t> inbound_dropped_{0};
};

}  // namespace tetherless::net
