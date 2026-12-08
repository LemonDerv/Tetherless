#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include <TlHelp32.h>

#include <filesystem>
#include <string>
#include <system_error>
#include <vector>

static_assert(sizeof(void*) == 8, "tetherless_launcher requires a 64-bit Windows build");

namespace {

constexpr wchar_t elden_ring_steam_app_id[] = L"1245620";

class ScopedHandle {
public:
    explicit ScopedHandle(HANDLE h = nullptr) noexcept : handle_(h) {}
    ~ScopedHandle() noexcept { reset(); }

    ScopedHandle(const ScopedHandle&) = delete;
    ScopedHandle& operator=(const ScopedHandle&) = delete;

    void reset(HANDLE h = nullptr) noexcept {
        if (handle_ == h) {
            return;
        }
        if (handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE) {
            CloseHandle(handle_);
        }
        handle_ = h;
    }

    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] explicit operator bool() const noexcept {
        return handle_ != nullptr && handle_ != INVALID_HANDLE_VALUE;
    }

private:
    HANDLE handle_{nullptr};
};

class ScopedRemoteMemory {
public:
    ScopedRemoteMemory(HANDLE process, std::size_t bytes) noexcept
        : process_(process),
          address_(VirtualAllocEx(process, nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE)) {}

    ~ScopedRemoteMemory() noexcept {
        if (address_ != nullptr && process_ != nullptr) {
            VirtualFreeEx(process_, address_, 0, MEM_RELEASE);
        }
    }

    ScopedRemoteMemory(const ScopedRemoteMemory&) = delete;
    ScopedRemoteMemory& operator=(const ScopedRemoteMemory&) = delete;

    // Detaches ownership without calling VirtualFreeEx (used when a remote thread timed out
    // and the target process is about to be terminated, avoiding freeing live remote memory).
    void release() noexcept {
        address_ = nullptr;
        process_ = nullptr;
    }

    [[nodiscard]] void* get() const noexcept { return address_; }

private:
    HANDLE process_{nullptr};
    void* address_{nullptr};
};

struct InjectionResult {
    bool ok{false};
    DWORD win32_error{0};
    std::wstring reason{};
};

void show_error(const std::wstring& message) {
    MessageBoxW(nullptr, message.c_str(), L"Tetherless Launcher", MB_OK | MB_ICONERROR);
}

std::filesystem::path executable_dir() {
    std::vector<wchar_t> buf(260, L'\0');
    while (buf.size() <= 32768) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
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

std::filesystem::path find_first_existing(std::initializer_list<std::filesystem::path> candidates) {
    for (const auto& p : candidates) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec) && !ec) {
            auto canon = std::filesystem::weakly_canonical(p, ec);
            return ec ? p : canon;
        }
    }
    return {};
}

bool is_target_process_x64(HANDLE process) noexcept {
    BOOL is_wow64 = FALSE;
    if (IsWow64Process(process, &is_wow64) == FALSE) {
        return false;
    }
    return is_wow64 == FALSE;
}

bool is_module_loaded_in_process(DWORD pid, const std::filesystem::path& expected_dll_path) {
    const std::wstring expected_name = expected_dll_path.filename().wstring();
    const std::wstring expected_full = expected_dll_path.wstring();

    for (int attempt = 0; attempt < 5; ++attempt) {
        ScopedHandle snap(CreateToolhelp32Snapshot(TH32CS_SNAPMODULE, pid));
        if (!snap) {
            if (GetLastError() == ERROR_BAD_LENGTH) {
                Sleep(10);
                continue;
            }
            return false;
        }
        MODULEENTRY32W me{};
        me.dwSize = sizeof(me);
        if (Module32FirstW(snap.get(), &me) == FALSE) {
            return false;
        }
        do {
            if (_wcsicmp(me.szExePath, expected_full.c_str()) == 0 ||
                _wcsicmp(me.szModule, expected_name.c_str()) == 0) {
                return true;
            }
        } while (Module32NextW(snap.get(), &me) != FALSE);
        return false;
    }
    return false;
}

