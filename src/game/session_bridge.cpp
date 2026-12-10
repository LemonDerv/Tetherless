#include "game/session_bridge.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <intrin.h>

#pragma intrinsic(_ReturnAddress)

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <limits>
#include <type_traits>

#include "features/event_flag_memory.hpp"
#include "features/world_session_guard.hpp"

namespace tetherless::game {

namespace {

// Verified Elden Ring v2.7.2.0 x64 ABI structs & function signatures
struct CreateSessionOpts {
    uint16_t flags{0};
    uint16_t pad{0};
    uint32_t mode{2};  // Matches caller 0x1406F8E63 ({0, 0, 2})
};
static_assert(sizeof(CreateSessionOpts) == 8, "CreateSessionOpts must be 8 bytes");

struct SteamIdSpan {
    const uint64_t* begin{nullptr};
    const uint64_t* end{nullptr};
};

struct OnBeJoinInfo {
    uint32_t map_id{0xFFFFFFFFU};
    float pos_x{0.0F};
    float pos_y{0.0F};
    float pos_z{0.0F};
    float angle_y{0.0F};
    int32_t multiplay_role{-1};
    uint32_t on_be_join_type{0xFFFFFFFFU};  // Co-op summon role (-1, >= 0xFFFFFFE4) from 0x143B18230[0]
    uint8_t flag_1c{1};                     // Co-op Furled Finger role code (1) from 0x143B18230[0]+0x0C
    uint8_t flag_1d{0};
    uint8_t flag_1e{0};
    uint8_t pad_1f{0};
};
static_assert(sizeof(OnBeJoinInfo) == 0x20, "OnBeJoinInfo must be 0x20 bytes");
static_assert(std::is_trivially_copyable_v<OnBeJoinInfo>, "OnBeJoinInfo must be trivially copyable");
static_assert(offsetof(OnBeJoinInfo, multiplay_role) == 0x14);
static_assert(offsetof(OnBeJoinInfo, on_be_join_type) == 0x18);
static_assert(offsetof(OnBeJoinInfo, flag_1c) == 0x1C);
static_assert(offsetof(OnBeJoinInfo, flag_1d) == 0x1D);
static_assert(offsetof(OnBeJoinInfo, flag_1e) == 0x1E);

using FindOrCreateConnFn = void*(__fastcall*)(void* conn_mgr, uint64_t steam_id, const void* buf, uint32_t len);
using DeliverInboundFn = void(__fastcall*)(void* conn, const void* buf, uint32_t len);
using CreateSessionFn = bool(__fastcall*)(
    void* session_mgr, uint8_t flag, uint32_t max_players, const CreateSessionOpts* opts);
using JoinSessionFn = bool(__fastcall*)(
    void* session_mgr, uint8_t on_be_join_type, const SteamIdSpan* steam_id_span,
    uint32_t max_players, const CreateSessionOpts* opts);
using LeaveSessionFn = void(__fastcall*)(void* session_mgr);
using SetSessionSocketsEnabledFn = void(__fastcall*)(uint8_t enabled);
using InitSessionSocketsFn = bool(__fastcall*)(uint32_t env_index);
using SetOnBeJoinInfoFn = void(__fastcall*)(void* unused_null, const OnBeJoinInfo* info);

// Verified SteamConnectionManager & CSSessionManagerImp field offsets
constexpr std::size_t offset_conn_mgr_list_begin = 0xB8;
constexpr std::size_t offset_conn_mgr_list_end = 0xC0;
constexpr std::size_t offset_conn_remote_steam_id = 0x138;
constexpr std::size_t max_steam_connections_scan = 64;

constexpr std::size_t offset_session_mgr_state = 0x08;
constexpr std::size_t offset_session_mgr_status = 0x0C;
constexpr std::size_t offset_session_mgr_idle_timer = 0x14;
constexpr std::size_t offset_session_mgr_create_handle = 0x24;
constexpr std::size_t offset_session_mgr_join_handle = 0x28;
constexpr std::size_t offset_session_mgr_net_state = 0x58;
constexpr std::size_t offset_session_mgr_net_imp = 0x60;
constexpr std::size_t offset_session_mgr_members_begin = 0x78;
constexpr std::size_t offset_session_mgr_members_end = 0x80;
constexpr std::size_t session_mgr_member_stride = 0x100;
constexpr std::size_t offset_net_imp_socket_mgr = 0x708;
constexpr std::size_t offset_net_imp_sessions_array = 0x728;  // NetworkSessionInterface (+0x710) + 0x18
constexpr std::size_t offset_net_imp_sessions_count = 0x734;  // NetworkSessionInterface (+0x710) + 0x24
constexpr std::size_t offset_session_steam_stage = 0x3CC;
constexpr std::size_t offset_session_steam_sock_state = 0x3D0;
constexpr std::size_t offset_session_steam_lobby_id = 0x568;  // DLNR3D::SessionSteam::m_ulSteamIDLobby
constexpr uint32_t max_active_session_steam_entries = 16;

constexpr uint32_t default_world_max_players = 4;
constexpr std::size_t max_outbound_flag_deltas = 1024;
constexpr std::size_t max_world_diag_events = 64;

// Active-detour counter and enable gate so shutdown() disables all hooks and waits
// for in-flight detours to exit before freeing SafetyHook stub/trampoline memory.
std::atomic<bool> g_detours_enabled{false};
std::atomic<uint32_t> g_active_detours{0};
std::atomic<SessionBridge*> g_active_bridge{nullptr};

std::atomic<SafetyHookInline*> g_send_p2p_trampoline{nullptr};
std::atomic<SafetyHookInline*> g_poll_p2p_trampoline{nullptr};
std::atomic<SafetyHookInline*> g_set_flag_trampoline{nullptr};
std::atomic<SafetyHookInline*> g_session_update_trampoline{nullptr};
std::atomic<SafetyHookInline*> g_leave_session_trampoline{nullptr};
std::atomic<SafetyHookInline*> g_session_steam_fail_trampoline{nullptr};

thread_local uint32_t g_explicit_leave_depth{0};

class ScopedExplicitLeaveGuard {
public:
    ScopedExplicitLeaveGuard() noexcept { ++g_explicit_leave_depth; }
    ~ScopedExplicitLeaveGuard() noexcept {
        if (g_explicit_leave_depth > 0U) {
            --g_explicit_leave_depth;
        }
    }

    ScopedExplicitLeaveGuard(const ScopedExplicitLeaveGuard&) = delete;
    ScopedExplicitLeaveGuard& operator=(const ScopedExplicitLeaveGuard&) = delete;
};

class ScopedDetourGuard {
public:
    ScopedDetourGuard() noexcept {
        g_active_detours.fetch_add(1U, std::memory_order_acq_rel);
    }
    ~ScopedDetourGuard() noexcept {
        g_active_detours.fetch_sub(1U, std::memory_order_acq_rel);
    }

