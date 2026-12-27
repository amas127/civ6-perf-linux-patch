-- ===========================================================================
-- FrontEndUI_Civ6PerfConfig.lua — Main-menu Optimization Config Panel
--
-- Pairs with FrontEndUI_Civ6PerfConfig.xml (auto-injected by Civ6DllLoader's
-- UiInject). Reads and atomically saves Binaries/Win64/Plugins/Civ6PerfLinux.ini
-- via the Civ6PerfConfig Lua table registered by Civ6PerfLinux_Global.dll,
-- and prominently reminds the player to restart Civilization VI after tuning.
-- ===========================================================================

local g_isPanelOpen = false;
local g_isQueued = false;
local g_activeTab = 1;       -- 1=Global, 2=GameCore, 3=Tuning
local g_language = nil;
local g_hasUnsaved = false;
local g_resetArmed = false;
local g_saveFailed = false;

-- Working copy of all config values edited in the UI (written atomically on Save).
local g_state = {};

local function HasPerfApi()
    return type(Civ6PerfConfig) == "table"
        and type(Civ6PerfConfig.GetBool) == "function"
        and type(Civ6PerfConfig.SetBatch) == "function";
end

local function NeedsRestart()
    if HasPerfApi() and type(Civ6PerfConfig.NeedsRestart) == "function" then
        return Civ6PerfConfig.NeedsRestart() == true;
    end
    return false;
end

local function IsDevBuild()
    return HasPerfApi()
        and type(Civ6PerfConfig.IsDevBuild) == "function"
        and (Civ6PerfConfig.IsDevBuild() == true);
end

