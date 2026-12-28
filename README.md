# civ6-perf-linux-patch

Extensible, modular native + SQL/Lua performance patch suite for **Sid Meier's Civilization VI** (Steam 1.0.12.74, DX11 & DX12) built on top of `Civ6DllLoader` for Linux/Proton.

## Architecture

Instead of shipping a separate static-CRT DLL per feature or bundling `Civ6DllLoader` binaries, this project compiles into **two thin host DLLs** driven by a shared `core/` framework:

- **`Civ6PerfLinux_Global.dll`** (`Plugins/Global/` — EXE + `DatabaseDLL` domain, DX11 + DX12):
  - `SyncFix`: 24-byte open-addressed `FlatKeyMap` side index for `FGameSyncManager::Register/Unregister`
  - `SaveList`: 64 KiB read-ahead buffer for save-header enumeration + scoped 128 KiB LRU read-ahead (`ReadAheadPool`) for `Serialization::FileIStream::Read` full `.Civ6Save` unserialization (invalidated on `Close` via `HookMux`)
  - `ModQuery`: single shared `Mods.sqlite` read lock per UI burst + fast Workshop path compare
  - `FastIO`: 256 KiB write-behind buffer strictly scoped to `FileOStream` save writes (via `HookMux` shared `Close` hook)
  - `Engine`: `EOS_Platform_Tick` throttler + CPUID `0x1A` hybrid P-core TBB worker pinning
  - `SqliteFast`: SQLite 3.13 PRAGMA tuner on `DatabaseDLL_FinalRelease.dll` (32 MiB page cache, 32 MiB read-only non-Localization `mmap_size`, RAM `temp_store`, `synchronous=OFF` + `journal_mode=MEMORY` on ephemeral `Debug*.sqlite` cache dumps, `synchronous=NORMAL` on writable persistent DBs)
  - `LoadFast`: active-language `<LocalizedText>` XML filter (skips non-active language rows during `CONFIGURE_CONTENT`, keeping active display language + `en_US` fallback — 91% fewer translation rows & 90.8% smaller XML payload across all 122 DLC translation files)
  - `FtsFast`: deferred SQLite transaction batching for `FullTextSearch::AddData` (eliminates autocommit-per-row FTS5 segment commits during `GameViewState::LoadUI` and in-game Map Search)
  - `StringInternFast`: 64-way sharded open-addressed flat cache for `String::Global::Intern` (eliminates global exclusive spinlock + red-black tree contention across parallel BLP, ArtDef consumer, UI, and `StartupGame` worker threads)
  - `SaveFast`: 64 KiB write-coalescing + 64-bit/SSE2 RFC 1950/1951 `FastDeflate` compressor (`CompressionLevel=1`) on `ZlibOStream` and zero-over-read 64 KiB decompressed read-ahead on `ZlibIStream` (cuts the autosave hitch and accelerates save-load `UNSERIALIZE` while remaining 100% vanilla `.Civ6Save` format compatible)
  - `RenderPoolFast`: pre-allocates DX12 transient GPU upload pool chunks (`6 × 2 MiB` triple-buffered) and pre-sizes DX11/DX12 `CommandStream` `UpdateSubresource` staging buffers & invocation arrays (eliminates mid-frame pool reallocation cascades, spinlock GPU upload heap stalls, and synchronous `Renderer.log` writes)
- **`Civ6PerfLinux_GameCore.dll`** (`Plugins/GameCore/` — `GameCore_XP2` domain):
  - `GreatWorks`: skips unused human `CultureAi_GreatWorks::Execute` search + zero-alloc exact DP replacing the heap-heavy AI GreatWorks bounded knapsack
  - `PlotScan`: `FastPlotChangedRequirement` + `O(city_plots)` inverted-index `GetPurchasedPlots` (`CityPlotIndex` with lazy dirty-plot reconciliation across all 24 callers, replacing `O(W × H)` full-map scans)
  - `BuildingYields`: `FastFindUpdateChange` + `CityStates` variant
  - `EffectsFast`: devirtualized `RequirementSets::TestAll/TestAny::Test` (inlines `SimpleRequirement::GetState()` across all 330 subclasses) + `O(M+N)` two-pointer merge with zero-allocation existing-subject reuse in `DynamicModifier::UpdateTrackedSubjects`
  - `PathfinderFast`: `O(dirty)` node-flag reset, `O(log N)` L1-cache-friendly `ChunkedOpenSet` (100% bit-identical tie-breaking), per-search flat ZOC memoization (`IsSlowedByZOC`), and `O(1)` hex-adjacency `CrossingPortal` fast path
  - `DefFindFast`: lock-free `O(1)` flat hash table on `DefinitionCollectionWithTypeIndex::Find` slow-path (0% overhead on index fast path)
  - `ImprovementTableFast`: pre-indexed `O(1)` lookup tables for `Improvement_ValidTerrains` and `Improvement_ValidFeatures`
  - `RulesTableFast`: pre-indexed `GetAmenitiesFromEntertainment`, `O(1)` `ExcludedAdjacencies` set in `IsBonusValid`, hoisted `UnitCombatAnalyzer::GetNext`, and 1-pass unit histogram in `CalculateUnitMaintenance`
  - `CityEvalCache`: lock-free per-job memoization scoped to `AI::CityEvaluationJob::Execute` & `RegionEvaluator` across 15 pure queries (compact 12 B L2-resident `GetAdjacencyYield`, `YieldBonus`, `GetDistrictProductionCost`, `GetHousing`, `CanHaveDistrict`, `PlayerCanBuildImprovement`, `ScoreItem`, `ScoreImprovementYield`, `ScoreWonder`, `City/Plot::GetYield`, `HasDistrict`, `NumDistricts`, plus city-center Loyalty & SettleScan fast paths)
  - `SyncTrackedFast`: lock-free `O(1)` dirty-field cache for `SyncObject TrackedField::Edit/Set` (6,198 GameCore sites), eliminating redundant MSVC RB-tree traversals during `BehaviorTree` & AI turn mutations
  - `TradePathFast`: direct-indexed flat edge arrays and per-batch/per-search memoization for `Trade::Pathfinder` callbacks (`CanEnter`, `GetCost`, `ComputeMovesLeft`, `GetTunnelCount`)
  - `CoreLookupFast`: `O(1)` `CoastalLowlandDataModel::IsFlooded` live-byte index, `O(1)` `Game::Techs::GetTechNode` index, fast-false `Player::Techs::HasTech` short-circuit, and lock-free seqlock per-turn cache for immutable `Configuration::Player` IDs (`IsMajor`/`Civ`/`Leader`)
  - `WorldCongressFix`: null/empty-vector crash guards for Gathering Storm World Congress resolution processing (`SetPlayerChoiceToDefault`, `CalculateWinningPlayer`, `ApplyResolution`)
  - `Profiler`: lightweight per-turn & session Top-N hotspot profiler across 44 verified `GameCore_XP2` targets (`turn`, `ai`, `aijob`, `effects`, `path`, `lua`); defaults to `Enable=1` when `CIV6_PERF_DEV_BUILD=ON` (dev default) and `Enable=0` when `CIV6_PERF_DEV_BUILD=OFF` (release builds)