    ScopedDetourGuard(const ScopedDetourGuard&) = delete;
    ScopedDetourGuard& operator=(const ScopedDetourGuard&) = delete;
};

struct SaveExtSnapshot {
    std::array<wchar_t, 128> text{};
    std::size_t length{0};
};

SaveExtSnapshot g_save_ext_slots[2]{};
std::atomic<uint32_t> g_save_ext_slot_idx{0};
std::atomic<const SaveExtSnapshot*> g_active_save_ext{nullptr};

void publish_save_extension(std::wstring_view wide_ext) noexcept {
    const uint32_t next_slot = (g_save_ext_slot_idx.fetch_add(1, std::memory_order_acq_rel) + 1U) & 1U;
    auto& slot = g_save_ext_slots[next_slot];
    const std::size_t copy_len = std::min(wide_ext.size(), slot.text.size() - 1);
    std::copy_n(wide_ext.data(), copy_len, slot.text.data());
    slot.text[copy_len] = L'\0';
    slot.length = copy_len;
    g_active_save_ext.store(&slot, std::memory_order_release);
}

struct StaticCaptureSlot {
    std::atomic<uintptr_t> address{0};
    std::atomic<CaptureRegister> reg{CaptureRegister::rax};
};

std::array<StaticCaptureSlot, SingletonRegistry::slot_count> g_capture_slots{};

uintptr_t read_register_from_context(const SafetyHookContext& ctx, CaptureRegister reg) noexcept {
    switch (reg) {
        case CaptureRegister::rax: return ctx.rax;
        case CaptureRegister::rcx: return ctx.rcx;
        case CaptureRegister::rdx: return ctx.rdx;
        case CaptureRegister::rbx: return ctx.rbx;
        case CaptureRegister::rsi: return ctx.rsi;
        case CaptureRegister::rdi: return ctx.rdi;
        case CaptureRegister::r8: return ctx.r8;
        case CaptureRegister::r9: return ctx.r9;
        case CaptureRegister::r10: return ctx.r10;
        case CaptureRegister::r11: return ctx.r11;
        case CaptureRegister::r14: return ctx.r14;
        case CaptureRegister::r15: return ctx.r15;
    }
    return 0;
}

template <std::size_t SlotIndex>
void singleton_ctor_mid_detour(SafetyHookContext& ctx) noexcept {
    static_assert(SlotIndex < SingletonRegistry::slot_count);
    ScopedDetourGuard guard;
    if (!g_detours_enabled.load(std::memory_order_acquire)) {
        return;
    }
    auto& slot = g_capture_slots[SlotIndex];
    const uintptr_t instance_ptr = read_register_from_context(
        ctx, slot.reg.load(std::memory_order_acquire));
    if (instance_ptr != 0) {
        slot.address.store(instance_ptr, std::memory_order_release);
    }
}

safetyhook::MidHookFn detour_for_singleton(SingletonId id) noexcept {
    switch (id) {
        case SingletonId::steam_socket_manager: return &singleton_ctor_mid_detour<0>;
        case SingletonId::session_manager: return &singleton_ctor_mid_detour<1>;
        case SingletonId::event_flag_man: return &singleton_ctor_mid_detour<2>;
        case SingletonId::world_chr_man: return &singleton_ctor_mid_detour<3>;
        case SingletonId::regulation_manager: return &singleton_ctor_mid_detour<4>;
        case SingletonId::solo_param_repo: return &singleton_ctor_mid_detour<5>;
        case SingletonId::count: return nullptr;
    }
    return nullptr;
}

std::string format_hex(uintptr_t addr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

bool is_game_window_focused() noexcept {
    const HWND fg = GetForegroundWindow();
    if (fg == nullptr) {
        return false;
    }
    DWORD fg_pid{0};
    GetWindowThreadProcessId(fg, &fg_pid);
    return fg_pid == GetCurrentProcessId();
}

void* find_steam_connection_by_id(void* conn_mgr, uint64_t steam_id) noexcept {
    if (conn_mgr == nullptr || steam_id == 0) {
        return nullptr;
    }
    const auto* base = static_cast<const uint8_t*>(conn_mgr);
    uintptr_t begin_addr = 0;
    uintptr_t end_addr = 0;
    std::memcpy(&begin_addr, base + offset_conn_mgr_list_begin, sizeof(begin_addr));
    std::memcpy(&end_addr, base + offset_conn_mgr_list_end, sizeof(end_addr));
    if (begin_addr == 0 || end_addr <= begin_addr ||
        (begin_addr % alignof(void*)) != 0 ||
        ((end_addr - begin_addr) % sizeof(void*)) != 0) {
        return nullptr;
    }

    const std::size_t count = std::min<std::size_t>(
        static_cast<std::size_t>((end_addr - begin_addr) / sizeof(void*)),
        max_steam_connections_scan);
    const auto* entries = reinterpret_cast<const uintptr_t*>(begin_addr);
    for (std::size_t i = 0; i < count; ++i) {
        const uintptr_t conn_addr = entries[i];
        if (conn_addr == 0) {
            continue;
        }
        uint64_t remote_id = 0;
        std::memcpy(
            &remote_id,
            reinterpret_cast<const uint8_t*>(conn_addr) + offset_conn_remote_steam_id,
            sizeof(remote_id));
        if (remote_id == steam_id) {
            return reinterpret_cast<void*>(conn_addr);
        }
    }
    return nullptr;
}

template <typename T>
    requires std::is_trivially_copyable_v<T>
T read_field_safe(const void* base, std::size_t offset) noexcept {
    T val{};
    if (base != nullptr) {
        std::memcpy(&val, static_cast<const uint8_t*>(base) + offset, sizeof(val));
    }
    return val;
}

constexpr bool is_plausible_user_ptr(uintptr_t addr) noexcept {
    constexpr uintptr_t min_user_va = 0x10000ULL;
    constexpr uintptr_t max_user_va = 0x00007FFFFFFFFFFFULL;
    return addr >= min_user_va && addr <= max_user_va && (addr % alignof(void*)) == 0;
}

uint64_t read_active_er_session_lobby_id_inner(const void* session_mgr) noexcept {
    if (!is_plausible_user_ptr(reinterpret_cast<uintptr_t>(session_mgr))) {
        return 0;
    }
    // Wait until CSSessionManagerImp::Update completes CreateLobby and assigns active state (+0x08 != 0).
    if (read_field_safe<uint32_t>(session_mgr, offset_session_mgr_state) == 0U) {
        return 0;
    }
    const uintptr_t net_imp_addr = read_field_safe<uintptr_t>(session_mgr, offset_session_mgr_net_imp);
    if (!is_plausible_user_ptr(net_imp_addr)) {
        return 0;
    }
    const void* net_imp = reinterpret_cast<const void*>(net_imp_addr);
    const uint32_t count = read_field_safe<uint32_t>(net_imp, offset_net_imp_sessions_count);
    if (count == 0U || count > max_active_session_steam_entries) {
        return 0;
    }
    const uintptr_t array_addr = read_field_safe<uintptr_t>(net_imp, offset_net_imp_sessions_array);
    if (!is_plausible_user_ptr(array_addr)) {
        return 0;
    }
    const void* array_base = reinterpret_cast<const void*>(array_addr);
    // Iterate newest-first (count - 1 down to 0) so the most recently created SessionSteam wins.
    for (uint32_t idx = count; idx > 0U; --idx) {
        const uintptr_t sess_addr =
            read_field_safe<uintptr_t>(array_base, static_cast<std::size_t>(idx - 1U) * sizeof(uintptr_t));
        if (!is_plausible_user_ptr(sess_addr)) {
            continue;
        }
        const uint64_t lobby_id = read_field_safe<uint64_t>(
            reinterpret_cast<const void*>(sess_addr), offset_session_steam_lobby_id);
        if (features::is_valid_steam_lobby_id(lobby_id)) {
            return lobby_id;
        }
    }
    return 0;
}

uint64_t read_active_er_session_lobby_id(const void* session_mgr) noexcept {
    __try {
        return read_active_er_session_lobby_id_inner(session_mgr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

struct SessionBasicSnapshot {
    uint32_t state{0};
    uint32_t status{0};
    uint32_t member_count{0};
    bool valid{false};
};

SessionBasicSnapshot read_session_basic_snapshot_inner(const void* session_mgr) noexcept {
    SessionBasicSnapshot snap{};
    if (!is_plausible_user_ptr(reinterpret_cast<uintptr_t>(session_mgr))) {
        return snap;
    }
    snap.state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_state);
    snap.status = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_status);
    const uintptr_t begin = read_field_safe<uintptr_t>(session_mgr, offset_session_mgr_members_begin);
    const uintptr_t end = read_field_safe<uintptr_t>(session_mgr, offset_session_mgr_members_end);
    bool members_valid = (begin == 0 && end == 0);
    if (begin != 0 && end >= begin && is_plausible_user_ptr(begin) && end <= 0x00007FFFFFFFFFFFULL) {
        const uintptr_t span = end - begin;
        if ((span % session_mgr_member_stride) == 0U) {
            const uintptr_t count = span / session_mgr_member_stride;
            if (count <= 64U) {
                snap.member_count = static_cast<uint32_t>(count);
                members_valid = true;
            }
        }
    }
    snap.valid = members_valid;
    return snap;
}

SessionBasicSnapshot read_session_basic_snapshot(const void* session_mgr) noexcept {
    __try {
        return read_session_basic_snapshot_inner(session_mgr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SessionBasicSnapshot{};
    }
}

void try_disable_host_idle_timer_inner(void* session_mgr) noexcept {
    if (!is_plausible_user_ptr(reinterpret_cast<uintptr_t>(session_mgr))) {
        return;
    }
    const uint32_t status = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_status);
    if (status == 1U || status == 3U) {
        const float disabled = -1.0F;
        std::memcpy(static_cast<uint8_t*>(session_mgr) + offset_session_mgr_idle_timer, &disabled, sizeof(disabled));
    }
}

void try_disable_host_idle_timer(void* session_mgr) noexcept {
    __try {
        try_disable_host_idle_timer_inner(session_mgr);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // Ignore transient invalid memory access.
    }
}

struct SessionSteamFailSnapshot {
    uint32_t stage{0};
    uint32_t sock_state{0};
    uint64_t er_lobby_id{0};
};

SessionSteamFailSnapshot read_session_steam_fail_snapshot_inner(const void* session_steam) noexcept {
    SessionSteamFailSnapshot snap{};
    if (!is_plausible_user_ptr(reinterpret_cast<uintptr_t>(session_steam))) {
        return snap;
    }
    snap.stage = read_field_safe<uint32_t>(session_steam, offset_session_steam_stage);
    snap.sock_state = read_field_safe<uint32_t>(session_steam, offset_session_steam_sock_state);
    snap.er_lobby_id = read_field_safe<uint64_t>(session_steam, offset_session_steam_lobby_id);
    return snap;
}

SessionSteamFailSnapshot read_session_steam_fail_snapshot(const void* session_steam) noexcept {
    __try {
        return read_session_steam_fail_snapshot_inner(session_steam);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return SessionSteamFailSnapshot{};
    }
}

bool is_diag_milestone(uint64_t count) noexcept {
    return count == 1ULL || count == 10ULL || count == 100ULL ||
           count == 1000ULL || (count >= 10000ULL && (count % 10000ULL) == 0ULL);
}

}  // namespace

void SessionBridge::save_extension_mid_detour(SafetyHookContext& ctx) noexcept {
    ScopedDetourGuard guard;
    if (!g_detours_enabled.load(std::memory_order_acquire)) {
        return;
    }
    const SaveExtSnapshot* snap = g_active_save_ext.load(std::memory_order_acquire);
    if (snap != nullptr && snap->length > 0) {
        ctx.rdx = reinterpret_cast<uintptr_t>(snap->text.data());
        ctx.r8 = static_cast<uintptr_t>(snap->length);
    }
}

bool __fastcall SessionBridge::send_p2p_detour(
    void* self, uint64_t dest_steam_id, const void* buf, uint32_t len) noexcept {
    ScopedDetourGuard guard;
    try {
        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (g_detours_enabled.load(std::memory_order_acquire) &&
            bridge != nullptr &&
            dest_steam_id != 0 &&
            buf != nullptr &&
            len >= net::min_vanilla_datagram_bytes &&
            len <= net::max_vanilla_datagram_bytes &&
            bridge->peers_.find_peer(dest_steam_id).has_value()) {
            const std::span<const uint8_t> payload(static_cast<const uint8_t*>(buf), len);
            auto sent = bridge->transport_.send_packet(
                dest_steam_id, net::Channel::game_unreliable, net::PacketId::vanilla_game_relay, false, payload);
            if (sent && sent.value()) {
                bridge->vanilla_relay_.record_outbound_relayed();
                return true;
            }
        }
        auto* hook = g_send_p2p_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            return hook->call<bool>(self, dest_steam_id, buf, len);
        }
    } catch (...) {
        // Never allow C++ exceptions to cross game engine detour boundary.
    }
    return false;
}

void __fastcall SessionBridge::poll_p2p_detour(void* self, uint64_t time_val) noexcept {
    ScopedDetourGuard guard;
    try {
        auto* hook = g_poll_p2p_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(self, time_val);
        }

        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (!g_detours_enabled.load(std::memory_order_acquire) || bridge == nullptr || self == nullptr) {
            return;
        }
        const auto& fns = bridge->targets_.functions;
        if (fns.steam_conn_deliver_inbound_va == 0) {
            return;
        }

        const auto frames = bridge->vanilla_relay_.drain_inbound(64);
        if (frames.empty()) {
            return;
        }

        const auto find_or_create = reinterpret_cast<FindOrCreateConnFn>(fns.steam_conn_find_or_create_va);
        const auto deliver = reinterpret_cast<DeliverInboundFn>(fns.steam_conn_deliver_inbound_va);

        uint64_t delivered_count = 0;
        for (const auto& frame : frames) {
            if (frame.payload.size() < net::min_vanilla_datagram_bytes ||
                frame.payload.size() > net::max_vanilla_datagram_bytes) {
                continue;
            }
            void* conn = find_steam_connection_by_id(self, frame.sender_steam_id);
            if (conn == nullptr && find_or_create != nullptr) {
                conn = find_or_create(
                    self, frame.sender_steam_id, frame.payload.data(),
                    static_cast<uint32_t>(frame.payload.size()));
            }
            if (conn != nullptr) {
                deliver(conn, frame.payload.data(), static_cast<uint32_t>(frame.payload.size()));
                ++delivered_count;
            }
        }
        if (delivered_count > 0) {
            bridge->vanilla_relay_.record_inbound_delivered(delivered_count);
        }
    } catch (...) {
        // Keep game network thread resilient.
    }
}

void __fastcall SessionBridge::set_event_flag_detour(
    void* self, uint32_t flag_id, uint32_t raw_state) noexcept {
    ScopedDetourGuard guard;
    try {
        auto* hook = g_set_flag_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(self, flag_id, raw_state);
        }

        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (!g_detours_enabled.load(std::memory_order_acquire) || bridge == nullptr || self == nullptr) {
            return;
        }
        g_capture_slots[static_cast<std::size_t>(SingletonId::event_flag_man)].address.store(
            reinterpret_cast<uintptr_t>(self), std::memory_order_release);

        // Queue delta for worker thread (only when in a multiplayer session; never call Steamworks on main thread).
        if (!features::is_applying_remote_event_flag() &&
            bridge->flag_sync_.mode() != features::SyncMode::solo) {
            const bool state = (raw_state != 0U);
            std::lock_guard<std::mutex> lock(bridge->outbound_deltas_mutex_);
            if (bridge->outbound_flag_deltas_.size() >= max_outbound_flag_deltas) {
                bridge->outbound_flag_deltas_.pop_front();
            }
            bridge->outbound_flag_deltas_.push_back(features::EventFlagDelta{flag_id, state});
        }
    } catch (...) {
        // Never throw across game engine hook boundary.
    }
}