-- ===========================================================================
-- Trilingual text table (en_US / zh_Hans_CN / zh_Hant_HK)
-- ===========================================================================
local kText = {
    OPEN_BTN = {
        en_US = "Optimization Menu",
        zh_Hans_CN = "性能优化设置",
        zh_Hant_HK = "效能最佳化設定",
    },
    OPEN_BTN_RESTART = {
        en_US = "Opt. Menu (Restart!)",
        zh_Hans_CN = "性能设置 (需重启!)",
        zh_Hant_HK = "效能設定 (需重啟!)",
    },
    OPEN_TOOLTIP = {
        en_US = "Configure Civ6 Optimization Max modules & tuning parameters (Civ6PerfLinux.ini).",
        zh_Hans_CN = "配置文明6性能优化模块与调优参数（Civ6PerfLinux.ini）。",
        zh_Hant_HK = "設定文明帝國VI效能最佳化模組與調校參數（Civ6PerfLinux.ini）。",
    },
    OPEN_TOOLTIP_RESTART = {
        en_US = "Settings were modified! Restart Civilization VI completely for your changes to take effect.",
        zh_Hans_CN = "设置已修改！请完全退出并重启《文明6》以使新配置生效。",
        zh_Hant_HK = "設定已變更！請完全結束並重新啟動《文明帝國VI》以套用新設定。",
    },
    TITLE = {
        en_US = "Civ6 Optimization Settings",
        zh_Hans_CN = "文明6性能优化设置",
        zh_Hant_HK = "文明帝國VI效能最佳化設定",
    },
    TAB_GLOBAL = {
        en_US = "Global Modules",
        zh_Hans_CN = "全局优化模块",
        zh_Hant_HK = "全域最佳化模組",
    },
    TAB_GAMECORE = {
        en_US = "GameCore Modules",
        zh_Hans_CN = "核心逻辑模块",
        zh_Hant_HK = "核心邏輯模組",
    },
    TAB_TUNING = {
        en_US = "Tuning & Presets",
        zh_Hans_CN = "高级参数与预设",
        zh_Hant_HK = "進階參數與預設",
    },
    ENABLE_GLOBAL = {
        en_US = "Enable Global Host (DX11 / DX12 Engine Optimizations)",
        zh_Hans_CN = "启用全局宿主（DX11 / DX12 引擎与存读档优化）",
        zh_Hant_HK = "啟用全域宿主（DX11 / DX12 引擎與存讀檔最佳化）",
    },
    ENABLE_GAMECORE = {
        en_US = "Enable GameCore Host (AI Turn & Gameplay Optimizations)",
        zh_Hans_CN = "启用核心宿主（AI 回合与游戏逻辑优化）",
        zh_Hant_HK = "啟用核心宿主（AI 回合與遊戲邏輯最佳化）",
    },
    GLOBAL_HINT = {
        en_US = "Hover any checkbox for details and current runtime status. Changes apply after restarting Civ 6.",
        zh_Hans_CN = "鼠标悬停各选项可查看说明与当前运行状态。修改保存后需重启《文明6》生效。",
        zh_Hant_HK = "滑鼠懸停各選項可檢視說明與目前執行狀態。儲存後需重新啟動《文明帝國VI》生效。",
    },
    GAMECORE_HINT = {
        en_US = "GameCore modules optimize late-game AI turns & pathfinding. Restart Civ 6 after saving changes.",
        zh_Hans_CN = "核心模块重点加速后期 AI 过回合与寻路计算。保存修改后请重启《文明6》。",
        zh_Hant_HK = "核心模組重點加速後期 AI 過回合與尋路計算。儲存變更後請重新啟動《文明帝國VI》。",
    },
    DIAG_HEADER = {
        en_US = "Diagnostics (Opt-in):",
        zh_Hans_CN = "诊断分析（默认关闭）：",
        zh_Hant_HK = "診斷分析（預設關閉）：",
    },
    BTN_SAVE = {
        en_US = "Save Settings",
        zh_Hans_CN = "保存设置",
        zh_Hant_HK = "儲存設定",
    },
    BTN_SAVE_DIRTY = {
        en_US = "Save Settings *",
        zh_Hans_CN = "保存设置 *",
        zh_Hant_HK = "儲存設定 *",
    },
    BTN_RESET = {
        en_US = "Reset Defaults",
        zh_Hans_CN = "恢复默认",
        zh_Hant_HK = "還原預設",
    },
    BTN_RESET_CONFIRM = {
        en_US = "Click Again to Reset",
        zh_Hans_CN = "再次点击确认恢复",
        zh_Hant_HK = "再按一次確認還原",
    },
    BTN_CLOSE = {
        en_US = "Close",
        zh_Hans_CN = "关闭",
        zh_Hant_HK = "關閉",
    },
    PRESET_RECOMMENDED = {
        en_US = "Preset: Recommended",
        zh_Hans_CN = "预设：推荐（全开）",
        zh_Hant_HK = "預設：推薦（全開）",
    },
    PRESET_SAFE = {
        en_US = "Preset: Safe / Minimal",
        zh_Hans_CN = "预设：保守 / 精简",
        zh_Hant_HK = "預設：保守 / 精簡",
    },
    PRESET_DISABLE_ALL = {
        en_US = "Preset: Disable All",
        zh_Hans_CN = "预设：全部关闭",
        zh_Hant_HK = "預設：全部關閉",
    },
    NOTICE_IDLE = {
        en_US = "All settings are stored in Civ6PerfLinux.ini. Please restart Civilization VI after saving changes.",
        zh_Hans_CN = "所有设置保存在 Civ6PerfLinux.ini 中。修改并保存后请重启《文明6》以生效。",
        zh_Hant_HK = "所有設定儲存於 Civ6PerfLinux.ini。變更並儲存後請重新啟動《文明帝國VI》生效。",
    },
    NOTICE_UNSAVED = {
        en_US = "* Unsaved changes — click 'Save Settings' below, then restart Civilization VI to apply.",
        zh_Hans_CN = "* 有未保存的修改 —— 请点击下方「保存设置」，然后重启《文明6》生效。",
        zh_Hant_HK = "* 有尚未儲存的變更 —— 請按下方「儲存設定」，然後重新啟動《文明帝國VI》套用。",
    },
    NOTICE_RESTART = {
        en_US = "SAVED! Please quit and RESTART Civilization VI completely for your tuned settings to take effect.",
        zh_Hans_CN = "设置已保存！请完全退出并重启《文明6》，新的优化配置将在重启后生效。",
        zh_Hant_HK = "設定已儲存！請完全結束並重新啟動《文明帝國VI》，新的最佳化設定將於重啟後生效。",
    },
    NOTICE_SAVE_FAILED = {
        en_US = "Failed to write Civ6PerfLinux.ini (file may be read-only or locked). Check permissions.",
        zh_Hans_CN = "写入 Civ6PerfLinux.ini 失败（文件可能只读或被占用），请检查权限。",
        zh_Hant_HK = "寫入 Civ6PerfLinux.ini 失敗（檔案可能唯讀或被鎖定），請檢查權限。",
    },
    NOTICE_NO_API = {
        en_US = "Civ6PerfLinux_Global.dll is not loaded. Enable Global Plugins in the top-right gear icon and restart Civ 6.",
        zh_Hans_CN = "Civ6PerfLinux_Global.dll 尚未加载。请先在右上角齿轮面板勾选「启用全局插件」并重启《文明6》。",
        zh_Hant_HK = "Civ6PerfLinux_Global.dll 尚未載入。請先在右上角齒輪面板勾選「啟用全域插件」並重啟遊戲。",
    },
    STATUS_PREFIX = {
        en_US = "Current session status: ",
        zh_Hans_CN = "本次会话状态：",
        zh_Hant_HK = "本次工作階段狀態：",
    },

    -- Tuning labels
    TUNE_EOS = {
        en_US = "Engine: EOS_Platform_Tick Throttle",
        zh_Hans_CN = "Engine：EOS_Platform_Tick 节流间隔",
        zh_Hant_HK = "Engine：EOS_Platform_Tick 節流間隔",
    },
    TUNE_AFFINITY = {
        en_US = "Engine: Hybrid CPU P-Core Affinity",
        zh_Hans_CN = "Engine：混合架构 CPU P 核绑核",
        zh_Hant_HK = "Engine：混合架構 CPU P 核綁核",
    },
    TUNE_COMP = {
        en_US = "SaveFast: Zlib Compression Level",
        zh_Hans_CN = "SaveFast：存档 Zlib 压缩等级",
        zh_Hant_HK = "SaveFast：存檔 Zlib 壓縮等級",
    },
    TUNE_FASTIO_BUF = {
        en_US = "FastIO: Save Write Buffer Size",
        zh_Hans_CN = "FastIO：存档写缓冲大小",
        zh_Hant_HK = "FastIO：存檔寫入緩衝大小",
    },
    TUNE_SQLITE_CACHE = {
        en_US = "SqliteFast: SQLite Page Cache",
        zh_Hans_CN = "SqliteFast：SQLite 页缓存大小",
        zh_Hant_HK = "SqliteFast：SQLite 頁快取大小",
    },
    TUNE_RENDER_CHUNKS = {
        en_US = "RenderPoolFast: DX12 Upload Chunks",
        zh_Hans_CN = "RenderPoolFast：DX12 瞬态上传池块数",
        zh_Hant_HK = "RenderPoolFast：DX12 瞬態上傳池區塊數",
    },
    CHK_FAST_DEFLATE = {
        en_US = "SaveFast: 64-bit / SSE2 FastDeflate",
        zh_Hans_CN = "SaveFast：启用 64 位/SSE2 FastDeflate",
        zh_Hant_HK = "SaveFast：啟用 64 位元/SSE2 FastDeflate",
    },
    CHK_STREAM_READAHEAD = {
        en_US = "SaveList: 128 KiB Save Read-Ahead",
        zh_Hans_CN = "SaveList：128 KiB 读档流预读缓存",
        zh_Hant_HK = "SaveList：128 KiB 讀檔流預讀快取",
    },
    CHK_PROFILER = {
        en_US = "Profiler (GameCore Hotspot Log)",
        zh_Hans_CN = "Profiler（核心热点性能日志）",
        zh_Hant_HK = "Profiler（核心熱點效能記錄）",
    },
    CHK_PROFILER_TURN = {
        en_US = "Profiler: Log Every Turn",
        zh_Hans_CN = "Profiler：每回合输出热点统计",
        zh_Hant_HK = "Profiler：每回合輸出熱點統計",
    },
};

