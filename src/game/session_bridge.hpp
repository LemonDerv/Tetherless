#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include "core/config.hpp"
#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "features/save_isolation.hpp"
#include "features/session_coordinator.hpp"
#include "game/hooks.hpp"
#include "game/rtti_resolver.hpp"
#include "game/singleton_resolver.hpp"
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
    std::array<std::optional<ConstructorCaptureSite>, SingletonRegistry::slot_count> ctor_sites{};
};

// Coordinates live eldenring.exe hooks (SafetyHook), save isolation, RTTI vtables,
// runtime singleton capture, SessionCoordinator, and SteamSessionTransport.
class SessionBridge {
public:
    SessionBridge(core::Logger& logger,
                  net::PeerManager& peers,
                  features::EventFlagSyncEngine& flag_sync,
                  net::SteamSessionTransport& transport) noexcept
        : logger_(logger),
          peers_(peers),
          flag_sync_(flag_sync),
          transport_(transport),
          coordinator_(peers, flag_sync, transport) {}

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
    [[nodiscard]] const SingletonRegistry& singletons() const noexcept { return singletons_; }
    [[nodiscard]] features::CoordinatorStats coordinator_stats() const { return coordinator_.stats(); }

private:
    static void save_extension_mid_detour(SafetyHookContext& ctx) noexcept;
    void install_singleton_capture_hook(SingletonId id, const std::optional<ResolvedVTable>& vt, const PeImageView& pe);
    void sync_captured_singletons();
    void poll_session_hotkeys();

    core::Logger& logger_;
    net::PeerManager& peers_;
    features::EventFlagSyncEngine& flag_sync_;
    net::SteamSessionTransport& transport_;
    features::SessionCoordinator coordinator_;
    std::string coop_password_{};
    std::atomic<bool> initialized_{false};
    std::atomic<uint64_t> relayed_vanilla_frames_{0};
    ResolvedGameTargets targets_{};
    SingletonRegistry singletons_{};
    std::array<bool, SingletonRegistry::slot_count> logged_singletons_{};
    std::array<bool, 3> prev_hotkey_down_{};
    HookManager hooks_{};  // Declared last so hooks unpatch first during destruction
};

}  // namespace tetherless::game
