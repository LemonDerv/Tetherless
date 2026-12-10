#pragma once

#include <cstdint>
#include <string>

namespace tetherless::features {

struct AutoLeaveDecisionInput {
    bool is_explicit_leave{false};
    bool is_hosting{false};
    uint32_t session_status{0};
    uint32_t member_count{0};
    uintptr_t caller_va{0};
    uintptr_t update_begin_va{0};
    uintptr_t update_end_va{0};
};

// Returns true iff an incoming LeaveSession call is an automatic empty-host
// teardown triggered from inside CSSessionManagerImp::Update while Tetherless is hosting.
[[nodiscard]] bool should_suppress_empty_host_auto_leave(const AutoLeaveDecisionInput& in) noexcept;

// Formats a 64-bit DLNR3D::SessionSteam / RequestManager error code with human-readable context.
[[nodiscard]] std::string describe_session_steam_error(uint64_t error_code);

}  // namespace tetherless::features