local function DetectLanguage()
    local lang = nil;
    if Locale ~= nil and Locale.GetCurrentLanguage ~= nil then
        lang = Locale.GetCurrentLanguage();
    end
    local code = (type(lang) == "table") and lang.Type or nil;
    if type(code) ~= "string" then
        return "en_US";
    end
    if code:sub(1, 2):lower() == "zh" then
        if code:find("Hant") ~= nil then
            return "zh_Hant_HK";
        end
        return "zh_Hans_CN";
    end
    return "en_US";
end

local function Text(key)
    if g_language == nil then
        g_language = DetectLanguage();
    end
    local entry = kText[key];
    if entry == nil then
        return key;
    end
    return entry[g_language] or entry.en_US or key;
end

local function PickLang(en, zhHans, zhHant)
    if g_language == nil then
        g_language = DetectLanguage();
    end
    if g_language == "zh_Hant_HK" then
        return zhHant or zhHans or en;
    elseif g_language == "zh_Hans_CN" then
        return zhHans or en;
    end
    return en;
end

-- ===========================================================================
-- Schema of all boolean checkboxes & stepper tuning options
-- ===========================================================================
local kCheckSpecs = {
    -- Master switches
    { id = "ChkEnableGlobal", section = "General", key = "EnableGlobal", def = true, safe = true, labelKey = "ENABLE_GLOBAL" },
    { id = "ChkEnableGameCore", section = "General", key = "EnableGameCore", def = true, safe = true, labelKey = "ENABLE_GAMECORE" },

    -- Global modules
    { id = "ChkSyncFix", section = "SyncFix", key = "Enable", def = true, safe = true,
      en = "SyncFix — O(1) Sync Table", zh = "SyncFix — O(1) 同步表索引",
      tipEn = "24-byte open-addressed FlatKeyMap for FGameSyncManager::Register/Unregister. Speeds up save loading and turns.",
      tipZh = "24 字节开放寻址哈希表加速 FGameSyncManager，显著加快读档与过回合。" },
    { id = "ChkSaveList", section = "SaveList", key = "Enable", def = true, safe = true,
      en = "SaveList — Fast Load/Save Page", zh = "SaveList — 读档列表加速",
      tipEn = "64 KiB read-ahead for save-header enumeration + scoped read-ahead for .Civ6Save unserialization.",
      tipZh = "64 KiB 存档头预读 + 读档流预读，消除打开读档/存档页时的卡顿。" },
    { id = "ChkModQuery", section = "ModQuery", key = "Enable", def = true, safe = true,
      en = "ModQuery — Fast Mods Page", zh = "ModQuery — 模组页面加速",
      tipEn = "Shares a single Mods.sqlite read lock per UI burst and accelerates Workshop path comparisons.",
      tipZh = "合并 Mods.sqlite 读锁并加速创意工坊路径比对，消除模组列表卡顿。" },
    { id = "ChkFastIO", section = "FastIO", key = "Enable", def = true, safe = true,
      en = "FastIO — Buffered Save Writes", zh = "FastIO — 存档写入缓冲",
      tipEn = "256 KiB write-behind buffer strictly scoped to .Civ6Save FileOStream writes.",
      tipZh = "256 KiB 写入缓冲，减少存档时的大量小块磁盘系统调用。" },
    { id = "ChkEngine", section = "Engine", key = "Enable", def = true, safe = true,
      en = "Engine — EOS Throttle & P-Core", zh = "Engine — EOS 节流与 P 核绑核",
      tipEn = "Throttles EOS_Platform_Tick polling and pins TBB workers to P-cores on hybrid CPUs.",
      tipZh = "降低 EOS_Platform_Tick 轮询频率，并在大小核 CPU 上将工作线程绑定至 P 核。" },
    { id = "ChkSqliteFast", section = "SqliteFast", key = "Enable", def = true, safe = true,
      en = "SqliteFast — SQLite PRAGMA Tuning", zh = "SqliteFast — SQLite 数据库调优",
      tipEn = "32 MiB SQLite page cache, RAM temp_store, and fast ephemeral Debug*.sqlite cache dumps.",
      tipZh = "启用 32 MiB 页缓存与内存临时表，显著降低 Proton/Wine 下数据库同步开销。" },
    { id = "ChkLoadFast", section = "LoadFast", key = "Enable", def = true, safe = false,
      en = "LoadFast — Active-Language XML", zh = "LoadFast — 按当前语言过滤 XML",
      tipEn = "Skips non-active language rows during LocalizedText XML loading (keeps active language + en_US).",
      tipZh = "加载多语言 XML 时跳过非当前语言条目（保留当前语言与 en_US），大幅加速启动与读档。" },
    { id = "ChkFtsFast", section = "FtsFast", key = "Enable", def = true, safe = true,
      en = "FtsFast — Batched Map Search DB", zh = "FtsFast — 全文搜索事务批处理",
      tipEn = "Batches autocommit-per-row FullTextSearch inserts during LoadUI and Map Search.",
      tipZh = "将文明百科与地图搜索的逐行自动提交合并为批量事务，大幅缩短进入对局耗时。" },
    { id = "ChkStringInternFast", section = "StringInternFast", key = "Enable", def = true, safe = false,
      en = "StringInternFast — Sharded Intern", zh = "StringInternFast — 分片字符串缓存",
      tipEn = "64-way sharded open-addressed flat cache eliminating String::Global::Intern spinlock contention.",
      tipZh = "64 分片无锁字符串缓存，消除多线程加载资源时的全局自旋锁竞争。" },
    { id = "ChkSaveFast", section = "SaveFast", key = "Enable", def = true, safe = false,
      en = "SaveFast — Fast Autosave Zlib", zh = "SaveFast — 快速自动存档压缩",
      tipEn = "Coalesces Zlib stream I/O and replaces scalar deflate with 64-bit/SSE2 FastDeflate (100% vanilla .Civ6Save).",
      tipZh = "合并 Zlib 流并用 64 位/SSE2 FastDeflate 替代旧版压缩，大幅缩短自动存档卡顿，存档完全兼容原版。" },
    { id = "ChkRenderPoolFast", section = "RenderPoolFast", key = "Enable", def = true, safe = false,
      en = "RenderPoolFast — GPU Pool Pre-Alloc", zh = "RenderPoolFast — 渲染上传池预分配",
      tipEn = "Pre-allocates DX12 transient GPU upload chunks and DX11/DX12 UpdateSubresource staging pools.",
      tipZh = "预分配 DX12 瞬态上传池与 DX11/DX12 资源更新缓冲，减少帧中动态扩容卡顿。" },
    { id = "ChkAllocatorFast", section = "AllocatorFast", key = "Enable", def = true, safe = true,
      en = "AllocatorFast — mimalloc v3 Heap", zh = "AllocatorFast — mimalloc v3 内存分配器",
      tipEn = "Process-wide mimalloc v3 heap hook on ucrtbase.dll. Eliminates Wine/Proton ntdll heap contention during parallel AI jobs and cuts RAM usage.",
      tipZh = "在 ucrtbase.dll 上启用全局 mimalloc v3 分配器，消除 Wine/Proton 多线程堆锁竞争并降低内存占用。" },

    -- GameCore modules
    { id = "ChkGreatWorks", section = "GreatWorks", key = "Enable", def = true, safe = true,
      en = "GreatWorks — Fast Knapsack + Human Skip", zh = "GreatWorks — 巨作背包与人类跳过",
      tipEn = "Skips unused human great-work placement search and replaces AI knapsack DP with a zero-alloc exact solver.",
      tipZh = "跳过人类玩家无用巨作计算，并用零分配精确 DP 加速 AI 巨作背包求解。" },
    { id = "ChkPlotScan", section = "PlotScan", key = "Enable", def = true, safe = true,
      en = "PlotScan — O(city_plots) Index", zh = "PlotScan — 城市地块倒排索引",
      tipEn = "O(1) OnPlotChanged check + O(city_plots) CityPlotIndex replacing full-map scans.",
      tipZh = "O(1) 地块变动判断与 CityPlotIndex 倒排索引，消除全图遍历。" },
    { id = "ChkBuildingYields", section = "BuildingYields", key = "Enable", def = true, safe = true,
      en = "BuildingYields — Fast Yield Lookup", zh = "BuildingYields — 建筑产出快速查找",
      tipEn = "Yield-first filter and hoisted replacement table for City::Buildings::FindUpdateChange.",
      tipZh = "产出前置过滤与外提替换表，加速城市与城邦建筑产出更新。" },
    { id = "ChkEffectsFast", section = "EffectsFast", key = "Enable", def = true, safe = false,
      en = "EffectsFast — Devirtualized ReqSets", zh = "EffectsFast — 条件集与修正器加速",
      tipEn = "Devirtualizes RequirementSets::TestAll/TestAny and uses O(M+N) zero-alloc UpdateTrackedSubjects.",
      tipZh = "去虚化 RequirementSets 并使用 O(M+N) 零分配归并更新修正器对象。" },
    { id = "ChkPathfinderFast", section = "PathfinderFast", key = "Enable", def = true, safe = false,
      en = "PathfinderFast — A* Queue + ZOC Cache", zh = "PathfinderFast — 寻路与控制区缓存",
      tipEn = "O(dirty) node reset, O(log N) ChunkedOpenSet, per-search ZOC memoization, and O(1) portal check.",
      tipZh = "O(dirty) 节点重置、O(log N) 开放集、单次寻路控制区缓存与 O(1) 传送门判断。" },
    { id = "ChkDefFindFast", section = "DefFindFast", key = "Enable", def = true, safe = true,
      en = "DefFindFast — O(1) Def Hash Lookup", zh = "DefFindFast — 定义表 O(1) 哈希查找",
      tipEn = "O(1) flat hash table on DefinitionCollection::Find slow path (leaves index fast path untouched).",
      tipZh = "为 DefinitionCollection::Find 哈希慢路径提供 O(1) 扁平哈希表。" },
    { id = "ChkImprovementTableFast", section = "ImprovementTableFast", key = "Enable", def = true, safe = true,
      en = "ImprovementTableFast — Pre-Indexed Rules", zh = "ImprovementTableFast — 改良规则预索引",
      tipEn = "Pre-indexed O(1) tables for Improvement_ValidTerrains and Improvement_ValidFeatures.",
      tipZh = "预索引改良设施合法地形与地貌规则表，消除重复哈希与线性扫描。" },
    { id = "ChkRulesTableFast", section = "RulesTableFast", key = "Enable", def = true, safe = true,
      en = "RulesTableFast — Amenities/Maint/Adj", zh = "RulesTableFast — 宜居度与维护费加速",
      tipEn = "Pre-indexed entertainment amenities, O(1) ExcludedAdjacencies, hoisted UnitCombatAnalyzer, and 1-pass unit maintenance.",
      tipZh = "预索引娱乐宜居度、O(1) 排除相邻加成表、外提单位战斗分析与单遍维护费统计。" },
    { id = "ChkCityEvalCache", section = "CityEvalCache", key = "Enable", def = true, safe = false,
      en = "CityEvalCache — AI City & Settle Cache", zh = "CityEvalCache — AI 城市与坐城缓存",
      tipEn = "Lock-free per-job memoization for AI::CityEvaluationJob & RegionEvaluator (loyalty, settle scan, yields, districts).",
      tipZh = "无锁单任务记忆化缓存，加速 AI 城市评估、忠诚度与坐城选址扫描。" },
    { id = "ChkSyncTrackedFast", section = "SyncTrackedFast", key = "Enable", def = true, safe = false,
      en = "SyncTrackedFast — O(1) Dirty Cache", zh = "SyncTrackedFast — 同步脏字段缓存",
      tipEn = "Lock-free O(1) dirty-field cache eliminating redundant RB-tree walks in BehaviorTree & AI turns.",
      tipZh = "O(1) 脏字段缓存，大幅减少 AI 回合与行为树更新时的红黑树查找。" },
    { id = "ChkTradePathFast", section = "TradePathFast", key = "Enable", def = true, safe = false,
      en = "TradePathFast — Flat Trade PF Cache", zh = "TradePathFast — 商路寻路扁平缓存",
      tipEn = "Direct-indexed flat edge arrays and per-batch memoization for Trade::Pathfinder callbacks.",
      tipZh = "直接索引扁平边表缓存，大幅加速每回合商路缓存与 AI 商路寻路。" },
    { id = "ChkCoreLookupFast", section = "CoreLookupFast", key = "Enable", def = true, safe = true,
      en = "CoreLookupFast — O(1) Flood/Tech/Cfg", zh = "CoreLookupFast — O(1) 科技/洪水/配置",
      tipEn = "O(1) CoastalLowland IsFlooded index, O(1) TechNode lookup, fast-false HasTech, and per-turn PlayerConfig ID cache.",
      tipZh = "O(1) 沿海低地洪水索引、O(1) 科技/市政节点查找、HasTech 快速短路与玩家配置缓存。" },
    { id = "ChkWorldCongressFix", section = "WorldCongressFix", key = "Enable", def = true, safe = true,
      en = "WorldCongressFix — Congress CTD Guard", zh = "WorldCongressFix — 世界议会崩溃修复",
      tipEn = "Guards vanilla Gathering Storm World Congress null/empty-vector crash paths (zero overhead on valid votes).",
      tipZh = "防护风云变幻世界议会空目标/无效投票空指针崩溃，不影响正常议案逻辑。" },

    -- Diagnostics & secondary booleans
    { id = "ChkProfiler", section = "Profiler", key = "Enable", def = false, devDef = true, safe = false, labelKey = "CHK_PROFILER",
      tipEn = "GameCore_XP2 hotspot profiler (logs Top-N turn hotspots to Civ6PerfLinux_GameCore.log; default on in dev builds, off in release).",
      tipZh = "GameCore 热点分析器（向日志输出 Top-N 耗时函数；开发版默认开启，发布版默认关闭）。" },
    { id = "ChkProfilerLogEveryTurn", section = "Profiler", key = "LogEveryTurn", def = false, devDef = true, safe = false, labelKey = "CHK_PROFILER_TURN",
      tipEn = "When Profiler is enabled, flush Top-N hotspot summary after every turn.",
      tipZh = "启用 Profiler 时，每回合结束输出一次热点汇总。" },
    { id = "ChkFastDeflate", section = "SaveFast", key = "FastDeflate", def = true, safe = false, labelKey = "CHK_FAST_DEFLATE",
      tipEn = "Use 64-bit/SSE2 RFC 1950/1951 FastDeflate compressor instead of Civ 6's 2012 scalar zlib.",
      tipZh = "使用 64 位/SSE2 FastDeflate 替代游戏自带的旧版标量 zlib 压缩器。" },
    { id = "ChkStreamReadAhead", section = "SaveList", key = "StreamReadAhead", def = true, safe = true, labelKey = "CHK_STREAM_READAHEAD",
      tipEn = "Scoped 128 KiB LRU read-ahead for FileIStream .Civ6Save loading.",
      tipZh = "为 .Civ6Save 读档流启用 128 KiB LRU 预读缓冲。" },
};

