#include <Windows.h>

#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "core/config.hpp"
#include "core/locale.hpp"
#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "game/session_bridge.hpp"
#include "net/peer_manager.hpp"

namespace {

struct ModRuntime {
    HMODULE self_module{nullptr};
    HANDLE worker_thread{nullptr};
    HANDLE stop_event{nullptr};
    open_coop::core::Logger logger{open_coop::core::LogLevel::info};
    open_coop::core::ModConfig config{};
    open_coop::core::LocaleTable locale{};
    open_coop::net::PeerManager peers{};
    open_coop::features::EventFlagSyncEngine flag_sync{};
    std::unique_ptr<open_coop::game::SessionBridge> bridge{};
};

// Trivially-initialized Win32 lock + raw owning pointer avoid non-trivial static
// constructors/destructors running under the OS loader lock at process exit.
SRWLOCK g_runtime_lock = SRWLOCK_INIT;
ModRuntime* g_runtime = nullptr;

std::filesystem::path get_module_directory(HMODULE module) {
    std::array<wchar_t, MAX_PATH> buf{};
    const DWORD len = GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
    if (len == 0 || len >= buf.size()) {
        return std::filesystem::current_path();
    }
    return std::filesystem::path(buf.data()).parent_path();
}

// Runs outside the Windows OS loader lock: safe for file I/O, JSON parsing, and hooking.
DWORD WINAPI mod_worker_proc(LPVOID param) {
    auto* rt = static_cast<ModRuntime*>(param);
    if (rt == nullptr) {
        return 0;
    }

    const auto base_dir = get_module_directory(rt->self_module);
    rt->logger.open_file(base_dir / "open_coop.log");
    rt->logger.info("Core", "OpenCoop clean-room DLL starting");

    auto cfg = open_coop::core::load_config_file(base_dir / "ersc_settings.ini");
    if (cfg) {
        rt->config = std::move(cfg).value();
        rt->logger.info("Config", "Loaded ersc_settings.ini");
    } else {
        rt->logger.warning("Config", cfg.error() + " (using safe defaults)");
    }

    const std::string lang = rt->config.mod_language_override.empty()
                                 ? "english"
                                 : rt->config.mod_language_override;
    auto loc = open_coop::core::LocaleTable::load_file(base_dir / "locale" / (lang + ".json"));
    if (loc) {
        rt->locale = std::move(loc).value();
        rt->logger.info("Locale", "Loaded locale table");
    } else {
        rt->logger.warning("Locale", loc.error());
    }

    rt->bridge = std::make_unique<open_coop::game::SessionBridge>(
        rt->logger, rt->peers, rt->flag_sync);

    const HMODULE main_mod = GetModuleHandleW(nullptr);
    if (main_mod != nullptr) {
        const auto base = reinterpret_cast<uintptr_t>(main_mod);
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic == IMAGE_DOS_SIGNATURE && dos->e_lfanew > 0 && dos->e_lfanew < 0x10000) {
            const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                base + static_cast<uintptr_t>(dos->e_lfanew));
            if (nt->Signature == IMAGE_NT_SIGNATURE &&
                nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                nt->OptionalHeader.SizeOfImage > 0) {
                const std::span<const uint8_t> image(
                    reinterpret_cast<const uint8_t*>(base),
                    nt->OptionalHeader.SizeOfImage);
                if (!rt->bridge->initialize(image, base)) {
                    rt->logger.error("Core", "SessionBridge initialization failed");
                }
            }
        }
    }

    if (rt->stop_event != nullptr) {
        WaitForSingleObject(rt->stop_event, INFINITE);
    }

    if (rt->bridge) {
        rt->bridge->shutdown();
    }
    return 0;
}

void start_mod_runtime(HMODULE self_module) noexcept {
    AcquireSRWLockExclusive(&g_runtime_lock);
    if (g_runtime != nullptr) {
        ReleaseSRWLockExclusive(&g_runtime_lock);
        return;
    }

    HANDLE thread_to_resume = nullptr;
    try {
        auto rt = std::make_unique<ModRuntime>();
        rt->self_module = self_module;
        rt->stop_event = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (rt->stop_event == nullptr) {
            ReleaseSRWLockExclusive(&g_runtime_lock);
            return;
        }
        rt->worker_thread = CreateThread(
            nullptr, 0, &mod_worker_proc, rt.get(), CREATE_SUSPENDED, nullptr);
        if (rt->worker_thread == nullptr) {
            CloseHandle(rt->stop_event);
            ReleaseSRWLockExclusive(&g_runtime_lock);
            return;
        }
        thread_to_resume = rt->worker_thread;
        g_runtime = rt.release();
    } catch (...) {
        g_runtime = nullptr;
    }
    ReleaseSRWLockExclusive(&g_runtime_lock);

    if (thread_to_resume != nullptr) {
        ResumeThread(thread_to_resume);
    }
}

void stop_mod_runtime(bool process_terminating) noexcept {
    // On process termination (reserved != nullptr), Windows has already terminated other
    // threads (possibly holding heap/mutex locks). Never wait or run C++ destructors here.
    if (process_terminating) {
        return;
    }

    AcquireSRWLockExclusive(&g_runtime_lock);
    ModRuntime* rt = g_runtime;
    g_runtime = nullptr;
    ReleaseSRWLockExclusive(&g_runtime_lock);

    if (rt == nullptr) {
        return;
    }
    if (rt->stop_event != nullptr) {
        SetEvent(rt->stop_event);
    }

    bool exited = false;
    if (rt->worker_thread != nullptr) {
        exited = (WaitForSingleObject(rt->worker_thread, 2000) == WAIT_OBJECT_0);
        CloseHandle(rt->worker_thread);
        rt->worker_thread = nullptr;
    }
    if (rt->stop_event != nullptr) {
        CloseHandle(rt->stop_event);
        rt->stop_event = nullptr;
    }
    // Only destroy runtime if worker cleanly exited; otherwise intentionally leak to avoid UAF.
    if (exited) {
        delete rt;
    }
}

struct ModEngineExtensionPlaceholder {
    uint64_t reserved{0};
};

ModEngineExtensionPlaceholder g_modengine_ext{};

}  // namespace

// ModEngine2 external extension entry point (matches ersc.dll export)
extern "C" __declspec(dllexport) bool modengine_ext_init(void* /*connector*/, void** extension_out) {
    if (extension_out != nullptr) {
        *extension_out = &g_modengine_ext;
    }
    HMODULE self = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&modengine_ext_init),
            &self) == FALSE) {
        return false;
    }
    start_mod_runtime(self);
    return true;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        start_mod_runtime(module);
    } else if (reason == DLL_PROCESS_DETACH) {
        stop_mod_runtime(reserved != nullptr);
    }
    return TRUE;
}
