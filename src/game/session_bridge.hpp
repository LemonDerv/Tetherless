#pragma once

#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "core/config.hpp"
#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "features/save_isolation.hpp"
#include "game/hooks.hpp"
#include "game/rtti_resolver.hpp"
#include "net/peer_manager.hpp"
#include "net/steam_transport.hpp"

namespace tetherless::game {

struct ResolvedGameTargets {
    std::optional<features::SaveExtensionHookSite> save_extension_site{};
    std::optional<ResolvedVTable> steam_socket_manager_vt{};
    std::optional<ResolvedVTable> steam_connection_manager_vt{};
    std::optional<ResolvedVTable> session_manager_vt{};
    std::optional<ResolvedVTable> event_flag_man_vt{};
    std::optional<ResolvedVTable> world_chr_man_vt{};
    std::optional<ResolvedVTable> regulation_manager_vt{};
    std::optional<ResolvedVTable> solo_param_repo_vt{};
};

// Coordinates live eldenring.exe hooks (SafetyHook), save isolation, RTTI vtables,
// SteamSessionTransport, PeerManager, and EventFlagSyncEngine.
class SessionBridge {
public:
    SessionBridge(core::Logger& logger,
                  net::PeerManager& peers,
                  features::EventFlagSyncEngine& flag_sync,
                  net::SteamSessionTransport& transport) noexcept
        : logger_(logger), peers_(peers), flag_sync_(flag_sync), transport_(transport) {}

    ~SessionBridge() noexcept { shutdown(); }

    SessionBridge(const SessionBridge&) = delete;
    SessionBridge& operator=(const SessionBridge&) = delete;
    SessionBridge(SessionBridge&&) = delete;
    SessionBridge& operator=(SessionBridge&&) = delete;

    [[nodiscard]] bool initialize(
        std::span<const uint8_t> main_module_image,
        uintptr_t module_base,
        const core::ModConfig& config);

    void tick();
    void shutdown() noexcept;

    [[nodiscard]] const ResolvedGameTargets& targets() const noexcept { return targets_; }

private:
    static void save_extension_mid_detour(SafetyHookContext& ctx);

    core::Logger& logger_;
    net::PeerManager& peers_;
    features::EventFlagSyncEngine& flag_sync_;
    net::SteamSessionTransport& transport_;
    std::atomic<bool> initialized_{false};
    ResolvedGameTargets targets_{};
    HookManager hooks_{};  // Declared last so hooks unpatch first during destruction
};

}  // namespace tetherless::game
