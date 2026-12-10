#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "core/config.hpp"
#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "features/save_isolation.hpp"
#include "features/session_coordinator.hpp"
#include "game/game_functions.hpp"
#include "game/hooks.hpp"
#include "game/main_thread_queue.hpp"
#include "game/rtti_resolver.hpp"
#include "game/singleton_resolver.hpp"
#include "net/peer_manager.hpp"
#include "net/steam_transport.hpp"
#include "net/vanilla_relay.hpp"

namespace tetherless::game {

struct ResolvedGameTargets {
    std::optional<features::SaveExtensionHookSite> save_extension_site{};
    std::optional<ResolvedVTable> steam_socket_manager_vt{};
    std::optional<ResolvedVTable> steam_connection_manager_vt{};
    std::optional<ResolvedVTable> session_manager_vt{};
    std::optional<ResolvedVTable> session_steam_vt{};
    std::optional<ResolvedVTable> event_flag_man_vt{};
    std::optional<ResolvedVTable> world_chr_man_vt{};
    std::optional<ResolvedVTable> regulation_manager_vt{};
    std::optional<ResolvedVTable> solo_param_repo_vt{};
    std::array<std::optional<ConstructorCaptureSite>, SingletonRegistry::slot_count> ctor_sites{};
    ResolvedGameFunctions functions{};
};

// Coordinates live eldenring.exe hooks (SafetyHook), save isolation, RTTI vtables,
// runtime singleton capture, vanilla P2P packet relay, CSSessionManager world sessions,
// live CSFD4VirtualMemoryFlag sync, SessionCoordinator, and SteamSessionTransport.
class SessionBridge {
public:
    SessionBridge(core::Logger& logger,
                  net::PeerManager& peers,
                  features::EventFlagSyncEngine& flag_sync,
                  net::SteamSessionTransport& transport)
        : logger_(logger),
          peers_(peers),
          flag_sync_(flag_sync),
          transport_(transport),
          coordinator_(peers, flag_sync, transport) {}

    ~SessionBridge() noexcept { (void)shutdown(); }

    SessionBridge(const SessionBridge&) = delete;
    SessionBridge& operator=(const SessionBridge&) = delete;
    SessionBridge(SessionBridge&&) = delete;
    SessionBridge& operator=(SessionBridge&&) = delete;

    [[nodiscard]] bool initialize(
        std::span<const uint8_t> main_module_image,
        uintptr_t module_base,
        const core::ModConfig& config);

    // Must be called exclusively from the single background mod worker thread.
    void tick();

    // Disables hooks, drains in-flight detours, and tears down session state.
    // Returns true iff all detours drained cleanly and trampolines were safely freed;
    // returns false if a game thread is still inside a hook (caller must NOT unload DLL).
    [[nodiscard]] bool shutdown() noexcept;

    [[nodiscard]] const ResolvedGameTargets& targets() const noexcept { return targets_; }
    [[nodiscard]] const SingletonRegistry& singletons() const noexcept { return singletons_; }
    [[nodiscard]] features::CoordinatorStats coordinator_stats() const { return coordinator_.stats(); }
    [[nodiscard]] net::VanillaRelayStats relay_stats() const noexcept { return vanilla_relay_.stats(); }

private:
    static void save_extension_mid_detour(SafetyHookContext& ctx) noexcept;
    static bool __fastcall send_p2p_detour(
        void* self, uint64_t dest_steam_id, const void* buf, uint32_t len) noexcept;
    static void __fastcall poll_p2p_detour(void* self, uint64_t time_val) noexcept;
    static void __fastcall set_event_flag_detour(void* self, uint32_t flag_id, uint32_t raw_state) noexcept;
    static void __fastcall session_update_detour(void* self, void* fd4_time) noexcept;
    static void __fastcall leave_session_detour(void* self) noexcept;
    static void __fastcall session_steam_fail_detour(void* self, uint64_t error_code) noexcept;

