#include "features/event_flag_memory.hpp"

#include <cstring>

#include "net/protocol.hpp"

namespace tetherless::features {

namespace {

thread_local uint32_t tl_remote_apply_depth = 0;

}  // namespace

std::optional<EventFlagMemoryDescriptor> validate_event_flag_memory(
    uint32_t block_size,
    uint32_t block_count,
    uint8_t* buffer) noexcept {
    if (buffer == nullptr || block_size == 0 || block_count == 0) {
        return std::nullopt;
    }
    const uint64_t total = static_cast<uint64_t>(block_size) * static_cast<uint64_t>(block_count);
    if (total == 0 || total > net::max_snapshot_total_bytes) {
        return std::nullopt;
    }
    return EventFlagMemoryDescriptor{
        block_size,
        block_count,
        buffer,
        static_cast<std::size_t>(total),
    };
}

std::optional<EventFlagMemoryDescriptor> inspect_event_flag_man(
    uintptr_t event_flag_man_addr) noexcept {
    if (event_flag_man_addr == 0) {
        return std::nullopt;
    }
    const auto* base = reinterpret_cast<const uint8_t*>(event_flag_man_addr);
    uint32_t block_size = 0;
    uint32_t block_count = 0;
    uint8_t* buffer = nullptr;
    std::memcpy(&block_size, base + offset_event_flag_block_size, sizeof(block_size));
    std::memcpy(&block_count, base + offset_event_flag_block_count, sizeof(block_count));
    std::memcpy(&buffer, base + offset_event_flag_buffer_ptr, sizeof(buffer));
    return validate_event_flag_memory(block_size, block_count, buffer);
}

std::vector<uint8_t> capture_event_flag_snapshot(const EventFlagMemoryDescriptor& desc) {
    if (desc.buffer == nullptr || desc.total_bytes == 0 ||
        desc.total_bytes > net::max_snapshot_total_bytes) {
        return {};
    }
    return std::vector<uint8_t>(desc.buffer, desc.buffer + desc.total_bytes);
}

bool apply_event_flag_snapshot(
    const EventFlagMemoryDescriptor& desc,
    std::span<const uint8_t> snapshot) noexcept {
    if (desc.buffer == nullptr || desc.total_bytes == 0 ||
        desc.total_bytes > net::max_snapshot_total_bytes ||
        snapshot.size() != desc.total_bytes) {
        return false;
    }
    std::memcpy(desc.buffer, snapshot.data(), desc.total_bytes);
    return true;
}

ScopedRemoteFlagApplyGuard::ScopedRemoteFlagApplyGuard() noexcept {
    ++tl_remote_apply_depth;
}

ScopedRemoteFlagApplyGuard::~ScopedRemoteFlagApplyGuard() noexcept {
    if (tl_remote_apply_depth > 0) {
        --tl_remote_apply_depth;
    }
}

bool is_applying_remote_event_flag() noexcept {
    return tl_remote_apply_depth > 0;
}

}  // namespace tetherless::features