local kStepperSpecs = {
    {
        keyId = "EOS",
        section = "Engine", key = "EOSThrottleMs", def = 250, safe = 250,
        lblId = "LblTuneEOS", valId = "ValTuneEOS", prevId = "BtnTuneEOSPrev", nextId = "BtnTuneEOSNext",
        labelKey = "TUNE_EOS",
        values = { 0, 100, 250, 500, -1 },
        format = function(v)
            if v == 0 then return PickLang("Off (0 ms)", "关闭 (0 ms)", "關閉 (0 ms)"); end
            if v == -1 then return PickLang("Skip (-1)", "完全跳过 (-1)", "完全跳過 (-1)"); end
            if v == 250 then return PickLang("250 ms (Default)", "250 ms (默认)", "250 ms (預設)"); end
            return tostring(v) .. " ms";
        end,
    },
    {
        keyId = "Affinity",
        section = "Engine", key = "HybridPCoreAffinity", def = 1, safe = 1,
        lblId = "LblTuneAffinity", valId = "ValTuneAffinity", prevId = "BtnTuneAffinityPrev", nextId = "BtnTuneAffinityNext",
        labelKey = "TUNE_AFFINITY",
        values = { 0, 1, 2 },
        format = function(v)
            if v == 0 then return PickLang("Disabled (0)", "关闭 (0)", "關閉 (0)"); end
            if v == 1 then return PickLang("DX11 Auto (1)", "DX11 自动 (1)", "DX11 自動 (1)"); end
            return PickLang("DX11 + DX12 (2)", "强制全开 (2)", "強制全開 (2)");
        end,
    },
    {
        keyId = "CompLevel",
        section = "SaveFast", key = "CompressionLevel", def = 1, safe = 1,
        lblId = "LblTuneCompLevel", valId = "ValTuneCompLevel", prevId = "BtnTuneCompLevelPrev", nextId = "BtnTuneCompLevelNext",
        labelKey = "TUNE_COMP",
        values = { 1, 2, 3, 4, 6 },
        format = function(v)
            if v == 1 then return PickLang("1 (Fastest)", "1 (最快)", "1 (最快)"); end
            if v == 6 then return PickLang("6 (Vanilla)", "6 (原版)", "6 (原版)"); end
            return tostring(v);
        end,
    },
    {
        keyId = "FastIOBuf",
        section = "FastIO", key = "BufferKiB", def = 256, safe = 256,
        lblId = "LblTuneFastIOBuf", valId = "ValTuneFastIOBuf", prevId = "BtnTuneFastIOBufPrev", nextId = "BtnTuneFastIOBufNext",
        labelKey = "TUNE_FASTIO_BUF",
        values = { 64, 128, 256, 512, 1024 },
        format = function(v)
            if v == 256 then return PickLang("256 KiB (Default)", "256 KiB (默认)", "256 KiB (預設)"); end
            return tostring(v) .. " KiB";
        end,
    },
    {
        keyId = "SqliteCache",
        section = "SqliteFast", key = "CacheSizeKiB", def = 32768, safe = 16384,
        lblId = "LblTuneSqliteCache", valId = "ValTuneSqliteCache", prevId = "BtnTuneSqliteCachePrev", nextId = "BtnTuneSqliteCacheNext",
        labelKey = "TUNE_SQLITE_CACHE",
        values = { 8192, 16384, 32768, 65536 },
        format = function(v)
            local mib = math.floor(v / 1024);
            if v == 32768 then return PickLang("32 MiB (Default)", "32 MiB (默认)", "32 MiB (預設)"); end
            return tostring(mib) .. " MiB";
        end,
    },
    {
        keyId = "RenderChunks",
        section = "RenderPoolFast", key = "TransientPoolChunks", def = 6, safe = 6,
        lblId = "LblTuneRenderChunks", valId = "ValTuneRenderChunks", prevId = "BtnTuneRenderChunksPrev", nextId = "BtnTuneRenderChunksNext",
        labelKey = "TUNE_RENDER_CHUNKS",
        values = { 4, 6, 8, 12 },
        format = function(v)
            local mib = v * 2;
            if v == 6 then return PickLang("6 (12 MiB, Default)", "6 (12 MiB, 默认)", "6 (12 MiB, 預設)"); end
            return tostring(v) .. " (" .. tostring(mib) .. " MiB)";
        end,
    },
};