void __fastcall SessionBridge::session_update_detour(void* self, void* fd4_time) noexcept {
    ScopedDetourGuard guard;
    try {
        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (g_detours_enabled.load(std::memory_order_acquire) && bridge != nullptr && self != nullptr) {
            g_capture_slots[static_cast<std::size_t>(SingletonId::session_manager)].address.store(
                reinterpret_cast<uintptr_t>(self), std::memory_order_release);
            if (bridge->snapshot_capture_requested_.exchange(false, std::memory_order_acq_rel)) {
                bridge->capture_flag_snapshot_on_main_thread();
            }
            (void)bridge->main_thread_queue_.drain_and_execute(self, 32);

            const uint64_t cur_gen = bridge->world_session_generation_.load(std::memory_order_acquire);
            const uint64_t host_gen = bridge->active_host_generation_.load(std::memory_order_acquire);
            if (host_gen != 0 && host_gen == cur_gen) {
                try_disable_host_idle_timer(self);
            }
        }

        auto* hook = g_session_update_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(self, fd4_time);
        }

        if (g_detours_enabled.load(std::memory_order_acquire) && bridge != nullptr && self != nullptr) {
            bridge->observe_world_session_on_main_thread(self);
        }
    } catch (...) {
        // Keep Elden Ring simulation loop resilient.
    }
}

void __fastcall SessionBridge::leave_session_detour(void* self) noexcept {
    ScopedDetourGuard guard;
    const uintptr_t caller_va = reinterpret_cast<uintptr_t>(_ReturnAddress());
    try {
        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (g_detours_enabled.load(std::memory_order_acquire) && bridge != nullptr && self != nullptr) {
            const auto snap = read_session_basic_snapshot(self);
            const uint64_t cur_gen = bridge->world_session_generation_.load(std::memory_order_acquire);
            const uint64_t host_gen = bridge->active_host_generation_.load(std::memory_order_acquire);
            const bool is_hosting = (host_gen != 0 && host_gen == cur_gen);
            const bool is_explicit = (g_explicit_leave_depth > 0U);

            const features::AutoLeaveDecisionInput decision{
                is_explicit,
                is_hosting,
                snap.status,
                snap.member_count,
                caller_va,
                bridge->targets_.functions.session_mgr_update_va,
                bridge->targets_.functions.session_mgr_update_end_va,
            };

            const uintptr_t caller_rva =
                (bridge->module_base_ != 0 &&
                 caller_va >= bridge->module_base_ &&
                 caller_va < bridge->module_end_)
                    ? (caller_va - bridge->module_base_)
                    : caller_va;

            if (snap.valid && features::should_suppress_empty_host_auto_leave(decision)) {
                try_disable_host_idle_timer(self);
                const uint64_t total =
                    bridge->suppressed_auto_leave_count_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
                if (is_diag_milestone(total)) {
                    const uint32_t clamped_total =
                        total > std::numeric_limits<uint32_t>::max()
                            ? std::numeric_limits<uint32_t>::max()
                            : static_cast<uint32_t>(total);
                    bridge->record_world_diag_event(
                        WorldDiagEvent::Kind::auto_leave_suppressed,
                        caller_rva,
                        0ULL,
                        snap.status,
                        snap.member_count,
                        clamped_total);
                }
                return;
            }

            if (!is_explicit && cur_gen != 0 && (snap.state != 0U || snap.status != 0U)) {
                bridge->record_world_diag_event(
                    WorldDiagEvent::Kind::engine_leave_allowed,
                    caller_rva,
                    0ULL,
                    snap.status,
                    snap.member_count,
                    snap.state);
            }
        }

        auto* hook = g_leave_session_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(self);
        }
    } catch (...) {
        // Never allow C++ exceptions to cross game engine detour boundary.
    }
}

