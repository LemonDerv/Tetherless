#include "features/world_session_guard.hpp"

#include <cstdio>

namespace tetherless::features {

bool should_suppress_empty_host_auto_leave(const AutoLeaveDecisionInput& in) noexcept {
    if (in.is_explicit_leave || !in.is_hosting) {
        return false;
    }
    if (in.session_status != 3U || in.member_count > 1U) {
        return false;
    }
    if (in.update_begin_va == 0 || in.update_end_va <= in.update_begin_va) {
        return false;
    }
    return in.caller_va >= in.update_begin_va && in.caller_va < in.update_end_va;
}

std::string describe_session_steam_error(uint64_t error_code) {
    const uint32_t hi = static_cast<uint32_t>(error_code >> 32U);
    const uint32_t lo = static_cast<uint32_t>(error_code & 0xFFFFFFFFULL);

    char hex_buf[32]{};
    std::snprintf(hex_buf, sizeof(hex_buf), "0x%016llX", static_cast<unsigned long long>(error_code));

    std::string detail;
    switch (hi) {
        case 0x81000001U:
            detail = "Internal/allocation failure";
            break;
        case 0x81000004U:
            detail = "Timeout or socket creation failed";
            break;
        case 0x81000005U:
            detail = "Lobby member registration failed";
            break;
        case 0x81010002U:
            detail = "SteamSocketManager async socket init failed";
            break;
        case 0x81030002U:
            detail = "Request still pending";
            break;
        case 0x81040004U:
            detail = "Session member allocation failed";
            break;
        case 0x81040101U:
            detail = "Invalid SessionSteam state (not idle)";
            break;
        case 0x81040102U:
            detail = "Local SteamID not found in lobby members";
            break;
        case 0x81040201U:
            detail = "Invalid JoinRoom lobby payload length (expected 8 bytes)";
            break;
        case 0x81040301U:
            detail = "Target session member not found";
            break;
        case 0x81050001U:
            detail = "VoiceChatSteam initialization failed";
            break;
        case 0x81140002U:
            detail = "Steam CreateLobby/JoinLobby rejected (EResult=" + std::to_string(lo) + ")";
            break;
        case 0x81140003U:
            detail = "Steam GetAPICallResult failed";
            break;
        case 0x81140005U:
            detail = "Steam SetLobbyOwner failed";
            break;
        case 0x81170104U:
            detail = "Session full or join rejected";
            break;
        default:
            detail = "Unknown DLNR3D error";
            if (lo != 0U) {
                detail += " (lo=" + std::to_string(lo) + ")";
            }
            break;
    }

    return std::string(hex_buf) + ": " + detail;
}

}  // namespace tetherless::features
