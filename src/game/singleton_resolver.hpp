#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "core/result.hpp"
#include "game/rtti_resolver.hpp"

namespace tetherless::game {

enum class CaptureRegister : uint8_t {
    rax = 0,
    rcx = 1,
    rdx = 2,
    rbx = 3,
    rsi = 6,
    rdi = 7,
    r8 = 8,
    r9 = 9,
    r10 = 10,
    r11 = 11,
    r14 = 14,
    r15 = 15,
};

enum class SingletonId : uint8_t {
    steam_socket_manager = 0,
    session_manager = 1,
    event_flag_man = 2,
    world_chr_man = 3,
    regulation_manager = 4,
    solo_param_repo = 5,
    count = 6,
};

struct ConstructorCaptureSite {
    std::string rtti_name{};
    uintptr_t hook_va{0};
    uint32_t hook_rva{0};
    uintptr_t vtable_va{0};
    CaptureRegister this_register{CaptureRegister::rcx};
    bool is_post_construction{false};  // True when hooking constructor epilogue (RAX == completed `this`)
};

[[nodiscard]] constexpr const char* register_name(CaptureRegister reg) noexcept {
    switch (reg) {
        case CaptureRegister::rax: return "rax";
        case CaptureRegister::rcx: return "rcx";
        case CaptureRegister::rdx: return "rdx";
        case CaptureRegister::rbx: return "rbx";
        case CaptureRegister::rsi: return "rsi";
        case CaptureRegister::rdi: return "rdi";
        case CaptureRegister::r8: return "r8";
        case CaptureRegister::r9: return "r9";
        case CaptureRegister::r10: return "r10";
        case CaptureRegister::r11: return "r11";
        case CaptureRegister::r14: return "r14";
        case CaptureRegister::r15: return "r15";
    }
    return "unknown";
}

[[nodiscard]] constexpr const char* singleton_name(SingletonId id) noexcept {
    switch (id) {
        case SingletonId::steam_socket_manager: return "MTInternalThreadSteamSocketManager";
        case SingletonId::session_manager: return "CSSessionManagerImp";
        case SingletonId::event_flag_man: return "CSFD4VirtualMemoryFlag";
        case SingletonId::world_chr_man: return "WorldChrManImp";
        case SingletonId::regulation_manager: return "CSRegulationManagerImp";
        case SingletonId::solo_param_repo: return "SoloParamRepositoryImp";
        case SingletonId::count: return "Invalid";
    }
    return "Unknown";
}

// Finds constructor capture sites for `vtable` in `.text`.
// When `.pdata` is present (e.g. live eldenring.exe), disambiguates MSVC x64 constructors
// from destructors (rejecting tail-jumping and void-returning dtors) and targets the
// constructor's post-initialization epilogue where RAX holds the fully constructed `this`.
[[nodiscard]] std::vector<ConstructorCaptureSite> find_all_constructor_capture_sites(
    const PeImageView& pe,
    const ResolvedVTable& vtable);

// Returns the primary constructor capture site for `vtable`, or an error if none found.
[[nodiscard]] core::Result<ConstructorCaptureSite> find_constructor_capture_site(
    const PeImageView& pe,
    const ResolvedVTable& vtable);

// Lock-free registry storing runtime `this` pointers captured by constructor mid-hooks.
class SingletonRegistry {
public:
    static constexpr std::size_t slot_count = static_cast<std::size_t>(SingletonId::count);

    SingletonRegistry() noexcept = default;

    void publish(SingletonId id, uintptr_t address) noexcept;
    [[nodiscard]] uintptr_t get(SingletonId id) const noexcept;
    void clear_all() noexcept;
    [[nodiscard]] std::size_t captured_count() const noexcept;

private:
    std::array<std::atomic<uintptr_t>, slot_count> slots_{};
};

}  // namespace tetherless::game