void __fastcall SessionBridge::session_steam_fail_detour(void* self, uint64_t error_code) noexcept {
    ScopedDetourGuard guard;
    try {
        auto* bridge = g_active_bridge.load(std::memory_order_acquire);
        if (g_detours_enabled.load(std::memory_order_acquire) && bridge != nullptr) {
            const auto snap = read_session_steam_fail_snapshot(self);
            bridge->record_world_diag_event(
                WorldDiagEvent::Kind::session_steam_fail,
                error_code,
                snap.er_lobby_id,
                snap.stage,
                snap.sock_state,
                0U);
        }

        auto* hook = g_session_steam_fail_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(self, error_code);
        }
    } catch (...) {
        // Never allow C++ exceptions to cross game engine detour boundary.
    }
}

void SessionBridge::capture_flag_snapshot_on_main_thread() {
    const uintptr_t flag_addr =
        g_capture_slots[static_cast<std::size_t>(SingletonId::event_flag_man)].address.load(
            std::memory_order_acquire);
    const auto desc = features::inspect_event_flag_man(flag_addr);
    if (!desc) {
        return;
    }
    auto blob = features::capture_event_flag_snapshot(*desc);
    if (blob.empty()) {
        return;
    }
    std::lock_guard<std::mutex> lock(snapshot_mutex_);
    cached_flag_snapshot_ = std::move(blob);
}

void SessionBridge::observe_world_session_on_main_thread(const void* session_mgr) noexcept {
    const auto basic = read_session_basic_snapshot(session_mgr);
    if (!basic.valid) {
        return;
    }
    const uint64_t current_gen = world_session_generation_.load(std::memory_order_acquire);
    const uint64_t host_gen = active_host_generation_.load(std::memory_order_acquire);
    const bool is_current_host = (host_gen != 0 && host_gen == current_gen);
    const uint64_t er_lobby = is_current_host ? read_active_er_session_lobby_id(session_mgr) : 0ULL;

    std::lock_guard<std::mutex> lock(world_obs_mutex_);
    observed_world_.state = basic.state;
    observed_world_.status = basic.status;
    observed_world_.member_count = basic.member_count;
    observed_world_.er_lobby_id = er_lobby;
    observed_world_.generation = is_current_host ? host_gen : current_gen;
}

void SessionBridge::record_world_diag_event(
    WorldDiagEvent::Kind kind,
    uint64_t code_or_rva,
    uint64_t er_lobby_id,
    uint32_t field_a,
    uint32_t field_b,
    uint32_t field_c) noexcept {
    try {
        std::lock_guard<std::mutex> lock(world_diag_mutex_);
        if (world_diag_events_.size() >= max_world_diag_events) {
            world_diag_events_.pop_front();
        }
        world_diag_events_.push_back(WorldDiagEvent{
            kind,
            code_or_rva,
            er_lobby_id,
            field_a,
            field_b,
            field_c,
        });
    } catch (...) {
        // Never allow allocation exceptions to escape detour boundary.
    }
}

void SessionBridge::sync_world_session_state() {
    std::deque<WorldDiagEvent> diag_batch;
    {
        std::lock_guard<std::mutex> lock(world_diag_mutex_);
        diag_batch.swap(world_diag_events_);
    }
    for (const auto& ev : diag_batch) {
        switch (ev.kind) {
            case WorldDiagEvent::Kind::auto_leave_suppressed:
                logger_.info("WorldSession",
                             "Suppressed empty-host auto-leave from CSSessionManagerImp::Update (count=" +
                                 std::to_string(ev.field_c) + ", caller_rva=" +
                                 format_hex(static_cast<uintptr_t>(ev.code_or_rva)) +
                                 ", status=" + std::to_string(ev.field_a) +
                                 ", members=" + std::to_string(ev.field_b) + ")");
                break;
            case WorldDiagEvent::Kind::engine_leave_allowed:
                logger_.info("WorldSession",
                             "Engine invoked CSSessionManagerImp::LeaveSession (caller_rva=" +
                                 format_hex(static_cast<uintptr_t>(ev.code_or_rva)) +
                                 ", state=" + std::to_string(ev.field_c) +
                                 ", status=" + std::to_string(ev.field_a) +
                                 ", members=" + std::to_string(ev.field_b) + ")");
                break;
            case WorldDiagEvent::Kind::session_steam_fail:
                logger_.warning("WorldSession",
                                "SessionSteam::FailRequest " +
                                    features::describe_session_steam_error(ev.code_or_rva) +
                                    " (stage=" + std::to_string(ev.field_a) +
                                    ", sock_state=" + std::to_string(ev.field_b) +
                                    ", er_lobby=" + std::to_string(ev.er_lobby_id) + ")");
                break;
        }
    }

    const auto session_state = transport_.state();
    if (session_state == net::SessionState::idle) {
        return;
    }

    ObservedWorldSession snap{};
    {
        std::lock_guard<std::mutex> lock(world_obs_mutex_);
        snap = observed_world_;
    }

    const uint64_t current_gen = world_session_generation_.load(std::memory_order_acquire);
    if (snap.generation != current_gen) {
        return;
    }

    if (snap.state != last_logged_world_state_ ||
        snap.status != last_logged_world_status_ ||
        snap.member_count != last_logged_world_members_) {
        last_logged_world_state_ = snap.state;
        last_logged_world_status_ = snap.status;
        last_logged_world_members_ = snap.member_count;
        logger_.info("WorldSession",
                     "CSSessionManagerImp state=" + std::to_string(snap.state) +
                         ", status=" + std::to_string(snap.status) +
                         ", members=" + std::to_string(snap.member_count) +
                         (snap.er_lobby_id != 0 ? (", er_lobby=" + std::to_string(snap.er_lobby_id)) : ""));
    }

    if (session_state == net::SessionState::hosting &&
        snap.er_lobby_id != 0 &&
        snap.er_lobby_id != published_er_lobby_id_) {
        published_er_lobby_id_ = snap.er_lobby_id;
        coordinator_.set_host_world_join_info(features::WorldJoinInfo{snap.er_lobby_id});
        logger_.info("WorldSession",
                     "Published host Elden Ring game lobby " + std::to_string(snap.er_lobby_id) + " to guests");
    }
}

void SessionBridge::install_singleton_capture_hook(
    SingletonId id,
    const std::optional<ResolvedVTable>& vt,
    const PeImageView& pe) {
    const auto idx = static_cast<std::size_t>(id);
    if (!vt.has_value() || idx >= SingletonRegistry::slot_count) {
        return;
    }

    auto site_res = find_constructor_capture_site(pe, *vt);
    if (!site_res) {
        logger_.debug("Singletons", site_res.error());
        return;
    }

    const auto& site = site_res.value();
    g_capture_slots[idx].reg.store(site.this_register, std::memory_order_release);
    g_capture_slots[idx].address.store(0, std::memory_order_release);

    const auto detour = detour_for_singleton(id);
    if (detour == nullptr) {
        return;
    }

    const std::string hook_name = std::string("ctor_") + singleton_name(id);
    auto hook_res = hooks_.install_mid(hook_name, reinterpret_cast<void*>(site.hook_va), detour);
    if (hook_res) {
        targets_.ctor_sites[idx] = site;
        logger_.info("Singletons",
                     std::string("Installed post-ctor capture for ") + singleton_name(id) + " at " +
                         format_hex(site.hook_va) + " (reg=" + register_name(site.this_register) +
                         (site.is_post_construction ? ", epilogue)" : ", direct)"));
    } else {
        logger_.warning("Singletons", hook_res.error());
    }
}

