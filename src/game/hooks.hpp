#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include <safetyhook.hpp>

#include "core/result.hpp"

namespace open_coop::game {

// Thread-safe RAII hook registry backed by SafetyHook.
// Replaces ersc.dll's unsafe raw VirtualProtect 1+4 byte inline patcher (Bug #3).
class HookManager {
public:
    HookManager() = default;
    ~HookManager() { remove_all(); }

    HookManager(const HookManager&) = delete;
    HookManager& operator=(const HookManager&) = delete;
    HookManager(HookManager&&) = delete;
    HookManager& operator=(HookManager&&) = delete;

    [[nodiscard]] core::Result<SafetyHookInline*> install_inline(
        std::string_view name,
        void* target,
        void* detour);

    [[nodiscard]] SafetyHookInline* find_inline(std::string_view name);
    void remove_all();
    [[nodiscard]] std::size_t count() const;

private:
    mutable std::mutex mutex_{};
    std::unordered_map<std::string, SafetyHookInline> inline_hooks_{};
};

}  // namespace open_coop::game