local function StateKey(section, key)
    return section .. "." .. key;
end

local function CheckDefault(spec, mode)
    if mode == "safe" then
        return spec.safe == true;
    end
    if spec.devDef ~= nil and IsDevBuild() then
        return spec.devDef == true;
    end
    return spec.def == true;
end

-- ===========================================================================
-- Load / Refresh / Save
-- ===========================================================================
local function LoadStateFromDisk()
    g_state = {};
    for _, spec in ipairs(kCheckSpecs) do
        local defVal = CheckDefault(spec, "recommended");
        local v = defVal;
        if HasPerfApi() then
            v = Civ6PerfConfig.GetBool(spec.section, spec.key, defVal) == true;
        end
        g_state[StateKey(spec.section, spec.key)] = v;
    end
    for _, spec in ipairs(kStepperSpecs) do
        local v = spec.def;
        if HasPerfApi() and type(Civ6PerfConfig.GetInt) == "function" then
            v = Civ6PerfConfig.GetInt(spec.section, spec.key, spec.def);
        end
        g_state[StateKey(spec.section, spec.key)] = v;
    end
    g_hasUnsaved = false;
    g_resetArmed = false;
    g_saveFailed = false;
end

local function UpdateEntryButton()
    local btn = Controls.PerfOpenButton;
    if btn == nil then return; end
    if NeedsRestart() then
        btn:SetText(Text("OPEN_BTN_RESTART"));
        btn:SetToolTipString(Text("OPEN_TOOLTIP_RESTART"));
    else
        btn:SetText(Text("OPEN_BTN"));
        btn:SetToolTipString(Text("OPEN_TOOLTIP"));
    end
