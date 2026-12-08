#include "game/hooks.hpp"

namespace tetherless::game {

core::Result<std::shared_ptr<SafetyHookInline>> HookManager::install_inline(
    std::string_view name,
    void* target,
    void* detour,
    safetyhook::InlineHook::Flags flags) {
    if (target == nullptr || detour == nullptr) {
        return core::Result<std::shared_ptr<SafetyHookInline>>::err(
            "Hook target or detour is null for: " + std::string(name));
    }

    const std::string key(name);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (inline_hooks_.contains(key)) {
            return core::Result<std::shared_ptr<SafetyHookInline>>::err("Duplicate inline hook name: " + key);
        }
    }

    // Create hook outside mutex_ to avoid AB-BA lock inversion with SafetyHook's internal mutex/trap_threads().
    auto created = safetyhook::create_inline(target, detour, flags);
    if (!created) {
        return core::Result<std::shared_ptr<SafetyHookInline>>::err("SafetyHookInline failed to install: " + key);
    }
    auto handle = std::make_shared<SafetyHookInline>(std::move(created));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto [it, inserted] = inline_hooks_.emplace(key, handle);
        if (inserted) {
            return core::Result<std::shared_ptr<SafetyHookInline>>::ok(it->second);
        }
    }
    // Destroy rejected duplicate outside mutex_ to prevent AB-BA lock inversion with trap_threads().
    handle.reset();
    return core::Result<std::shared_ptr<SafetyHookInline>>::err("Duplicate inline hook name: " + key);
}

core::Result<std::shared_ptr<SafetyHookMid>> HookManager::install_mid(
    std::string_view name,
    void* target,
    safetyhook::MidHookFn detour) {
    if (target == nullptr || detour == nullptr) {
        return core::Result<std::shared_ptr<SafetyHookMid>>::err(
            "Mid-hook target or detour is null for: " + std::string(name));
    }

    const std::string key(name);
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (mid_hooks_.contains(key)) {
            return core::Result<std::shared_ptr<SafetyHookMid>>::err("Duplicate mid-hook name: " + key);
        }
    }

    auto created = safetyhook::create_mid(target, detour);
    if (!created) {
        return core::Result<std::shared_ptr<SafetyHookMid>>::err("SafetyHookMid failed to install: " + key);
    }
    auto handle = std::make_shared<SafetyHookMid>(std::move(created));

    {
        std::lock_guard<std::mutex> lock(mutex_);
        auto [it, inserted] = mid_hooks_.emplace(key, handle);
        if (inserted) {
            return core::Result<std::shared_ptr<SafetyHookMid>>::ok(it->second);
        }
    }
    // Destroy rejected duplicate outside mutex_ to prevent AB-BA lock inversion with trap_threads().
    handle.reset();
    return core::Result<std::shared_ptr<SafetyHookMid>>::err("Duplicate mid-hook name: " + key);
}

std::shared_ptr<SafetyHookInline> HookManager::find_inline(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = inline_hooks_.find(std::string(name));
    return (it != inline_hooks_.end()) ? it->second : nullptr;
}

std::shared_ptr<SafetyHookMid> HookManager::find_mid(std::string_view name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = mid_hooks_.find(std::string(name));
    return (it != mid_hooks_.end()) ? it->second : nullptr;
}

void HookManager::disable_all() {
    std::vector<std::shared_ptr<SafetyHookMid>> mids;
    std::vector<std::shared_ptr<SafetyHookInline>> inlines;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        mids.reserve(mid_hooks_.size());
        for (const auto& [_, h] : mid_hooks_) {
            if (h) {
                mids.push_back(h);
            }
        }
        inlines.reserve(inline_hooks_.size());
        for (const auto& [_, h] : inline_hooks_) {
            if (h) {
                inlines.push_back(h);
            }
        }
    }
    // Disable hooks outside mutex_ while preserving trampoline/stub memory for in-flight detours.
    for (const auto& h : mids) {
        (void)h->disable();
    }
    for (const auto& h : inlines) {
        (void)h->disable();
    }
}

void HookManager::remove_all() {
    std::unordered_map<std::string, std::shared_ptr<SafetyHookMid>> old_mid;
    std::unordered_map<std::string, std::shared_ptr<SafetyHookInline>> old_inline;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        old_mid.swap(mid_hooks_);
        old_inline.swap(inline_hooks_);
    }
    // Hooks unpatch and destroy here without holding HookManager::mutex_.
    old_mid.clear();
    old_inline.clear();
}

std::size_t HookManager::count() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return inline_hooks_.size() + mid_hooks_.size();
}

}  // namespace tetherless::game
