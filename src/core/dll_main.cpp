#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

#include "core/config.hpp"
#include "core/locale.hpp"
#include "core/logging.hpp"
#include "features/event_flag_sync.hpp"
#include "game/session_bridge.hpp"
#include "net/peer_manager.hpp"
#include "net/steam_api_bridge.hpp"
#include "net/steam_transport.hpp"

namespace {

struct ModRuntime {
    HMODULE self_module{nullptr};
    HMODULE pinned_module{nullptr};  // Extra DLL refcount released via FreeLibraryAndExitThread
    HANDLE worker_thread{nullptr};
    HANDLE stop_event{nullptr};
    tetherless::core::Logger logger{tetherless::core::LogLevel::info};
    tetherless::core::ModConfig config{};
    tetherless::core::LocaleTable locale{};
    tetherless::net::PeerManager peers{};
    tetherless::features::EventFlagSyncEngine flag_sync{};
    tetherless::net::LiveSteamApiBackend steam_backend{logger};
    tetherless::net::SteamSessionTransport transport{steam_backend, peers};
    tetherless::game::SessionBridge bridge{logger, peers, flag_sync, transport};
};

SRWLOCK g_runtime_lock = SRWLOCK_INIT;
ModRuntime* g_runtime = nullptr;

std::filesystem::path get_module_directory(HMODULE module) {
    std::vector<wchar_t> buf(260, L'\0');
    while (buf.size() <= 32768) {
        const DWORD len = GetModuleFileNameW(module, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) {
            break;
        }
        if (len < buf.size() - 1) {
            return std::filesystem::path(buf.data(), buf.data() + len).parent_path();
        }
        buf.resize(buf.size() * 2, L'\0');
    }
    std::error_code ec;
    auto cwd = std::filesystem::current_path(ec);
    return ec ? std::filesystem::path{} : cwd;
}

DWORD WINAPI mod_worker_proc(LPVOID param) {
    auto* rt = static_cast<ModRuntime*>(param);
    if (rt == nullptr) {
        return 0;
    }

    bool safe_to_unload = false;
    try {
        const auto base_dir = get_module_directory(rt->self_module);
        rt->logger.open_file(base_dir / "tetherless.log");
        rt->logger.info("Core", "Tetherless clean-room DLL starting");

        const auto primary_cfg = base_dir / "tetherless_settings.ini";
        const auto fallback_cfg = base_dir / "ersc_settings.ini";
        std::error_code ec;
        const bool has_primary = std::filesystem::exists(primary_cfg, ec) && !ec;
        const auto cfg_path = has_primary ? primary_cfg : fallback_cfg;

        auto cfg = tetherless::core::load_config_file(cfg_path);
        if (cfg) {
            rt->config = std::move(cfg).value();
            rt->logger.info("Config", "Loaded config: " + cfg_path.filename().string());
        } else {
            rt->logger.warning("Config", cfg.error() + " (using safe defaults)");
        }

        const std::string lang = rt->config.mod_language_override.empty()
                                     ? "english"
                                     : rt->config.mod_language_override;
        auto loc = tetherless::core::LocaleTable::load_file(base_dir / "locale" / (lang + ".json"));
        if (loc) {
            rt->locale = std::move(loc).value();
            rt->logger.info("Locale", "Loaded locale table");
        } else {
            rt->logger.warning("Locale", loc.error());
        }

        const HMODULE main_mod = GetModuleHandleW(nullptr);
        if (main_mod != nullptr) {
            const auto base = reinterpret_cast<uintptr_t>(main_mod);
            const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
            if (dos->e_magic == IMAGE_DOS_SIGNATURE &&
                dos->e_lfanew >= static_cast<LONG>(sizeof(IMAGE_DOS_HEADER)) &&
                static_cast<std::size_t>(dos->e_lfanew) + sizeof(IMAGE_NT_HEADERS64) <= 0x1000U) {
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(
                    base + static_cast<uintptr_t>(dos->e_lfanew));
                if (nt->Signature == IMAGE_NT_SIGNATURE &&
                    nt->OptionalHeader.Magic == IMAGE_NT_OPTIONAL_HDR64_MAGIC &&
                    nt->OptionalHeader.SizeOfImage > nt->OptionalHeader.SizeOfHeaders) {
                    const std::span<const uint8_t> image(
                        reinterpret_cast<const uint8_t*>(base),
                        nt->OptionalHeader.SizeOfImage);
                    if (!rt->bridge.initialize(image, base, rt->config)) {
                        rt->logger.error("Core", "SessionBridge initialization failed");
                    }
                }
            }
        }

        while (rt->stop_event != nullptr && WaitForSingleObject(rt->stop_event, 25) == WAIT_TIMEOUT) {
            if (!rt->steam_backend.is_ready()) {
                (void)rt->steam_backend.try_bind();
            } else {
                rt->bridge.tick();
            }
        }

        safe_to_unload = rt->bridge.shutdown();
    } catch (const std::exception&) {
        try {
            rt->logger.error("Core", "Unhandled std::exception in worker thread");
        } catch (...) {
        }
        safe_to_unload = rt->bridge.shutdown();
    } catch (...) {
        try {
            rt->logger.error("Core", "Unhandled unknown exception in worker thread");
        } catch (...) {
        }
        safe_to_unload = rt->bridge.shutdown();
    }

    // Worker owns final ModRuntime teardown (never called under OS loader lock).
    AcquireSRWLockExclusive(&g_runtime_lock);
    if (g_runtime == rt) {
        g_runtime = nullptr;
    }
    ReleaseSRWLockExclusive(&g_runtime_lock);

    const HMODULE pinned = rt->pinned_module;
    if (rt->worker_thread != nullptr) {
        CloseHandle(rt->worker_thread);
        rt->worker_thread = nullptr;
    }
    if (rt->stop_event != nullptr) {
        CloseHandle(rt->stop_event);
        rt->stop_event = nullptr;
    }

    // Only destroy hooks & unmap DLL if all active detours drained cleanly; otherwise
    // intentionally keep ModRuntime and DLL pinned until process exit to prevent UAF.
    if (safe_to_unload) {
        delete rt;
        if (pinned != nullptr) {
            FreeLibraryAndExitThread(pinned, 0);
        }
    }
    return 0;
}

void start_mod_runtime(HMODULE self_module) noexcept {
    AcquireSRWLockExclusive(&g_runtime_lock);
    if (g_runtime != nullptr) {
        ReleaseSRWLockExclusive(&g_runtime_lock);
        return;
    }

    // Pin our own DLL refcount (+1) while worker runs so FreeLibrary cannot unmap code under it.
    HMODULE pinned_mod = nullptr;
    if (GetModuleHandleExW(
            GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
            reinterpret_cast<LPCWSTR>(&start_mod_runtime),
            &pinned_mod) == FALSE) {
        ReleaseSRWLockExclusive(&g_runtime_lock);
        return;
    }

    HANDLE thread_to_resume = nullptr;
    try {
        auto rt = std::make_unique<ModRuntime>();
        rt->self_module = self_module;
        rt->pinned_module = pinned_mod;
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
        if (ResumeThread(thread_to_resume) == static_cast<DWORD>(-1)) {
            AcquireSRWLockExclusive(&g_runtime_lock);
            ModRuntime* failed = g_runtime;
            g_runtime = nullptr;
            ReleaseSRWLockExclusive(&g_runtime_lock);
            if (failed != nullptr) {
                TerminateThread(failed->worker_thread, 1);
                CloseHandle(failed->worker_thread);
                CloseHandle(failed->stop_event);
                delete failed;
            }
        }
    }
}

// Non-blocking shutdown signal safe to call from DllMain or external callers (never acquires
// loader lock or waits on worker_thread; worker cleans up and calls FreeLibraryAndExitThread).
void signal_mod_runtime_stop() noexcept {
    AcquireSRWLockExclusive(&g_runtime_lock);
    if (g_runtime != nullptr) {
        g_runtime->steam_backend.request_stop();
        if (g_runtime->stop_event != nullptr) {
            SetEvent(g_runtime->stop_event);
        }
    }
    ReleaseSRWLockExclusive(&g_runtime_lock);
}

// Polymorphic ModEngine2 extension interface with valid C++ vtable.
class ModEngineExtensionBase {
public:
    virtual ~ModEngineExtensionBase() = default;
    virtual void on_attach() = 0;
    virtual void on_detach() = 0;
    [[nodiscard]] virtual const char* id() const = 0;
};

class TetherlessModEngineExtension final : public ModEngineExtensionBase {
public:
    void on_attach() override {
        HMODULE self = nullptr;
        if (GetModuleHandleExW(
                GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                reinterpret_cast<LPCWSTR>(&start_mod_runtime),
                &self) != FALSE) {
            start_mod_runtime(self);
        }
    }

    void on_detach() override {
        signal_mod_runtime_stop();
    }

    [[nodiscard]] const char* id() const override {
        return "tetherless";
    }
};

TetherlessModEngineExtension g_modengine_ext{};

}  // namespace

// Explicit clean shutdown entry point for callers outside the OS loader lock.
extern "C" __declspec(dllexport) void tetherless_shutdown() {
    signal_mod_runtime_stop();
}

// ModEngine2 external extension entry point.
extern "C" __declspec(dllexport) bool modengine_ext_init(void* /*connector*/, void** extension_out) {
    if (extension_out != nullptr) {
        *extension_out = static_cast<ModEngineExtensionBase*>(&g_modengine_ext);
    }
    g_modengine_ext.on_attach();
    return true;
}

BOOL APIENTRY DllMain(HMODULE module, DWORD reason, LPVOID reserved) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(module);
        start_mod_runtime(module);
    } else if (reason == DLL_PROCESS_DETACH && reserved == nullptr) {
        // Non-blocking signal only; worker thread handles teardown and FreeLibraryAndExitThread.
        signal_mod_runtime_stop();
    }
    return TRUE;
}