void SessionBridge::install_milestone4_hooks() {
    const auto& fns = targets_.functions;

    // Create inline hook disabled -> publish trampoline -> enable (zero race window).
    auto install_and_publish = [&](std::string_view name,
                                   uintptr_t target_va,
                                   void* detour,
                                   std::shared_ptr<SafetyHookInline>& member_slot,
                                   std::atomic<SafetyHookInline*>& global_slot) -> bool {
        auto res = hooks_.install_inline(
            name, reinterpret_cast<void*>(target_va), detour, safetyhook::InlineHook::StartDisabled);
        if (!res) {
            logger_.warning("Hooks", res.error());
            return false;
        }
        member_slot = res.value();
        global_slot.store(member_slot.get(), std::memory_order_release);
        if (!member_slot->enable()) {
            global_slot.store(nullptr, std::memory_order_release);
            member_slot.reset();
            logger_.warning("Hooks", "Failed to enable inline hook: " + std::string(name));
            return false;
        }
        return true;
    };

    if (fns.has_steam_relay_targets()) {
        if (install_and_publish(
                "steam_conn_send_p2p",
                fns.steam_conn_mgr_send_p2p_va,
                reinterpret_cast<void*>(&SessionBridge::send_p2p_detour),
                send_p2p_hook_,
                g_send_p2p_trampoline)) {
            logger_.info("VanillaRelay",
                         "Hooked SteamConnectionManager::SendP2P at " +
                             format_hex(fns.steam_conn_mgr_send_p2p_va));
        }
        if (install_and_publish(
                "steam_conn_poll_p2p",
                fns.steam_conn_mgr_poll_p2p_va,
                reinterpret_cast<void*>(&SessionBridge::poll_p2p_detour),
                poll_p2p_hook_,
                g_poll_p2p_trampoline)) {
            logger_.info("VanillaRelay",
                         "Hooked SteamConnectionManager::PollP2P at " +
                             format_hex(fns.steam_conn_mgr_poll_p2p_va) +
                             " (deliver=" + format_hex(fns.steam_conn_deliver_inbound_va) + ")");
        }
    } else {
        logger_.warning("VanillaRelay", "SteamConnectionManager P2P targets incomplete; vanilla relay disabled");
    }

    if (fns.event_flag_set_va != 0) {
        if (install_and_publish(
                "event_flag_set",
                fns.event_flag_set_va,
                reinterpret_cast<void*>(&SessionBridge::set_event_flag_detour),
                set_flag_hook_,
                g_set_flag_trampoline)) {
            logger_.info("FlagSync",
                         "Hooked CSFD4VirtualMemoryFlag::SetFlag at " +
                             format_hex(fns.event_flag_set_va));
        }
    } else {
        logger_.warning("FlagSync", "CSFD4VirtualMemoryFlag::SetFlag target not found");
    }

    if (fns.has_session_lifecycle_targets()) {
        if (install_and_publish(
                "session_mgr_update",
                fns.session_mgr_update_va,
                reinterpret_cast<void*>(&SessionBridge::session_update_detour),
                session_update_hook_,
                g_session_update_trampoline)) {
            logger_.info("WorldSession",
                         "Hooked CSSessionManagerImp::Update at " +
                             format_hex(fns.session_mgr_update_va) +
                             " (end=" + format_hex(fns.session_mgr_update_end_va) +
                             ", create=" + format_hex(fns.session_mgr_create_va) +
                             ", join=" + format_hex(fns.session_mgr_join_va) +
                             ", leave=" + format_hex(fns.session_mgr_leave_va) +
                             ", sock_enable=" + format_hex(fns.session_sockets_set_enabled_va) +
                             ", sock_init=" + format_hex(fns.session_sockets_init_va) +
                             ", on_be_join=" + format_hex(fns.session_set_on_be_join_va) + ")");
        }
        if (install_and_publish(
                "session_mgr_leave",
                fns.session_mgr_leave_va,
                reinterpret_cast<void*>(&SessionBridge::leave_session_detour),
                leave_session_hook_,
                g_leave_session_trampoline)) {
            logger_.info("WorldSession",
                         "Hooked CSSessionManagerImp::LeaveSession guard at " +
                             format_hex(fns.session_mgr_leave_va));
        }
    } else {
        logger_.warning("WorldSession", "CSSessionManagerImp lifecycle targets incomplete");
    }

    if (fns.session_steam_fail_request_va != 0) {
        if (install_and_publish(
                "session_steam_fail_request",
                fns.session_steam_fail_request_va,
                reinterpret_cast<void*>(&SessionBridge::session_steam_fail_detour),
                session_steam_fail_hook_,
                g_session_steam_fail_trampoline)) {
            logger_.info("WorldSession",
                         "Hooked DLNR3D::SessionSteam::FailRequest at " +
                             format_hex(fns.session_steam_fail_request_va));
        }
    } else {
        logger_.warning("WorldSession", "DLNR3D::SessionSteam::FailRequest target not resolved");
    }
}

void SessionBridge::wire_coordinator_callbacks() {
    transport_.set_vanilla_relay_callback(
        [this](uint64_t sender_steam_id, std::span<const uint8_t> payload) {
            (void)vanilla_relay_.enqueue_inbound(sender_steam_id, payload);
        });

    // Main-thread-safe snapshot provider: requests fresh main-thread capture and returns
    // immutable cached snapshot (eliminates cross-thread data race on CSFD4VirtualMemoryFlag).
    coordinator_.set_snapshot_provider([this]() -> std::vector<uint8_t> {
        snapshot_capture_requested_.store(true, std::memory_order_release);
        std::lock_guard<std::mutex> lock(snapshot_mutex_);
        return cached_flag_snapshot_;
    });

    coordinator_.set_snapshot_applied_callback(
        [this](uint64_t host_id, std::span<const uint8_t> blob) {
            std::vector<uint8_t> copy(blob.begin(), blob.end());
            const bool queued = main_thread_queue_.enqueue_priority(
                [this, host_id, data = std::move(copy)](void* /*session_mgr*/) {
                    const uintptr_t flag_addr =
                        g_capture_slots[static_cast<std::size_t>(SingletonId::event_flag_man)].address.load(
                            std::memory_order_acquire);
                    const auto desc = features::inspect_event_flag_man(flag_addr);
                    if (desc && features::apply_event_flag_snapshot(*desc, data)) {
                        logger_.info("FlagSync",
                                     "Applied live event-flag snapshot (" + std::to_string(data.size()) +
                                         " bytes) from host " + std::to_string(host_id));
                    } else {
                        logger_.warning("FlagSync",
                                        "Skipped event-flag snapshot apply (size mismatch or manager not ready)");
                    }
                });
            if (!queued) {
                logger_.warning("FlagSync", "Priority main-thread queue full; dropped event-flag snapshot apply");
            }
        });

    coordinator_.set_flag_delta_callback(
        [this](uint64_t sender_id, features::EventFlagDelta delta) {
            const bool queued = main_thread_queue_.enqueue([this, sender_id, delta](void* /*session_mgr*/) {
                if (!g_detours_enabled.load(std::memory_order_acquire)) {
                    return;
                }
                const uintptr_t flag_addr =
                    g_capture_slots[static_cast<std::size_t>(SingletonId::event_flag_man)].address.load(
                        std::memory_order_acquire);
                auto* hook = g_set_flag_trampoline.load(std::memory_order_acquire);
                if (flag_addr == 0 || hook == nullptr) {
                    return;
                }
                features::ScopedRemoteFlagApplyGuard guard;
                hook->call<void>(
                    reinterpret_cast<void*>(flag_addr),
                    delta.flag_id,
                    static_cast<uint32_t>(delta.state ? 1U : 0U));
                logger_.debug("FlagSync",
                              "Applied live flag delta " + std::to_string(delta.flag_id) + "=" +
                                  (delta.state ? "1" : "0") + " from " + std::to_string(sender_id));
            });
            if (!queued) {
                logger_.debug("FlagSync", "Main-thread flag delta queue full; dropped delta");
            }
        });

    coordinator_.set_peer_event_callback(
        [this](uint64_t peer_id, const std::string& name, bool joined) {
            if (joined) {
                logger_.info("Session",
                             "Peer joined lobby: " + name + " (" + std::to_string(peer_id) + ")");
                snapshot_capture_requested_.store(true, std::memory_order_release);
            } else {
                logger_.info("Session",
                             "Peer left lobby: " + std::to_string(peer_id));
            }
        });

    coordinator_.set_world_join_info_callback(
        [this](uint64_t host_id, features::WorldJoinInfo info) {
            if (pending_world_join_.exchange(false, std::memory_order_acq_rel)) {
                const uint64_t gen = world_session_generation_.load(std::memory_order_acquire);
                logger_.info("WorldSession",
                             "Received host Elden Ring game lobby " +
                                 std::to_string(info.er_session_lobby_id) +
                                 " from host " + std::to_string(host_id) + "; triggering JoinSession");
                enqueue_world_join_session(info.er_session_lobby_id, gen);
            }
        });

    coordinator_.set_handshake_callback(
        [this](uint64_t sender_id, const std::string& name) {
            logger_.info("P2P",
                         "Two-way Tetherless P2P handshake verified with " + name +
                             " (" + std::to_string(sender_id) + ")");
        });
}

