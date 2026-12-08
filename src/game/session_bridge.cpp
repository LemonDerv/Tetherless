#include "game/session_bridge.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>

namespace tetherless::game {

namespace {

// Active-detour counter and enable gate so shutdown() disables all hooks and waits
// for in-flight detours to exit before freeing SafetyHookMid stub/trampoline memory.
std::atomic<bool> g_detours_enabled{false};
std::atomic<uint32_t> g_active_detours{0};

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

// Immortal static double-buffer for save extension string so the mid-hook detour
// atomically reads a consistent (ptr, len) snapshot with zero heap reallocation or UAF.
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

// Immortal static singleton capture slots so SafetyHookMid detours never touch heap state.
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

void SessionBridge::sync_captured_singletons() {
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
            coordinator_.reset();
            auto res = transport_.host_session(coop_password_);
            if (res) {
                logger_.info("Session", "Hosting Tetherless lobby " + std::to_string(res.value()));
            } else {
                logger_.error("Session", "Host failed: " + res.error());
            }
        } else if (i == 1) {  // F10: Join session
            if (coop_password_.empty()) {
                logger_.warning("Session", "Set cooppassword in tetherless_settings.ini before joining (F10)");
                continue;
            }
            coordinator_.reset();
            auto res = transport_.join_session_by_password(coop_password_);
            if (res) {
                logger_.info("Session", "Joined Tetherless lobby " + std::to_string(res.value()));
            } else {
                logger_.error("Session", "Join failed: " + res.error());
            }
        } else if (i == 2) {  // F11: Leave session
            if (transport_.state() != net::SessionState::idle) {
                transport_.leave_session();
                coordinator_.reset();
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

    auto pe_res = parse_pe64_image(main_module_image, module_base, ImageLayout::mapped_memory);
    if (!pe_res) {
        initialized_.store(false);
        logger_.error("SessionBridge", "PE64 parse failed: " + pe_res.error());
        return false;
    }
    const auto& pe = pe_res.value();

    g_detours_enabled.store(true, std::memory_order_release);

    // 1. Save-file isolation (.sl2 -> custom extension, e.g. .tl2 or .co2)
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

    // 2. Dynamically resolve core Elden Ring vtables via MSVC RTTI
    auto resolve_and_log = [&](std::string_view rtti, std::optional<ResolvedVTable>& slot) {
        auto vt = resolve_rtti_vtable(pe, rtti);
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
    resolve_and_log(".?AVCSFD4VirtualMemoryFlag@CS@@", targets_.event_flag_man_vt);
    if (!targets_.event_flag_man_vt.has_value()) {
        resolve_and_log(".?AVCSEventFlagMan@CS@@", targets_.event_flag_man_vt);
    }
    resolve_and_log(".?AVWorldChrManImp@CS@@", targets_.world_chr_man_vt);
    resolve_and_log(".?AVCSRegulationManagerImp@CS@@", targets_.regulation_manager_vt);
    resolve_and_log(".?AVSoloParamRepositoryImp@CS@@", targets_.solo_param_repo_vt);

    // 3. Install post-construction capture hooks for live singleton pointers
    install_singleton_capture_hook(SingletonId::steam_socket_manager, targets_.steam_socket_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::session_manager, targets_.session_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::event_flag_man, targets_.event_flag_man_vt, pe);
    install_singleton_capture_hook(SingletonId::world_chr_man, targets_.world_chr_man_vt, pe);
    install_singleton_capture_hook(SingletonId::regulation_manager, targets_.regulation_manager_vt, pe);
    install_singleton_capture_hook(SingletonId::solo_param_repo, targets_.solo_param_repo_vt, pe);

    // 4. Wire inbound vanilla relay + event-flag sync logging callbacks
    transport_.set_vanilla_relay_callback(
        [this](uint64_t /*sender_steam_id*/, std::span<const uint8_t> /*payload*/) {
            relayed_vanilla_frames_.fetch_add(1, std::memory_order_relaxed);
        });

    coordinator_.set_snapshot_applied_callback(
        [this](uint64_t host_id, std::span<const uint8_t> blob) {
            logger_.info("FlagSync",
                         "Received complete event-flag snapshot (" + std::to_string(blob.size()) +
                             " bytes) from host " + std::to_string(host_id));
        });

    coordinator_.set_flag_delta_callback(
        [this](uint64_t sender_id, features::EventFlagDelta delta) {
            logger_.debug("FlagSync",
                          "Received flag delta " + std::to_string(delta.flag_id) + "=" +
                              (delta.state ? "1" : "0") + " from " + std::to_string(sender_id));
        });

    logger_.info("SessionBridge",
                 "Tetherless Milestone 3 bridge initialized (hotkeys: F9=Host, F10=Join, F11=Leave)");
    return true;
}

void SessionBridge::tick() {
    if (!initialized_.load(std::memory_order_acquire)) {
        return;
    }
    sync_captured_singletons();
    poll_session_hotkeys();
    coordinator_.tick(features::SessionCoordinator::Clock::now(), 64);
}

void SessionBridge::shutdown() noexcept {
    if (!initialized_.exchange(false, std::memory_order_acq_rel)) {
        return;
    }
    try {
        transport_.set_vanilla_relay_callback({});
        coordinator_.set_snapshot_provider({});
        coordinator_.set_snapshot_applied_callback({});
        coordinator_.set_flag_delta_callback({});
        coordinator_.reset();
        transport_.leave_session();

        // Phase 1: Gate detours and unpatch target instructions while stubs remain mapped.
        g_detours_enabled.store(false, std::memory_order_release);
        g_active_save_ext.store(nullptr, std::memory_order_release);
        hooks_.disable_all();

        // Phase 2: Wait briefly for any preempted in-flight detour to exit before freeing stubs.
        const auto drain_deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(250);
        while (g_active_detours.load(std::memory_order_acquire) != 0 &&
               std::chrono::steady_clock::now() < drain_deadline) {
            Sleep(1);
        }

        // Phase 3: Destroy SafetyHook instances only once active detours drained.
        if (g_active_detours.load(std::memory_order_acquire) == 0) {
            hooks_.remove_all();
        }
        for (auto& slot : g_capture_slots) {
            slot.address.store(0, std::memory_order_release);
        }
        singletons_.clear_all();
        logger_.info("SessionBridge", "Removed all hooks cleanly");
    } catch (...) {
        // Destructor/shutdown boundary is noexcept; swallow unexpected logging exceptions.
    }
}

}  // namespace tetherless::game