- **FrontEnd Optimization Menu UI** (`assets/ui/FrontEnd/FrontEndUI_Civ6PerfConfig.{xml,lua}`):
  - Main-menu configuration panel backed by `Civ6PerfConfig` Lua globals in `GlobalHost.cpp` with comment-preserving atomic INI saves and persistent restart reminder.
- **Optional SQL/Lua layer** (`-DCIV6_PERF_INCLUDE_LUA_SQL=ON`, default `ON`):
  - Temporary load-time SQL indexes, `LoadSaveMenu_Shared.lua` cache, Harmony in Diversity `BinaryCompress` bit-diff fix (MIT, adapted from `bingyang1132/civ6-performance`).

### Adding a New Optimization Module

1. Create `modules/<global|gamecore>/<my_module>/<MyModule>.cpp`.
2. Implement `civ6perf::IPerfModule` (`Name`, `LoadConfig`, `VerifyTargets`, `Install`, `Shutdown`) and register it with `REGISTER_GLOBAL_PERF_MODULE(MyModule)` or `REGISTER_GAMECORE_PERF_MODULE(MyModule)`.
3. Add the `.cpp` path to `GLOBAL_MODULE_SOURCES` or `GAMECORE_MODULE_SOURCES` in `CMakeLists.txt`.
4. Add a `[MyModule]` section to `assets/Civ6PerfLinux.ini`.

No changes to `GlobalHost.cpp`, `GameCoreHost.cpp`, `.modinfo`, or packaging scripts are needed.

## Tests

Native Linux unit & differential fuzz tests (23 `ctest` suites covering core framework & persistent `Logger`, `FlatKeyMap`/`SyncFix`, `FastIO` write-window, `SaveList` `ReadAheadPool`, `SqliteFast` policy, `LoadFast` XML filter, `FtsFast` transaction batching, `StringInternFast` 8-thread stress test, `SaveFast` `FastDeflate` + `Z_SYNC_FLUSH` zero-over-read roundtrip & 8-thread stress test, `RenderPoolFast` pre-growth & pointer-relocation tests, `Profiler` aggregator, `EffectsFast` 10,000-scenario parity + complexity benchmarks, `PathfinderFast` 60,000-op open-set + 1,500-search hex A* parity & Huge-map benchmarks, `CityPlotIndex` 4,000-op mutation/query parity & Huge-map benchmarks, `CityEvalCache` compact 12 B `adjYield` + 15-cache parity/eviction/multi-thread tests, `SyncTrackedFast` O(1) cache & invalidation parity tests, `TradePathFast` flat edge & per-batch memoization tests, `DefFindFast`, `ImprovementTableFast`, `RulesTableFast`, `GreatWorks` DP knapsack, `CoreLookupFast` coastal flood/tech-node/seqlock tests, and `WorldCongressFix` crash-guard tests):

```bash
cmake -S . -B build-host -G Ninja
ninja -C build-host
ctest --test-dir build-host --output-on-failure
```

Target binary verification against installed Civ 6 DX11/DX12/GameCore binaries:

```bash
python3 tools/verify_targets.py --game "/path/to/Sid Meier's Civilization VI"
```

## License & Attribution

- [MIT License](LICENSE)
- Portions derived from [bingyang1132/civ6-performance](https://github.com/bingyang1132/civ6-performance) (MIT): SQL/Lua optimizations (`assets/lua_sql/`) and foundational native code and verified binary targets adapted for `SyncFix`, `SaveList`, `ModQuery`, `PlotScan`, `GreatWorks`, and `BuildingYields`.
- Built for [Civ6DllLoader](https://github.com/sociometry/Civ6DllLoader) by sociometry.