void SessionBridge::sync_captured_singletons() {
    // Atomic fallback read of verified .data CSSessionManagerImp* global if constructed pre-hook.
    if (targets_.functions.session_mgr_global_va != 0 &&
        g_capture_slots[static_cast<std::size_t>(SingletonId::session_manager)].address.load(
            std::memory_order_acquire) == 0) {
        const auto* global_slot = reinterpret_cast<const uintptr_t*>(targets_.functions.session_mgr_global_va);
        const uintptr_t global_ptr = std::atomic_ref<const uintptr_t>(*global_slot).load(std::memory_order_acquire);
        if (global_ptr != 0) {
            g_capture_slots[static_cast<std::size_t>(SingletonId::session_manager)].address.store(
                global_ptr, std::memory_order_release);
        }
    }

    for (std::size_t i = 0; i < SingletonRegistry::slot_count; ++i) {
        const uintptr_t addr = g_capture_slots[i].address.load(std::memory_order_acquire);
        if (addr == 0) {
            continue;
        }
        const auto id = static_cast<SingletonId>(i);
        singletons_.publish(id, addr);
        if (!logged_singletons_[i]) {
            logged_singletons_[i] = true;
            logger_.info("Singletons",
                         std::string("Captured live ") + singleton_name(id) + " instance at " +
                             format_hex(addr));
        }
    }
}

void SessionBridge::flush_outbound_flag_deltas() {
    std::vector<features::EventFlagDelta> batch;
    {
        std::lock_guard<std::mutex> lock(outbound_deltas_mutex_);
        const std::size_t take = std::min<std::size_t>(64, outbound_flag_deltas_.size());
        if (take == 0) {
            return;
        }
        batch.reserve(take);
        for (std::size_t i = 0; i < take; ++i) {
            batch.push_back(outbound_flag_deltas_.front());
            outbound_flag_deltas_.pop_front();
        }
    }
    for (const auto& delta : batch) {
        (void)coordinator_.broadcast_flag_delta(delta);
    }
}

bool SessionBridge::ensure_offline_socket_manager(void* session_mgr) {
    if (session_mgr == nullptr) {
        return false;
    }
    const void* net_imp = read_field_safe<void*>(session_mgr, offset_session_mgr_net_imp);
    if (net_imp == nullptr) {
        logger_.warning("WorldSession", "CSSessionManagerImp->p60 (SessionManagerSteam) is null");
        return false;
    }
    uintptr_t sock_mgr = read_field_safe<uintptr_t>(net_imp, offset_net_imp_socket_mgr);
    if (sock_mgr != 0) {
        return true;
    }
    const auto& fns = targets_.functions;
    if (!fns.has_offline_socket_init_targets()) {
        logger_.warning("WorldSession", "Offline SteamSocketManager init targets unresolved");
        return false;
    }

    const auto set_enabled = reinterpret_cast<SetSessionSocketsEnabledFn>(fns.session_sockets_set_enabled_va);
    const auto init_sockets = reinterpret_cast<InitSessionSocketsFn>(fns.session_sockets_init_va);
    set_enabled(1U);
    const bool init_ok = init_sockets(0U);

    sock_mgr = read_field_safe<uintptr_t>(net_imp, offset_net_imp_socket_mgr);
    const uint32_t net_state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_net_state);
    logger_.info("WorldSession",
                 std::string("Initialized offline SteamSocketManager (init_ok=") +
                     (init_ok ? "true" : "false") + ", socket_mgr=" + format_hex(sock_mgr) +
                     ", net_state=" + std::to_string(net_state) + ")");
    return sock_mgr != 0;
}

void SessionBridge::log_world_session_result(
    std::string_view op_label, bool ok, void* session_mgr, std::size_t handle_offset) {
    const uint32_t state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_state);
    const uint32_t status = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_status);
    const uint32_t net_state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_net_state);
    const uint32_t handle = read_field_safe<uint32_t>(session_mgr, handle_offset);
    const void* net_imp = read_field_safe<void*>(session_mgr, offset_session_mgr_net_imp);
    const uintptr_t sock_mgr = net_imp != nullptr
                                   ? read_field_safe<uintptr_t>(net_imp, offset_net_imp_socket_mgr)
                                   : 0;
    logger_.info("WorldSession",
                 std::string(op_label) + " -> " + (ok ? "OK" : "FALSE") +
                     " (state=" + std::to_string(state) + ", status=" + std::to_string(status) +
                     ", net_state=" + std::to_string(net_state) +
                     ", handle=" + std::to_string(handle) +
                     ", socket_mgr=" + format_hex(sock_mgr) + ")");
}

void SessionBridge::reset_session_buffers() {
    active_host_generation_.store(0, std::memory_order_release);
    suppressed_auto_leave_count_.store(0, std::memory_order_release);
    {
        std::lock_guard<std::mutex> lock(world_obs_mutex_);
        observed_world_ = {};
    }
    {
        std::lock_guard<std::mutex> lock(world_diag_mutex_);
        world_diag_events_.clear();
    }
    last_logged_world_state_ = 0;
    last_logged_world_status_ = 0;
    last_logged_world_members_ = 0;
    published_er_lobby_id_ = 0;
    coordinator_.reset();
    vanilla_relay_.clear();
    const auto st = vanilla_relay_.stats();
    relay_outbound_baseline_ = st.outbound_relayed;
    relay_inbound_baseline_ = st.inbound_delivered;
    next_outbound_relay_log_ = 1;
    next_inbound_relay_log_ = 1;
    std::lock_guard<std::mutex> lock(outbound_deltas_mutex_);
    outbound_flag_deltas_.clear();
}

void SessionBridge::enqueue_world_host_session(uint64_t generation, uint32_t attempts_remaining) {
    if (targets_.functions.session_mgr_create_va == 0) {
        logger_.warning("WorldSession", "Cannot trigger CreateSession: target unresolved");
        return;
    }
    const auto create_fn = reinterpret_cast<CreateSessionFn>(targets_.functions.session_mgr_create_va);
    const bool queued = main_thread_queue_.enqueue_priority(
        [this, create_fn, generation, attempts_remaining](void* session_mgr) {
            auto still_current = [&]() noexcept {
                return session_mgr != nullptr &&
                       g_detours_enabled.load(std::memory_order_acquire) &&
                       world_session_generation_.load(std::memory_order_acquire) == generation;
            };
            if (!still_current()) {
                return;
            }
            if (!ensure_offline_socket_manager(session_mgr)) {
                logger_.error("WorldSession",
                              "Aborting CreateSession: offline SteamSocketManager unavailable");
                return;
            }
            if (!still_current()) {
                return;
            }
            const uint32_t pre_net_state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_net_state);
            const uint32_t pre_status = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_status);
            if (pre_net_state == 1U || pre_status == 7U) {
                if (attempts_remaining > 0U) {
                    enqueue_world_host_session(generation, attempts_remaining - 1U);
                } else {
                    logger_.error("WorldSession",
                                  "Aborting CreateSession: world session remained initializing/leaving");
                }
                return;
            }

            const CreateSessionOpts opts{};
            const bool ok = create_fn(session_mgr, 0, default_world_max_players, &opts);
            if (ok && still_current()) {
                active_host_generation_.store(generation, std::memory_order_release);
            }
            log_world_session_result(
                "CSSessionManagerImp::CreateSession", ok, session_mgr, offset_session_mgr_create_handle);
        });
    if (!queued) {
        logger_.error("WorldSession", "Priority main-thread queue full; CreateSession could not be queued");
    }
}