end

local function UpdateNoticeBar()
    local lbl = Controls.PerfNoticeLabel;
    local saveBtn = Controls.BtnSaveConfig;
    local resetBtn = Controls.BtnResetConfig;

    if lbl ~= nil then
        if not HasPerfApi() then
            lbl:SetText("[COLOR:255,132,132,255]" .. Text("NOTICE_NO_API") .. "[ENDCOLOR]");
        elseif g_saveFailed then
            lbl:SetText("[COLOR:255,132,132,255]" .. Text("NOTICE_SAVE_FAILED") .. "[ENDCOLOR]");
        elseif g_hasUnsaved then
            lbl:SetText("[COLOR:255,224,128,255]" .. Text("NOTICE_UNSAVED") .. "[ENDCOLOR]");
        elseif NeedsRestart() then
            lbl:SetText("[COLOR:138,240,152,255]" .. Text("NOTICE_RESTART") .. "[ENDCOLOR]");
        else
            lbl:SetText("[COLOR:220,232,246,255]" .. Text("NOTICE_IDLE") .. "[ENDCOLOR]");
        end
    end

    if saveBtn ~= nil then
        saveBtn:SetText(g_hasUnsaved and Text("BTN_SAVE_DIRTY") or Text("BTN_SAVE"));
        saveBtn:SetDisabled(not HasPerfApi());
    end
    if resetBtn ~= nil then
        resetBtn:SetText(g_resetArmed and Text("BTN_RESET_CONFIRM") or Text("BTN_RESET"));
        resetBtn:SetDisabled(not HasPerfApi());
    end

    UpdateEntryButton();
end

