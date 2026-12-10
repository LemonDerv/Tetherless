#pragma once

#include <cstdint>
#include <optional>

#include "game/rtti_resolver.hpp"

namespace tetherless::game {

// Dynamically resolved & byte-verified Elden Ring runtime function addresses.
// Derived from MSVC RTTI vtables, call-graph decoding, and validated x64 signatures
// (zero hardcoded patch-fragile RVAs).
struct ResolvedGameFunctions {
    // DLNW3D::SteamConnectionManager P2P relay hooks & helpers
    uintptr_t steam_conn_mgr_poll_p2p_va{0};
    uintptr_t steam_conn_mgr_send_p2p_va{0};
    uintptr_t steam_conn_find_or_create_va{0};
    uintptr_t steam_conn_deliver_inbound_va{0};

    // CS::CSFD4VirtualMemoryFlag live flag read/write hooks
    uintptr_t event_flag_set_va{0};
    uintptr_t event_flag_get_va{0};

    // CS::CSSessionManagerImp global singleton & session lifecycle functions
    uintptr_t session_mgr_global_va{0};
    uintptr_t session_mgr_update_va{0};
    uintptr_t session_mgr_update_end_va{0};
    uintptr_t session_mgr_create_va{0};
    uintptr_t session_mgr_join_va{0};
    uintptr_t session_mgr_leave_va{0};

    // DLNR3D::SessionSteam async error diagnostic hook
    uintptr_t session_steam_fail_request_va{0};

    // Offline SteamSocketManager bring-up & Guest OnBeJoin setup (EAC-free local P2P)
    uintptr_t session_sockets_set_enabled_va{0};
    uintptr_t session_sockets_init_va{0};
    uintptr_t session_set_on_be_join_va{0};

    [[nodiscard]] bool has_steam_relay_targets() const noexcept {
        return steam_conn_mgr_poll_p2p_va != 0 &&
               steam_conn_mgr_send_p2p_va != 0 &&
               steam_conn_find_or_create_va != 0 &&
               steam_conn_deliver_inbound_va != 0;
    }

    [[nodiscard]] bool has_event_flag_targets() const noexcept {
        return event_flag_set_va != 0 && event_flag_get_va != 0;
    }

    [[nodiscard]] bool has_session_lifecycle_targets() const noexcept {
        return session_mgr_update_va != 0 &&
               session_mgr_create_va != 0 &&
               session_mgr_join_va != 0 &&
               session_mgr_leave_va != 0;
    }

    [[nodiscard]] bool has_offline_socket_init_targets() const noexcept {
        return session_sockets_set_enabled_va != 0 &&
               session_sockets_init_va != 0;
    }
};

// Precondition: if session_steam_vt is provided, resolve it with max_slots >= 36
// so slot 35 (DLNR3D::SessionSteam::FailRequest) is included.
[[nodiscard]] ResolvedGameFunctions resolve_game_functions(
    const PeImageView& pe,
    const std::optional<ResolvedVTable>& steam_connection_manager_vt,
    const std::optional<ResolvedVTable>& session_manager_vt,
    const std::optional<ResolvedVTable>& session_steam_vt = std::nullopt);

}  // namespace tetherless::game
