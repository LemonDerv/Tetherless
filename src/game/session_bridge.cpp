#include "game/session_bridge.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace tetherless::game {

namespace {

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

std::string format_hex(uintptr_t addr) {
    char buf[32]{};
    std::snprintf(buf, sizeof(buf), "0x%llX", static_cast<unsigned long long>(addr));
    return std::string(buf);
}

}  // namespace

void SessionBridge::save_extension_mid_detour(SafetyHookContext& ctx) {
    const SaveExtSnapshot* snap = g_active_save_ext.load(std::memory_order_acquire);
    if (snap != nullptr && snap->length > 0) {
        ctx.rdx = reinterpret_cast<uintptr_t>(snap->text.data());
        ctx.r8 = static_cast<uintptr_t>(snap->length);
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

    auto pe_res = parse_pe64_image(main_module_image, module_base, ImageLayout::mapped_memory);
    if (!pe_res) {
        initialized_.store(false);
        logger_.error("SessionBridge", "PE64 parse failed: " + pe_res.error());
        return false;
    }
    const auto& pe = pe_res.value();

    // 1. Save-file isolation (.sl2 -> custom extension, e.g. .tl2 or .co2)
    auto ext_res = features::format_wide_save_extension(config.save_file_extension);
    const std::wstring wide_ext = ext_res ? std::move(ext_res).value() : L".tl2";
    if (!ext_res) {
        logger_.warning("SaveIsolation", ext_res.error() + "; falling back to .tl2");
    }

    auto sl2_site = features::locate_sl2_append_site(pe);
    if (sl2_site) {
        targets_.save_extension_site = sl2_site.value();
        publish_save_extension(wide_ext);

        auto hook_res = hooks_.install_mid(
            "save_extension_append",
            reinterpret_cast<void*>(sl2_site.value().patch_site_va),
            &SessionBridge::save_extension_mid_detour);
        if (hook_res) {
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
    resolve_and_log(".?AVCSEventFlagMan@CS@@", targets_.event_flag_man_vt);
    resolve_and_log(".?AVWorldChrManImp@CS@@", targets_.world_chr_man_vt);
    resolve_and_log(".?AVCSRegulationManagerImp@CS@@", targets_.regulation_manager_vt);
    resolve_and_log(".?AVSoloParamRepositoryImp@CS@@", targets_.solo_param_repo_vt);

    // 3. Register inbound vanilla relay callback (cleared cleanly in shutdown())
    transport_.set_vanilla_relay_callback(
        [this](uint64_t sender_steam_id, std::span<const uint8_t> /*payload*/) {
            (void)sender_steam_id;
            (void)peers_;
            (void)flag_sync_;
        });

    logger_.info("SessionBridge", "Tetherless Milestone 2 bridge initialized");
    return true;
}

void SessionBridge::tick() {
    transport_.sync_lobby_peers();
    (void)transport_.poll_inbound(64);
}

void SessionBridge::shutdown() noexcept {
    if (!initialized_.exchange(false)) {
        return;
    }
    try {
        transport_.set_vanilla_relay_callback({});
        transport_.leave_session();
        g_active_save_ext.store(nullptr, std::memory_order_release);
        hooks_.remove_all();
        logger_.info("SessionBridge", "Removed all hooks cleanly");
    } catch (...) {
    }
}

}  // namespace tetherless::game
