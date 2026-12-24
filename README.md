# civ6-perf-linux-patch

Extensible, modular native + SQL/Lua performance patch suite for **Sid Meier's Civilization VI** (Steam 1.0.12.74, DX11 & DX12) built on top of `Civ6DllLoader` for Linux/Proton.

## Architecture

Instead of shipping a separate static-CRT DLL per feature or bundling `Civ6DllLoader` binaries, this project compiles into **two thin host DLLs** driven by a shared `core/` framework:

- **`Civ6PerfLinux_Global.dll`** (`Plugins/Global/` — EXE domain, DX11 + DX12):
  - `SyncFix`: 24-byte open-addressed `FlatKeyMap` side index for `FGameSyncManager::Register/Unregister`
  - `SaveList`: 64 KiB read-ahead buffer for save-header enumeration
  - `ModQuery`: single shared `Mods.sqlite` read lock per UI burst + fast Workshop path compare
  - `FastIO`: 256 KiB write-behind buffer strictly scoped to `FileOStream` save writes (via `HookMux` shared `Close` hook)
  - `Engine`: `EOS_Platform_Tick` throttler + CPUID `0x1A` hybrid P-core TBB worker pinning
- **`Civ6PerfLinux_GameCore.dll`** (`Plugins/GameCore/` — `GameCore_XP2` domain):
  - `GreatWorks`: skips unused human `CultureAi_GreatWorks::Execute` search
  - `PlotScan`: `FastPlotChangedRequirement` + direct-array `FastGetPurchasedPlots`
  - `BuildingYields`: `FastFindUpdateChange` + `CityStates` variant
- **Optional SQL/Lua layer** (`-DCIV6_PERF_INCLUDE_LUA_SQL=ON`, default `ON`):
  - Temporary load-time SQL indexes, `LoadSaveMenu_Shared.lua` cache, Harmony in Diversity `BinaryCompress` bit-diff fix (MIT, adapted from `bingyang1132/civ6-performance`).

### Adding a New Optimization Module

1. Create `modules/<global|gamecore>/<my_module>/<MyModule>.cpp`.
2. Implement `civ6perf::IPerfModule` (`Name`, `LoadConfig`, `VerifyTargets`, `Install`, `Shutdown`) and register it with `REGISTER_GLOBAL_PERF_MODULE(MyModule)` or `REGISTER_GAMECORE_PERF_MODULE(MyModule)`.
3. Add the `.cpp` path to `GLOBAL_MODULE_SOURCES` or `GAMECORE_MODULE_SOURCES` in `CMakeLists.txt`.
4. Add a `[MyModule]` section to `assets/Civ6PerfLinux.ini`.

No changes to `GlobalHost.cpp`, `GameCoreHost.cpp`, `.modinfo`, or packaging scripts are needed.

## Tests

Native Linux unit tests (core framework, `FlatKeyMap`/`SyncFix` stress tests, `FastIO` write-window tests):

```bash
cmake -S . -B build-host -G Ninja
ninja -C build-host
ctest --test-dir build-host --output-on-failure
```

Target binary verification against installed Civ 6 DX11/DX12/GameCore binaries:

```bash
python3 tools/verify_targets.py --game "/path/to/Sid Meier's Civilization VI"
```