void SessionBridge::enqueue_world_join_session(
    uint64_t er_session_lobby_id, uint64_t generation, uint32_t attempts_remaining) {
    if (targets_.functions.session_mgr_join_va == 0 ||
        !features::is_valid_steam_lobby_id(er_session_lobby_id)) {
        logger_.warning("WorldSession",
                        "Cannot trigger JoinSession: target unresolved or invalid Elden Ring lobby ID");
        return;
    }
    const auto join_fn = reinterpret_cast<JoinSessionFn>(targets_.functions.session_mgr_join_va);
    const auto on_be_join_fn = targets_.functions.session_set_on_be_join_va != 0
                                   ? reinterpret_cast<SetOnBeJoinInfoFn>(targets_.functions.session_set_on_be_join_va)
                                   : nullptr;
    const bool queued = main_thread_queue_.enqueue_priority(
        [this, join_fn, on_be_join_fn, er_session_lobby_id, generation, attempts_remaining](void* session_mgr) {
            auto still_current = [&]() noexcept {
                return session_mgr != nullptr &&
                       g_detours_enabled.load(std::memory_order_acquire) &&
                       world_session_generation_.load(std::memory_order_acquire) == generation;
            };
            if (!still_current()) {
                return;
            }
            if (!ensure_offline_socket_manager(session_mgr)) {
                logger_.error("WorldSession",
                              "Aborting JoinSession: offline SteamSocketManager unavailable");
                return;
            }
            if (!still_current()) {
                return;
            }
            const uint32_t pre_net_state = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_net_state);
            const uint32_t pre_status = read_field_safe<uint32_t>(session_mgr, offset_session_mgr_status);
            if (pre_net_state == 1U || pre_status == 7U) {
                if (attempts_remaining > 0U) {
                    enqueue_world_join_session(er_session_lobby_id, generation, attempts_remaining - 1U);
                } else {
                    logger_.error("WorldSession",
                                  "Aborting JoinSession: world session remained initializing/leaving");
                }
                return;
            }

            if (on_be_join_fn != nullptr) {
                const OnBeJoinInfo join_info{};
                on_be_join_fn(nullptr, &join_info);
            }
            const uint64_t lobby_id_buf = er_session_lobby_id;
            const SteamIdSpan span{&lobby_id_buf, &lobby_id_buf + 1};
            const CreateSessionOpts opts{};
            const bool ok = join_fn(session_mgr, 0, &span, default_world_max_players, &opts);
            log_world_session_result(
                "CSSessionManagerImp::JoinSession(er_lobby=" + std::to_string(er_session_lobby_id) + ")",
                ok, session_mgr, offset_session_mgr_join_handle);
        });
    if (!queued) {
        logger_.error("WorldSession", "Priority main-thread queue full; JoinSession could not be queued");
    }
}

void SessionBridge::log_relay_milestones() {
    constexpr uint64_t max_milestone = 1000000000ULL;
    const auto st = vanilla_relay_.stats();
    const uint64_t session_out =
        st.outbound_relayed >= relay_outbound_baseline_ ? (st.outbound_relayed - relay_outbound_baseline_) : 0;
    const uint64_t session_in =
        st.inbound_delivered >= relay_inbound_baseline_ ? (st.inbound_delivered - relay_inbound_baseline_) : 0;

    const bool out_hit = next_outbound_relay_log_ <= max_milestone && session_out >= next_outbound_relay_log_;
    const bool in_hit = next_inbound_relay_log_ <= max_milestone && session_in >= next_inbound_relay_log_;
    if (!out_hit && !in_hit) {
        return;
    }

    auto advance = [&](uint64_t current, uint64_t& next_threshold) noexcept {
        while (next_threshold <= max_milestone && current >= next_threshold) {
            next_threshold = (next_threshold >= max_milestone)
                                 ? std::numeric_limits<uint64_t>::max()
                                 : (next_threshold * 10ULL);
        }
    };
    advance(session_out, next_outbound_relay_log_);
    advance(session_in, next_inbound_relay_log_);

    logger_.info("VanillaRelay",
                 "Game packets relayed (outbound=" + std::to_string(session_out) +
                     ", inbound_delivered=" + std::to_string(session_in) +
                     ", dropped=" + std::to_string(st.inbound_dropped) + ")");
}

void SessionBridge::enqueue_world_leave_session() {
    if (targets_.functions.session_mgr_leave_va == 0) {
        return;
    }
    const auto leave_fn = reinterpret_cast<LeaveSessionFn>(targets_.functions.session_mgr_leave_va);
    const bool queued = main_thread_queue_.enqueue_priority([this, leave_fn](void* session_mgr) {
        if (session_mgr == nullptr || !g_detours_enabled.load(std::memory_order_acquire)) {
            return;
        }
        ScopedExplicitLeaveGuard leave_guard;
        auto* hook = g_leave_session_trampoline.load(std::memory_order_acquire);
        if (hook != nullptr) {
            hook->call<void>(session_mgr);
        } else {
            leave_fn(session_mgr);
        }
        logger_.info("WorldSession", "Invoked CSSessionManagerImp::LeaveSession");
    });
    if (!queued) {
        logger_.error("WorldSession", "Priority main-thread queue full; LeaveSession could not be queued");
    }
}

void SessionBridge::poll_session_hotkeys() {
    if (!is_game_window_focused()) {
        prev_hotkey_down_.fill(false);
        return;
    }

    constexpr std::array<int, 3> keys = {VK_F9, VK_F10, VK_F11};
    for (std::size_t i = 0; i < keys.size(); ++i) {
        const bool down = (GetAsyncKeyState(keys[i]) & 0x8000) != 0;
        const bool rising_edge = down && !prev_hotkey_down_[i];
        prev_hotkey_down_[i] = down;
        if (!rising_edge) {
            continue;
        }

        if (i == 0) {  // F9: Host session
            if (coop_password_.empty()) {
                logger_.warning("Session", "Set cooppassword in tetherless_settings.ini before hosting (F9)");
                continue;
            }
            pending_world_join_.store(false, std::memory_order_release);
            if (transport_.state() != net::SessionState::idle) {
                enqueue_world_leave_session();
                (void)world_session_generation_.fetch_add(1U, std::memory_order_acq_rel);
                reset_session_buffers();
            }
            auto res = transport_.host_session(coop_password_);
            if (res) {
                const uint64_t gen = world_session_generation_.fetch_add(1U, std::memory_order_acq_rel) + 1U;
                reset_session_buffers();
                snapshot_capture_requested_.store(true, std::memory_order_release);
                logger_.info("Session", "Hosting Tetherless lobby " + std::to_string(res.value()));
                enqueue_world_host_session(gen);
            } else {
                logger_.error("Session", "Host failed: " + res.error());
            }
        } else if (i == 1) {  // F10: Join session
            if (coop_password_.empty()) {
                logger_.warning("Session", "Set cooppassword in tetherless_settings.ini before joining (F10)");
                continue;
            }
            pending_world_join_.store(false, std::memory_order_release);
            if (transport_.state() != net::SessionState::idle) {
                enqueue_world_leave_session();
                (void)world_session_generation_.fetch_add(1U, std::memory_order_acq_rel);
                reset_session_buffers();
            }
            auto res = transport_.join_session_by_password(coop_password_);
            if (res) {
                (void)world_session_generation_.fetch_add(1U, std::memory_order_acq_rel);
                reset_session_buffers();
                pending_world_join_.store(true, std::memory_order_release);
                logger_.info("Session", "Joined Tetherless lobby " + std::to_string(res.value()));
                logger_.info("WorldSession",
                             "Waiting for host Elden Ring game lobby ID before triggering JoinSession");
            } else {
                logger_.error("Session", "Join failed: " + res.error());
            }
        } else if (i == 2) {  // F11: Leave session
            pending_world_join_.store(false, std::memory_order_release);
            world_session_generation_.fetch_add(1U, std::memory_order_acq_rel);
            if (transport_.state() != net::SessionState::idle) {
                enqueue_world_leave_session();
                transport_.leave_session();
                reset_session_buffers();
                logger_.info("Session", "Left Tetherless lobby");
            }
        }
    }
}