local function RefreshAllControls()
    local statusMap = {};
    if HasPerfApi() and type(Civ6PerfConfig.GetRuntimeStatus) == "function" then
        local ok, res = pcall(Civ6PerfConfig.GetRuntimeStatus);
        if ok and type(res) == "table" then
            statusMap = res;
        end
    end

    for _, spec in ipairs(kCheckSpecs) do
        local ctrl = Controls[spec.id];
        if ctrl ~= nil then
            local val = g_state[StateKey(spec.section, spec.key)] == true;
            ctrl:SetSelected(val);
            if spec.labelKey ~= nil then
                ctrl:SetText(Text(spec.labelKey));
            else
                ctrl:SetText(PickLang(spec.en, spec.zh, spec.zh));
            end
            if spec.tipEn ~= nil then
                local tip = PickLang(spec.tipEn, spec.tipZh, spec.tipZh);
                local st = statusMap[spec.section];
                if type(st) == "string" and st ~= "" then
                    tip = tip .. "[NEWLINE]" .. Text("STATUS_PREFIX") .. st;
                end
                ctrl:SetToolTipString(tip);
            end
        end
    end

    for _, spec in ipairs(kStepperSpecs) do
        local lbl = Controls[spec.lblId];
        local valLbl = Controls[spec.valId];
        if lbl ~= nil then
            lbl:SetText(Text(spec.labelKey));
        end
        if valLbl ~= nil then
            local cur = g_state[StateKey(spec.section, spec.key)];
            if cur == nil then cur = spec.def; end
            valLbl:SetText(spec.format(cur));
        end
    end

    UpdateNoticeBar();
end

local function SaveStateToDisk()
    if not HasPerfApi() then
        g_saveFailed = true;
        UpdateNoticeBar();
        return false;
    end

    local batch = {};
    for _, spec in ipairs(kCheckSpecs) do
        local v = g_state[StateKey(spec.section, spec.key)] == true;
        batch[#batch + 1] = {
            section = spec.section,
            key = spec.key,
            value = v and "1" or "0",
        };
    end
    for _, spec in ipairs(kStepperSpecs) do
        local v = g_state[StateKey(spec.section, spec.key)];
        if v == nil then v = spec.def; end
        batch[#batch + 1] = {
            section = spec.section,
            key = spec.key,
            value = tostring(v),
        };
    end

    local ok = Civ6PerfConfig.SetBatch(batch) == true;
    g_saveFailed = not ok;
    if ok then
        g_hasUnsaved = false;
        g_resetArmed = false;
    end
    UpdateNoticeBar();
    return ok;
end

local function ApplyPreset(mode)
    for _, spec in ipairs(kCheckSpecs) do
        local v = CheckDefault(spec, mode);
        if mode == "disable" then
            if spec.section == "General" then
                v = false;
            else
                v = g_state[StateKey(spec.section, spec.key)];
            end
        end
        g_state[StateKey(spec.section, spec.key)] = (v == true);
    end
    if mode ~= "disable" then
        for _, spec in ipairs(kStepperSpecs) do
            g_state[StateKey(spec.section, spec.key)] = (mode == "safe") and spec.safe or spec.def;
        end
    end
    g_hasUnsaved = true;
    g_resetArmed = false;
    g_saveFailed = false;
    RefreshAllControls();
end

-- ===========================================================================
-- Tab switching & Panel open/close (Popup queue discipline matches Civ6DllLoader)
-- ===========================================================================
local function SetActiveTab(tabIndex)
    g_activeTab = tabIndex;
    if Controls.TabPageGlobal ~= nil then Controls.TabPageGlobal:SetHide(tabIndex ~= 1); end
    if Controls.TabPageGameCore ~= nil then Controls.TabPageGameCore:SetHide(tabIndex ~= 2); end
    if Controls.TabPageTuning ~= nil then Controls.TabPageTuning:SetHide(tabIndex ~= 3); end

    if Controls.TabIndicator1 ~= nil then Controls.TabIndicator1:SetHide(tabIndex ~= 1); end
    if Controls.TabIndicator2 ~= nil then Controls.TabIndicator2:SetHide(tabIndex ~= 2); end
    if Controls.TabIndicator3 ~= nil then Controls.TabIndicator3:SetHide(tabIndex ~= 3); end
end

local function SetPanelOpen(open)
    if Controls.PerfPanelRoot == nil or g_isPanelOpen == open then
        return;
    end
    g_isPanelOpen = open;

    if open then
        if not g_isQueued then
            UIManager:QueuePopup(ContextPtr, PopupPriority.Current);
            g_isQueued = true;
        end
    elseif g_isQueued then
        UIManager:DequeuePopup(ContextPtr);
        g_isQueued = false;
    end

    ContextPtr:SetHide(false);
    Controls.PerfPanelRoot:SetHide(not open);

    if open then
        LoadStateFromDisk();
        SetActiveTab(g_activeTab);
        RefreshAllControls();
    else
        g_resetArmed = false;
        UpdateEntryButton();
    end

    UI.PlaySound(open and "UI_Screen_Open" or "UI_Screen_Close");
end

local function AddClickAndHover(ctrl, onClick)
    if ctrl == nil then return; end
    ctrl:RegisterCallback(Mouse.eLClick, onClick);
    ctrl:RegisterCallback(Mouse.eMouseEnter, function()
        UI.PlaySound("Main_Menu_Mouse_Over");
    end);
end

