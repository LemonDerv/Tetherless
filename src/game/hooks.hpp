#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <safetyhook.hpp>

#include "core/result.hpp"

namespace tetherless::game {

// Thread-safe RAII hook registry backed by SafetyHook (inline + mid-function hooks).
// Never holds internal mutex across SafetyHook creation/destruction (prevents AB-BA deadlock)
// and returns shared_ptr handles to eliminate raw-pointer UAF on concurrent remove_all().
class HookManager {
public:
    HookManager() = default;
    ~HookManager() { remove_all(); }

    HookManager(const HookManager&) = delete;
    HookManager& operator=(const HookManager&) = delete;
    HookManager(HookManager&&) = delete;
    HookManager& operator=(HookManager&&) = delete;

    [[nodiscard]] core::Result<std::shared_ptr<SafetyHookInline>> install_inline(
        std::string_view name,
        void* target,
        void* detour,
        safetyhook::InlineHook::Flags flags = safetyhook::InlineHook::Default);

    [[nodiscard]] core::Result<std::shared_ptr<SafetyHookMid>> install_mid(
        std::string_view name,
        void* target,
        safetyhook::MidHookFn detour);

    [[nodiscard]] std::shared_ptr<SafetyHookInline> find_inline(std::string_view name) const;
    [[nodiscard]] std::shared_ptr<SafetyHookMid> find_mid(std::string_view name) const;
    void disable_all();
    void remove_all();
    [[nodiscard]] std::size_t count() const;

private:
    mutable std::mutex mutex_{};
    std::unordered_map<std::string, std::shared_ptr<SafetyHookInline>> inline_hooks_{};
    std::unordered_map<std::string, std::shared_ptr<SafetyHookMid>> mid_hooks_{};
};

}  // namespace tetherless::game
