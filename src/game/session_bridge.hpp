#pragma once

#include <cstdint>
#include <span>

#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "game/hooks.hpp"
#include "net/peer_manager.hpp"

namespace open_coop::game {

// Coordinates game-engine hooks with PeerManager and EventFlagSyncEngine.
// Milestone 1 provides the lifecycle skeleton; Milestone 2 wires live eldenring.exe hooks.
class SessionBridge {
public:
    SessionBridge(core::Logger& logger,
                  net::PeerManager& peers,
                  features::EventFlagSyncEngine& flag_sync) noexcept
        : logger_(logger), peers_(peers), flag_sync_(flag_sync) {}

    [[nodiscard]] bool initialize(std::span<const uint8_t> main_module_image, uintptr_t module_base);
    void shutdown() noexcept;

private:
    core::Logger& logger_;
    net::PeerManager& peers_;
    features::EventFlagSyncEngine& flag_sync_;
    HookManager hooks_{};
};

}  // namespace open_coop::game
