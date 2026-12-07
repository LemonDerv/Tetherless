#include "game/hooks.hpp"

namespace open_coop::game {

core::Result<SafetyHookInline*> HookManager::install_inline(
    std::string_view name,
    void* target,
    void* detour) {
    if (target == nullptr || detour == nullptr) {
        return core::Result<SafetyHookInline*>::err("Hook target or detour is null for: " + std::string(name));
    }

    std::lock_guard<std::mutex> lock(mutex_);
    const std::string key(name);
    if (inline_hooks_.contains(key)) {
        return core::Result<SafetyHookInline*>::err("Duplicate hook name: " + key);
    }

    auto hook = safetyhook::create_inline(target, detour);
    if (!hook) {
        return core::Result<SafetyHookInline*>::err("SafetyHook failed to install: " + key);
    }

    const auto it = inline_hooks_.emplace(key, std::move(hook)).first;
    return core::Result<SafetyHookInline*>::ok(&it->second);
}

SafetyHookInline* HookManager::find_inline(std::string_view name) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = inline_hooks_.find(std::string(name));
    return (it != inline_hooks_.end()) ? &it->second : nullptr;
}

void HookManager::remove_all() {
    std::lock_guard<std::mutex> lock(mutex_);
    inline_hooks_.clear();
}

std::size_t HookManager::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return inline_hooks_.size();
}

}  // namespace open_coop::game