InjectionResult inject_dll(HANDLE process, DWORD pid, const std::filesystem::path& dll_path) {
    if (!is_target_process_x64(process)) {
        return {false, ERROR_BAD_EXE_FORMAT, L"Target eldenring.exe is not a 64-bit process"};
    }

    const std::wstring path_w = dll_path.wstring();
    const std::size_t byte_len = (path_w.size() + 1) * sizeof(wchar_t);

    ScopedRemoteMemory remote_buf(process, byte_len);
    if (remote_buf.get() == nullptr) {
        return {false, GetLastError(), L"VirtualAllocEx failed"};
    }

    SIZE_T written{0};
    if (WriteProcessMemory(process, remote_buf.get(), path_w.c_str(), byte_len, &written) == FALSE ||
        written != byte_len) {
        return {false, GetLastError(), L"WriteProcessMemory failed"};
    }

    const HMODULE kernel32 = GetModuleHandleW(L"kernel32.dll");
    if (kernel32 == nullptr) {
        return {false, GetLastError(), L"GetModuleHandleW(kernel32.dll) failed"};
    }
    const auto load_lib = reinterpret_cast<LPTHREAD_START_ROUTINE>(
        GetProcAddress(kernel32, "LoadLibraryW"));
    if (load_lib == nullptr) {
        return {false, GetLastError(), L"GetProcAddress(LoadLibraryW) failed"};
    }

    ScopedHandle remote_thread(CreateRemoteThread(
        process, nullptr, 0, load_lib, remote_buf.get(), 0, nullptr));
    if (!remote_thread) {
        return {false, GetLastError(), L"CreateRemoteThread failed"};
    }

    const DWORD wait_rc = WaitForSingleObject(remote_thread.get(), 10000);
    if (wait_rc != WAIT_OBJECT_0) {
        const DWORD err = (wait_rc == WAIT_TIMEOUT) ? ERROR_TIMEOUT : GetLastError();
        // Do not VirtualFreeEx while the remote LoadLibraryW thread may still be running.
        remote_buf.release();
        return {false, err, L"Timed out waiting for LoadLibraryW thread"};
    }

    DWORD remote_module_low{0};
    if (GetExitCodeThread(remote_thread.get(), &remote_module_low) == FALSE) {
        return {false, GetLastError(), L"GetExitCodeThread failed"};
    }
    if (remote_module_low != 0) {
        return {true, 0, L""};
    }
    if (is_module_loaded_in_process(pid, dll_path)) {
        return {true, 0, L""};
    }
    return {false, ERROR_MOD_NOT_FOUND, L"Remote LoadLibraryW returned null (check VC++ Redistributable / DLL path)"};
}

}  // namespace

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR cmd_args, int) {
    const auto base = executable_dir();

    const auto game_exe = find_first_existing({
        base / L"eldenring.exe",
        base.parent_path() / L"eldenring.exe",
    });
    if (game_exe.empty()) {
        show_error(L"Could not find eldenring.exe next to tetherless_launcher.exe.\n"
                   L"Place tetherless_launcher.exe in your ELDEN RING\\Game folder.");
        return 1;
    }

    const auto mod_dll = find_first_existing({
        base / L"Tetherless" / L"tetherless.dll",
        base / L"tetherless.dll",
    });
    if (mod_dll.empty()) {
        show_error(L"Could not find tetherless.dll in .\\Tetherless\\ or next to the launcher.");
        return 1;
    }

    if (SetEnvironmentVariableW(L"SteamAppId", elden_ring_steam_app_id) == FALSE) {
        const DWORD err = GetLastError();
        show_error(L"Failed to set SteamAppId environment variable (Win32 error " +
                   std::to_wstring(err) + L").");
        return 1;
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};

    std::wstring cmd_line = L"\"" + game_exe.wstring() + L"\"";
    if (cmd_args != nullptr && cmd_args[0] != L'\0') {
        cmd_line += L" ";
        cmd_line += cmd_args;
    }
    const std::wstring work_dir = game_exe.parent_path().wstring();

    if (CreateProcessW(
            game_exe.c_str(),
            cmd_line.data(),
            nullptr,
            nullptr,
            FALSE,
            CREATE_SUSPENDED,
            nullptr,
            work_dir.c_str(),
            &si,
            &pi) == FALSE) {
        const DWORD err = GetLastError();
        show_error(L"Failed to launch eldenring.exe (Win32 error " +
                   std::to_wstring(err) + L").");
        return 1;
    }

    ScopedHandle proc_handle(pi.hProcess);
    ScopedHandle thread_handle(pi.hThread);

    const auto inj = inject_dll(proc_handle.get(), pi.dwProcessId, mod_dll);
    if (!inj.ok) {
        TerminateProcess(proc_handle.get(), 1);
        show_error(L"Failed to inject tetherless.dll: " + inj.reason +
                   L" (Win32 error " + std::to_wstring(inj.win32_error) + L").");
        return 1;
    }

    if (ResumeThread(thread_handle.get()) == static_cast<DWORD>(-1)) {
        const DWORD err = GetLastError();
        TerminateProcess(proc_handle.get(), 1);
        show_error(L"Failed to resume eldenring.exe after injecting tetherless.dll (Win32 error " +
                   std::to_wstring(err) + L").");
        return 1;
    }

    return 0;
}