    void install_singleton_capture_hook(
        SingletonId id, const std::optional<ResolvedVTable>& vt, const PeImageView& pe);
    void install_milestone4_hooks();
    void wire_coordinator_callbacks();
    void sync_captured_singletons();
    void flush_outbound_flag_deltas();
    void poll_session_hotkeys();
    struct WorldDiagEvent {
        enum class Kind : uint8_t {
            auto_leave_suppressed = 0,
            engine_leave_allowed = 1,
            session_steam_fail = 2,
        };
        Kind kind{Kind::session_steam_fail};
        uint64_t code_or_rva{0};
        uint64_t er_lobby_id{0};
        uint32_t field_a{0};
        uint32_t field_b{0};
        uint32_t field_c{0};
    };

    void capture_flag_snapshot_on_main_thread();
    void observe_world_session_on_main_thread(const void* session_mgr) noexcept;
    void record_world_diag_event(
        WorldDiagEvent::Kind kind,
        uint64_t code_or_rva,
        uint64_t er_lobby_id,
        uint32_t field_a,
        uint32_t field_b,
        uint32_t field_c) noexcept;
    void sync_world_session_state();
    bool ensure_offline_socket_manager(void* session_mgr);
    void log_world_session_result(
        std::string_view op_label, bool ok, void* session_mgr, std::size_t handle_offset);
    void reset_session_buffers();
    void enqueue_world_host_session(uint64_t generation, uint32_t attempts_remaining = 15);
    void enqueue_world_join_session(
        uint64_t er_session_lobby_id, uint64_t generation, uint32_t attempts_remaining = 15);
    void enqueue_world_leave_session();
    void log_relay_milestones();

    core::Logger& logger_;
    net::PeerManager& peers_;
    features::EventFlagSyncEngine& flag_sync_;
    net::SteamSessionTransport& transport_;
    features::SessionCoordinator coordinator_;
    net::VanillaRelayQueue vanilla_relay_{};
    MainThreadActionQueue main_thread_queue_{};

    // Main-thread captured immutable snapshot + worker-drained outbound flag deltas
    mutable std::mutex snapshot_mutex_{};
    std::vector<uint8_t> cached_flag_snapshot_{};
    std::atomic<bool> snapshot_capture_requested_{false};

    mutable std::mutex outbound_deltas_mutex_{};
    std::deque<features::EventFlagDelta> outbound_flag_deltas_{};

    struct ObservedWorldSession {
        uint32_t state{0};
        uint32_t status{0};
        uint32_t member_count{0};
        uint64_t er_lobby_id{0};
        uint64_t generation{0};
    };

    std::string coop_password_{};
    uintptr_t module_base_{0};
    uintptr_t module_end_{0};
    std::atomic<bool> initialized_{false};
    std::atomic<bool> pending_world_join_{false};
    std::atomic<uint64_t> world_session_generation_{0};
    std::atomic<uint64_t> active_host_generation_{0};
    std::atomic<uint64_t> suppressed_auto_leave_count_{0};
    mutable std::mutex world_obs_mutex_{};
    ObservedWorldSession observed_world_{};
    mutable std::mutex world_diag_mutex_{};
    std::deque<WorldDiagEvent> world_diag_events_{};
    std::atomic<bool> hooks_safely_removed_{true};
    // Worker-thread-only world-session & relay milestone trackers
    uint32_t last_logged_world_state_{0};
    uint32_t last_logged_world_status_{0};
    uint32_t last_logged_world_members_{0};
    uint64_t published_er_lobby_id_{0};
    uint64_t relay_outbound_baseline_{0};
    uint64_t relay_inbound_baseline_{0};
    uint64_t next_outbound_relay_log_{1};
    uint64_t next_inbound_relay_log_{1};
    ResolvedGameTargets targets_{};
    SingletonRegistry singletons_{};
    std::array<bool, SingletonRegistry::slot_count> logged_singletons_{};
    std::array<bool, 3> prev_hotkey_down_{};

    std::shared_ptr<SafetyHookInline> send_p2p_hook_{};
    std::shared_ptr<SafetyHookInline> poll_p2p_hook_{};
    std::shared_ptr<SafetyHookInline> set_flag_hook_{};
    std::shared_ptr<SafetyHookInline> session_update_hook_{};
    std::shared_ptr<SafetyHookInline> leave_session_hook_{};
    std::shared_ptr<SafetyHookInline> session_steam_fail_hook_{};
    HookManager hooks_{};  // Declared last so hooks unpatch first during destruction
};

}  // namespace tetherless::game