local function ApplyStaticLocalizedText()
    local title = Text("TITLE");
    if HasPerfApi() and type(Civ6PerfConfig.GetVersion) == "function" then
        local ver = Civ6PerfConfig.GetVersion();
        if type(ver) == "string" and ver ~= "" then
            title = title .. " v" .. ver;
        end
    end
    if Controls.PerfPanelTitle ~= nil then Controls.PerfPanelTitle:SetText(title); end
    if Controls.TabBtnGlobal ~= nil then Controls.TabBtnGlobal:SetText(Text("TAB_GLOBAL")); end
    if Controls.TabBtnGameCore ~= nil then Controls.TabBtnGameCore:SetText(Text("TAB_GAMECORE")); end
    if Controls.TabBtnTuning ~= nil then Controls.TabBtnTuning:SetText(Text("TAB_TUNING")); end
    if Controls.GlobalTabHint ~= nil then Controls.GlobalTabHint:SetText(Text("GLOBAL_HINT")); end
    if Controls.GameCoreTabHint ~= nil then Controls.GameCoreTabHint:SetText(Text("GAMECORE_HINT")); end
    if Controls.GameCoreDiagHeader ~= nil then Controls.GameCoreDiagHeader:SetText(Text("DIAG_HEADER")); end
    if Controls.PresetBtnRecommended ~= nil then Controls.PresetBtnRecommended:SetText(Text("PRESET_RECOMMENDED")); end
    if Controls.PresetBtnSafe ~= nil then Controls.PresetBtnSafe:SetText(Text("PRESET_SAFE")); end
    if Controls.PresetBtnDisableAll ~= nil then Controls.PresetBtnDisableAll:SetText(Text("PRESET_DISABLE_ALL")); end
    if Controls.BtnCloseConfig ~= nil then Controls.BtnCloseConfig:SetText(Text("BTN_CLOSE")); end
    UpdateEntryButton();
end

local function StepValue(spec, delta)
    local sk = StateKey(spec.section, spec.key);
    local cur = g_state[sk];
    local idx = 1;
    for i, candidate in ipairs(spec.values) do
        if candidate == cur then
            idx = i;
            break;
        end
    end
    local nextIdx = idx + delta;
    if nextIdx < 1 then nextIdx = #spec.values; end
    if nextIdx > #spec.values then nextIdx = 1; end
    g_state[sk] = spec.values[nextIdx];
    g_hasUnsaved = true;
    g_resetArmed = false;
    g_saveFailed = false;
    RefreshAllControls();
    UI.PlaySound("Play_UI_Click");
end

-- ===========================================================================
-- Lifecycle
-- ===========================================================================
function OnInit(isReload)
    Controls.PerfPanelRoot:SetHide(true);
    g_isPanelOpen = false;
    g_isQueued = false;
    ContextPtr:SetHide(false);

    ApplyStaticLocalizedText();
    LoadStateFromDisk();
    SetActiveTab(1);
    RefreshAllControls();

    AddClickAndHover(Controls.PerfOpenButton, function()
        SetPanelOpen(not g_isPanelOpen);
    end);
    AddClickAndHover(Controls.PerfPanelCloseX, function()
        SetPanelOpen(false);
    end);
    AddClickAndHover(Controls.BtnCloseConfig, function()
        SetPanelOpen(false);
    end);

    AddClickAndHover(Controls.TabBtnGlobal, function()
        SetActiveTab(1);
        UI.PlaySound("Play_UI_Click");
    end);
    AddClickAndHover(Controls.TabBtnGameCore, function()
        SetActiveTab(2);
        UI.PlaySound("Play_UI_Click");
    end);
    AddClickAndHover(Controls.TabBtnTuning, function()
        SetActiveTab(3);
        UI.PlaySound("Play_UI_Click");
    end);

    -- Bind all checkboxes
    for _, spec in ipairs(kCheckSpecs) do
        local ctrl = Controls[spec.id];
        if ctrl ~= nil then
            AddClickAndHover(ctrl, function()
                local sk = StateKey(spec.section, spec.key);
                g_state[sk] = not (g_state[sk] == true);
                ctrl:SetSelected(g_state[sk]);
                g_hasUnsaved = true;
                g_resetArmed = false;
                g_saveFailed = false;
                UpdateNoticeBar();
                UI.PlaySound("Play_UI_Click");
            end);
        end
    end

    -- Bind all tuning steppers
    for _, spec in ipairs(kStepperSpecs) do
        AddClickAndHover(Controls[spec.prevId], function() StepValue(spec, -1); end);
        AddClickAndHover(Controls[spec.nextId], function() StepValue(spec, 1); end);
    end

    -- Quick presets
    AddClickAndHover(Controls.PresetBtnRecommended, function()
        ApplyPreset("recommended");
        UI.PlaySound("Play_UI_Click");
    end);
    AddClickAndHover(Controls.PresetBtnSafe, function()
        ApplyPreset("safe");
        UI.PlaySound("Play_UI_Click");
    end);
    AddClickAndHover(Controls.PresetBtnDisableAll, function()
        ApplyPreset("disable");
        UI.PlaySound("Play_UI_Click");
    end);

    -- Save button
    AddClickAndHover(Controls.BtnSaveConfig, function()
        SaveStateToDisk();
        UI.PlaySound("Play_UI_Click");
    end);

    -- 2-click Reset Defaults button (writes defaults immediately and prompts restart)
    AddClickAndHover(Controls.BtnResetConfig, function()
        if not g_resetArmed then
            g_resetArmed = true;
            UpdateNoticeBar();
            UI.PlaySound("Play_UI_Click");
            return;
        end
        ApplyPreset("recommended");
        SaveStateToDisk();
        UI.PlaySound("Play_UI_Click");
    end);

    print("Civ6PerfConfig UI: ready (api=" .. tostring(HasPerfApi()) .. ", locale=" .. tostring(g_language) .. ")");
end

function OnShutdown()
    if g_isQueued then
        UIManager:DequeuePopup(ContextPtr);
        g_isQueued = false;
    end
    g_isPanelOpen = false;
end

function OnInputHandler(pInputStruct)
    if not g_isPanelOpen then
        return false;
    end
    if pInputStruct:GetMessageType() == KeyEvents.KeyUp
        and pInputStruct:GetKey() == Keys.VK_ESCAPE then
        SetPanelOpen(false);
        return true;
    end
    return false;
end

ContextPtr:SetInitHandler(OnInit);
ContextPtr:SetShutdown(OnShutdown);
ContextPtr:SetInputHandler(OnInputHandler, true);
