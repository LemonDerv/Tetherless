#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

namespace tetherless::features {

// Verified field offsets inside Elden Ring's `CS::CSFD4VirtualMemoryFlag`:
//   +0x1C : uint32_t flag_divisor
//   +0x20 : uint32_t block_size
//   +0x24 : uint32_t block_count
//   +0x28 : uint8_t* flag_memory_buffer  (size = block_size * block_count)
constexpr std::size_t offset_event_flag_divisor = 0x1C;
constexpr std::size_t offset_event_flag_block_size = 0x20;
constexpr std::size_t offset_event_flag_block_count = 0x24;
constexpr std::size_t offset_event_flag_buffer_ptr = 0x28;

struct EventFlagMemoryDescriptor {
    uint32_t block_size{0};
    uint32_t block_count{0};
    uint8_t* buffer{nullptr};
    std::size_t total_bytes{0};
};

// Safely validates (block_size, block_count, buffer) against overflow and protocol snapshot caps.
[[nodiscard]] std::optional<EventFlagMemoryDescriptor> validate_event_flag_memory(
    uint32_t block_size,
    uint32_t block_count,
    uint8_t* buffer) noexcept;

// Reads the live descriptor fields from a captured `CSFD4VirtualMemoryFlag` instance pointer.
[[nodiscard]] std::optional<EventFlagMemoryDescriptor> inspect_event_flag_man(
    uintptr_t event_flag_man_addr) noexcept;

// Copies the entire world event-flag bitfield out of `desc` into a byte vector.
[[nodiscard]] std::vector<uint8_t> capture_event_flag_snapshot(
    const EventFlagMemoryDescriptor& desc);

// Applies a complete host event-flag snapshot into `desc` ONLY on exact byte-length match.
[[nodiscard]] bool apply_event_flag_snapshot(
    const EventFlagMemoryDescriptor& desc,
    std::span<const uint8_t> snapshot) noexcept;

// Thread-local recursion guard so applying remote event-flag deltas via SetFlag
// never re-broadcasts the same flag back onto the network.
class ScopedRemoteFlagApplyGuard {
public:
    ScopedRemoteFlagApplyGuard() noexcept;
    ~ScopedRemoteFlagApplyGuard() noexcept;

    ScopedRemoteFlagApplyGuard(const ScopedRemoteFlagApplyGuard&) = delete;
    ScopedRemoteFlagApplyGuard& operator=(const ScopedRemoteFlagApplyGuard&) = delete;
};

[[nodiscard]] bool is_applying_remote_event_flag() noexcept;

}  // namespace tetherless::features
