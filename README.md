# Tetherless — Clean-Room Elden Ring Co-op Replacement DLL

An independent, open-source C++20 clean-room replacement for Elden Ring co-op (`tetherless.dll`), designed from behavioral analysis to eliminate the crashes, world/quest desyncs, and unsafe patching defects of closed-source alternatives.

## Key Engineering Fixes
* **Crash-safe peer iteration:** `net::PeerManager` uses thread-safe immutable peer snapshots instead of indexing a live vector with a cached player count.
* **Reliable chunked world/flag sync:** `net::SnapshotReassembler` + `features::EventFlagSyncEngine` split large `CSEventFlagMan` snapshots into 16 KiB chunks with out-of-order reassembly, per-peer ACK tracking, and bounded retries.
* **Safe hooking:** `game::HookManager` wraps [SafetyHook](https://github.com/cursey/safetyhook) (`SafetyHookInline` + `SafetyHookMid`) for atomic, thread-safe, `FlushInstructionCache`-backed hooking.
* **Patch-resilient runtime discovery:** `game::resolve_rtti_vtable` resolves FromSoftware's `CS::` and `DLNW3D::` vtables directly via MSVC x64 RTTI (`TypeDescriptor` -> `RTTICompleteObjectLocator` -> vtable).
* **Self-verifying `.tl2` / `.co2` save isolation:** `features::locate_sl2_append_site` verifies the RIP-relative `L".sl2\0"` reference before installing a `SafetyHookMid` extension redirect (supports 1..120 character alphanumeric extensions, protecting vanilla `.sl2` saves).
* **Clean timers & zero abort-on-null crashes:** `core::PeriodicTimer` uses monotonic `std::chrono::steady_clock` + `std::mt19937_64`; structured `core::Result<T>` errors + RAII logging replace fatal aborts.
* **Steamworks dynamic bridge:** `net::SteamSessionTransport` + `net::LiveSteamApiBackend` bind dynamically to Elden Ring's already-loaded `steam_api64.dll` with non-plaintext password-hashed lobby discovery and bounded per-frame P2P polling.

## Build & Test (Windows x64 — MSVC + CMake + Ninja)

```cmd
:: Debug build + full GoogleTest / CTest suite
build.cmd debug

:: Release (RelWithDebInfo) build
build.cmd release
```

## Configuration
Place `tetherless_settings.ini` (or an existing `ersc_settings.ini` — supported as fallback) and `locale/english.json` next to `tetherless.dll`.

## Milestones
* **Milestone 1 (Done):** Core library, INI/JSON loaders, chunked ACK'd wire protocol (`TL` magic), thread-safe `PeerManager`, `EventFlagSyncEngine`, AOB scanner, SafetyHook wrapper, loader-lock-safe `DllMain` + `modengine_ext_init`.
* **Milestone 2 (Done):** Rebrand to **Tetherless**, dynamic PE64/RTTI vtable resolver (verified live against `eldenring.exe` v2.7.2.0), self-verifying `.sl2` -> `.tl2`/`.co2` save isolation (`SafetyHookMid`), `SteamSessionTransport` + live `steam_api64.dll` bridge.
* **Milestone 3 (Next):** Async SteamAPICall lobby callback pump, live `SteamSocketManager::Send`/`Recv` packet hooks + `CSSessionManager` join trigger, and live `CSEventFlagMan` chunked sync hooks.
* **Milestone 4:** Fog-wall/Torrent/boundary removal, grace/warp sync, scaling, Rot Essence & spectate, and custom friend QOL features.