bool SessionBridge::initialize(
    std::span<const uint8_t> main_module_image,
    uintptr_t module_base,
    const core::ModConfig& config) {
    bool expected = false;
    if (!initialized_.compare_exchange_strong(expected, true)) {
        logger_.warning("SessionBridge", "initialize() called more than once; ignoring");
        return true;
    }

    if (main_module_image.empty() || module_base == 0) {
        initialized_.store(false);
        logger_.error("SessionBridge", "Invalid main module image span or base address");
        return false;
    }

    coop_password_ = config.coop_password;
    module_base_ = module_base;
    module_end_ = (module_base <= std::numeric_limits<uintptr_t>::max() - main_module_image.size())
                      ? (module_base + main_module_image.size())
                      : std::numeric_limits<uintptr_t>::max();

    auto pe_res = parse_pe64_image(main_module_image, module_base, ImageLayout::mapped_memory);
    if (!pe_res) {
        initialized_.store(false);
        logger_.error("SessionBridge", "PE64 parse failed: " + pe_res.error());
        return false;
    }
    const auto& pe = pe_res.value();

    // 1. Dynamically resolve core Elden Ring vtables & Milestone 4 function targets
    auto resolve_and_log = [&](std::string_view rtti,
                               std::optional<ResolvedVTable>& slot,
                               std::size_t max_slots = 32) {
        auto vt = resolve_rtti_vtable(pe, rtti, max_slots);
        if (vt) {
            logger_.info("RTTI",
                         std::string(rtti) + " -> vtable " + format_hex(vt.value().vtable_va) +
                             " (" + std::to_string(vt.value().slots.size()) + " slots)");
            slot = std::move(vt).value();
        } else {
            logger_.warning("RTTI", vt.error());
        }
    };

    resolve_and_log(".?AVMTInternalThreadSteamSocketManager@DLNW3D@@", targets_.steam_socket_manager_vt);
    resolve_and_log(".?AVSteamConnectionManager@DLNW3D@@", targets_.steam_connection_manager_vt);
    resolve_and_log(".?AVCSSessionManagerImp@CS@@", targets_.session_manager_vt);
    resolve_and_log(".?AVSessionSteam@DLNR3D@@", targets_.session_steam_vt, 64);
    resolve_and_log(".?AVCSFD4VirtualMemoryFlag@CS@@", targets_.event_flag_man_vt);
    if (!targets_.event_flag_man_vt.has_value()) {
        resolve_and_log(".?AVCSEventFlagMan@CS@@", targets_.event_flag_man_vt);
    }
    resolve_and_log(".?AVWorldChrManImp@CS@@", targets_.world_chr_man_vt);
    resolve_and_log(".?AVCSRegulationManagerImp@CS@@", targets_.regulation_manager_vt);
    resolve_and_log(".?AVSoloParamRepositoryImp@CS@@", targets_.solo_param_repo_vt);

    targets_.functions = resolve_game_functions(
        pe, targets_.steam_connection_manager_vt, targets_.session_manager_vt, targets_.session_steam_vt);

    // 2. Wire callbacks before exposing bridge & enabling detours
    wire_coordinator_callbacks();
    g_active_bridge.store(this, std::memory_order_release);
    g_detours_enabled.store(true, std::memory_order_release);

    // 3. Save-file isolation (.sl2 -> custom extension, e.g. .tl2 or .co2)
    auto ext_res = features::format_wide_save_extension(config.save_file_extension);
    const std::wstring wide_ext = ext_res ? std::move(ext_res).value() : L".tl2";
    if (!ext_res) {
        logger_.warning("SaveIsolation", ext_res.error() + "; falling back to .tl2");
    }

    auto sl2_site = features::locate_sl2_append_site(pe);
    if (sl2_site) {
        publish_save_extension(wide_ext);

        auto hook_res = hooks_.install_mid(
            "save_extension_append",
            reinterpret_cast<void*>(sl2_site.value().patch_site_va),
            &SessionBridge::save_extension_mid_detour);
        if (hook_res) {
            targets_.save_extension_site = sl2_site.value();
            logger_.info("SaveIsolation",
                         "Installed SafetyHookMid save-extension redirect at " +
                             format_hex(sl2_site.value().patch_site_va));
        } else {
            g_active_save_ext.store(nullptr, std::memory_order_release);
            logger_.error("SaveIsolation", hook_res.error());
        }
    } else {
        logger_.warning("SaveIsolation", sl2_site.error());
    }

    // 4. Install post-construction capture hooks + Milestone 4 inline hooks
    install_singleton_capture_hook(SingletonId::steam_socket_manager, targets_.steam_socket_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::session_manager, targets_.session_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::event_flag_man, targets_.event_flag_man_vt, pe);
    install_singleton_capture_hook(SingletonId::world_chr_man, targets_.world_chr_man_vt, pe);
    install_singleton_capture_hook(SingletonId::regulation_manager, targets_.regulation_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::solo_param_repo, targets_.solo_param_repo_vt, pe);
    install_milestone4_hooks();

    logger_.info("SessionBridge",
                 "Tetherless Milestone 4 bridge initialized (hotkeys: F9=Host, F10=Join, F11=Leave)");
    return true;
}

void SessionBridge::tick() {
    if (!initialized_.load(std::memory_order_acquire)) {
        return;
    }
    sync_captured_singletons();
    poll_session_hotkeys();
    flush_outbound_flag_deltas();
    coordinator_.tick(features::SessionCoordinator::Clock::now(), 64);
    sync_world_session_state();
    log_relay_milestones();
}

bool SessionBridge::shutdown() noexcept {
    if (!initialized_.exchange(false, std::memory_order_acq_rel)) {
        return hooks_safely_removed_.load(std::memory_order_acquire);
    }
    try {
        // Phase 1: Gate detours & unpatch target instructions FIRST while callbacks & trampolines stay alive.
        g_detours_enabled.store(false, std::memory_order_release);
        g_active_bridge.store(nullptr, std::memory_order_release);
        g_active_save_ext.store(nullptr, std::memory_order_release);
        pending_world_join_.store(false, std::memory_order_release);
        active_host_generation_.store(0, std::memory_order_release);
        world_session_generation_.fetch_add(1U, std::memory_order_acq_rel);
        hooks_.disable_all();

        // Phase 2: Wait for all in-flight detours to exit before tearing down callbacks/trampolines.
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
        while (g_active_detours.load(std::memory_order_acquire) != 0 &&
               std::chrono::steady_clock::now() < drain_deadline) {
            Sleep(1);
        }

        // Phase 3: Now safe to tear down coordinator, transport, and queues.
        transport_.set_vanilla_relay_callback({});
        coordinator_.set_snapshot_provider({});
        coordinator_.set_snapshot_applied_callback({});
        coordinator_.set_flag_delta_callback({});
        coordinator_.set_peer_event_callback({});
        coordinator_.set_handshake_callback({});
        coordinator_.set_world_join_info_callback({});
        coordinator_.reset();
        transport_.leave_session();
        main_thread_queue_.clear();
        vanilla_relay_.clear();
        {
            std::lock_guard<std::mutex> lock(world_obs_mutex_);
            observed_world_ = {};
        }
        {
            std::lock_guard<std::mutex> lock(world_diag_mutex_);
            world_diag_events_.clear();
        }
        suppressed_auto_leave_count_.store(0, std::memory_order_release);
        last_logged_world_state_ = 0;
        last_logged_world_status_ = 0;
        last_logged_world_members_ = 0;
        published_er_lobby_id_ = 0;
        {
            std::lock_guard<std::mutex> lock(outbound_deltas_mutex_);
            outbound_flag_deltas_.clear();
        }
        {
            std::lock_guard<std::mutex> lock(snapshot_mutex_);
            cached_flag_snapshot_.clear();
        }

        const bool drained = (g_active_detours.load(std::memory_order_acquire) == 0);
        hooks_safely_removed_.store(drained, std::memory_order_release);

        if (drained) {
            // Brief quiescent grace period so any thread exiting m_stub/trampoline epilogue finishes
            // before SafetyHook frees stub/trampoline pages on hot-unload.
            Sleep(50);
            g_send_p2p_trampoline.store(nullptr, std::memory_order_release);
            g_poll_p2p_trampoline.store(nullptr, std::memory_order_release);
            g_set_flag_trampoline.store(nullptr, std::memory_order_release);
            g_session_update_trampoline.store(nullptr, std::memory_order_release);
            g_leave_session_trampoline.store(nullptr, std::memory_order_release);
            g_session_steam_fail_trampoline.store(nullptr, std::memory_order_release);
            send_p2p_hook_.reset();
            poll_p2p_hook_.reset();
            set_flag_hook_.reset();
            session_update_hook_.reset();
            leave_session_hook_.reset();
            session_steam_fail_hook_.reset();
            hooks_.remove_all();
            logger_.info("SessionBridge", "Removed all hooks cleanly");
        } else {
            logger_.warning("SessionBridge",
                            "Active detour did not drain within 500ms; keeping trampolines pinned");
        }

        for (auto& slot : g_capture_slots) {
            slot.address.store(0, std::memory_order_release);
        }
        singletons_.clear_all();
        return drained;
    } catch (...) {
        hooks_safely_removed_.store(false, std::memory_order_release);
        return false;
    }
}

}  // namespace tetherless::game
