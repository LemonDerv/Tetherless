#include "game/session_bridge.hpp"

namespace open_coop::game {

bool SessionBridge::initialize(std::span<const uint8_t> main_module_image, uintptr_t module_base) {
    if (main_module_image.empty() || module_base == 0) {
        logger_.error("SessionBridge", "Invalid main module image span or base address");
        return false;
    }

    logger_.info("SessionBridge", "Initialized Milestone 1 clean-room bridge skeleton");
    (void)peers_;
    (void)flag_sync_;
    return true;
}

void SessionBridge::shutdown() noexcept {
    hooks_.remove_all();
    logger_.info("SessionBridge", "Removed all hooks cleanly");
}

}  // namespace open_coop::game
