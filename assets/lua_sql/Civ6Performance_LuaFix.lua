-- ===========================================================================
-- Civ6Performance_LuaFix.lua  (gameplay script context; part of the Civ6 Performance mod)
--
-- Fix 1: Harmony in Diversity's Utils.BinaryCompress (Civ6HarmonyInDiversity/Gameplay/BinaryCompress.lua:6-28)
-- writes all MAX_EXP+1 bit keys to 0 and then the set bits back to 1. Every plot SetProperty re-evaluates the
-- REQUIREMENT_PLOT_PROPERTY_MATCHES modifiers on that key, so a bit that is 1 before and after still has its
-- modifier removed and re-applied (about 144 ms per changed call for a 21-city player on the author's save).
-- The replacement below writes a bit only when its stored value differs from the new one. Final plot properties
-- are identical (TOTAL_ key, every bit key, nil vs 0 included); verified offline in the game's own Lua VM.
--
-- Every HID caller looks the function up at call time as Utils.BinaryCompress(...), where Utils is the shared table
-- ExposedMembers.DLHD.Utils, so replacing the table entry is enough. Installed when this script loads (LoadOrder
-- above HID's scripts, so HID's function exists already) and checked again on LoadGameViewStateDone and
-- LoadScreenClose. Before installing, the HID function and the replacement are run side by side on a fake plot;
-- if the end states differ (HID changed BinaryCompress upstream), the replacement is NOT installed.
-- Without HID (no ExposedMembers.DLHD.Utils.BinaryCompress) the script does nothing.
--
-- Lua.log lines (cheap: counters only, one line per turn):
--   CIV6PERF_LUAFIX|v=1|ev=install|binarycompress=installed|orig=found|selftest=ok|when=load|maxexp=14|hid=2.2|...
--   CIV6PERF_LUAFIX|v=1|ev=turn|turn=80|calls=..|unchanged=..|writes=..|setprops=..|orig_setprops=..|flips=..|...
-- ===========================================================================

local VERSION = 1
local TAG = "CIV6PERF_LUAFIX|v=" .. VERSION .. "|"
local HID_MOD_ID = "521b8777-0977-4859-a5ee-3e411a732e5c"
local DEFAULT_KEY = 'HD_PLOT_BINARY_COMPRESS'

-- Keep HID's own diagnostic lines ("BinaryCompress start <n>" per changed call, "BinaryCompress <divisor> 1" per set
-- bit), same text as the original, so Lua.log looks the same as without this fix and log-reading measurement
-- scripts count the same lines. Set to false to drop them.
local KEEP_HID_PRINTS = true

-- Same expression as the original (BinaryCompress.lua:5), read at the same time (script load, after HID's).
local MAX_EXP = (GlobalParameters ~= nil and GlobalParameters.HD_BINARY_COMPRESS_MAX_EXP) or 0

local clock = (os ~= nil and os.clock) or nil

local function Log(s) print(TAG .. s) end

local function Turn()
  if Game == nil or Game.GetCurrentGameTurn == nil then return -1 end
  local ok, v = pcall(Game.GetCurrentGameTurn)
  if ok and type(v) == "number" then return v end
  return -1
end

-- ---------------------------------------------------------------------------
-- Per-turn counters (plain integer adds inside the hot path)
-- ---------------------------------------------------------------------------
local S
local function ResetCounters()
  S = { calls = 0, unchanged = 0, writes = 0, setprops = 0, orig_setprops = 0, flips = 0, orig_flips = 0,
        sec = 0, byOwner = {} }
end
ResetCounters()
local counting = true          -- false while the install self-test runs on fake plots

-- ---------------------------------------------------------------------------
-- The replacement. Signature, defaults, TOTAL_ early-out and clamp as in the original.
-- ---------------------------------------------------------------------------
local function BinaryCompressDiff(amount, plot, key)
  key = key or DEFAULT_KEY
  local total_key = 'TOTAL_' .. key
  if counting then S.calls = S.calls + 1 end

  local pre_total = plot:GetProperty(total_key) or 0
  if pre_total == amount then
    if counting then S.unchanged = S.unchanged + 1 end
    return
  end
  local t0 = (counting and clock ~= nil) and clock() or nil
  plot:SetProperty(total_key, amount)

  local num = math.min(amount, math.pow(2, MAX_EXP + 1) - 1)
  local loud = KEEP_HID_PRINTS and counting
  if loud then print('BinaryCompress start', num) end
  local setprops, flips, ones, kept = 1, 0, 0, 0
  for i = MAX_EXP, 0, -1 do
    local bitKey = key .. '_' .. i
    local divisor = math.pow(2, i)
    local bit = 0
    if num >= divisor then
      num = num % divisor
      bit = 1
    end
    local old = plot:GetProperty(bitKey)
    if old ~= bit then
      -- a bit never written before (nil) is still written once, so nil vs 0 ends as in the original
      plot:SetProperty(bitKey, bit)
      setprops = setprops + 1
      if (old == 1) ~= (bit == 1) then flips = flips + 1 end
    end
    if bit == 1 then
      ones = ones + 1
      if old == 1 then kept = kept + 1 end
      if loud then print('BinaryCompress', divisor, bit) end
    end
  end

  if counting then
    S.writes = S.writes + 1
    S.setprops = S.setprops + setprops
    S.orig_setprops = S.orig_setprops + 2 + MAX_EXP + ones   -- TOTAL_ + (MAX_EXP+1) zeros + set bits
    S.flips = S.flips + flips
    S.orig_flips = S.orig_flips + flips + 2 * kept           -- a kept 1 went 1 -> 0 -> 1 in the original
    if t0 ~= nil then S.sec = S.sec + (clock() - t0) end
    if plot.GetOwner ~= nil then
      local o = plot:GetOwner()
      if o ~= nil then S.byOwner[o] = (S.byOwner[o] or 0) + 1 end
    end
  end
end

-- ---------------------------------------------------------------------------
-- Self-test: HID's function vs the replacement on fake plots (catches an upstream change of BinaryCompress).
-- Costs about 30 Lua.log lines from the original's own print() once per load.
-- ---------------------------------------------------------------------------
local function FakePlot()
  local p = { props = {} }
  function p:GetProperty(k) return self.props[k] end
  function p:SetProperty(k, v) self.props[k] = v end
  return p
end

local function SameProps(a, b)
  for k, v in pairs(a.props) do if b.props[k] ~= v then return false, k end end
  for k, v in pairs(b.props) do if a.props[k] ~= v then return false, k end end
  return true
end

local function SelfTest(orig)
  local cases = {
    { key = 'CIV6PERF_LUAFIX_SELFTEST', seq = { 5, 6, 6, 0, math.pow(2, MAX_EXP + 1) + 5, 3 } },
    { key = nil, seq = { 5 } },                               -- default key
  }
  counting = false
  local ok, res, why = pcall(function()
    for _, c in ipairs(cases) do
      local po, pn = FakePlot(), FakePlot()
      for _, v in ipairs(c.seq) do
        orig(v, po, c.key)
        BinaryCompressDiff(v, pn, c.key)
        local same, k = SameProps(po, pn)
        if not same then return false, "mismatch_at=" .. tostring(v) .. "|key=" .. tostring(k) end
      end
    end
    return true
  end)
  counting = true
  if not ok then return false, "error=" .. tostring(res) end
  return res, why
end

-- ---------------------------------------------------------------------------
-- HID version (Modding API; may not exist in the gameplay context, then "na")
-- ---------------------------------------------------------------------------
local function HidVersion()
  if Modding == nil or Modding.GetActiveMods == nil then return "na" end
  local ok, v = pcall(function()
    for _, m in ipairs(Modding.GetActiveMods()) do
      if m.Id ~= nil and string.lower(m.Id) == HID_MOD_ID then
        local ver = m.Version
        if ver == nil and Modding.GetModInfo ~= nil and m.Handle ~= nil then
          local info = Modding.GetModInfo(m.Handle)
          ver = info and info.Version
        end
        return tostring(ver or "unknown")
      end
    end
    return "not_active"
  end)
  if ok then return v end
  return "err"
end

-- ---------------------------------------------------------------------------
-- Install / re-check
-- ---------------------------------------------------------------------------
local g_orig = nil         -- HID function we replaced
local g_rejected = nil     -- function that failed the self-test (not retested)
local g_skipLogged = false

local function TryInstall(when)
  local em = ExposedMembers
  local dl = em ~= nil and em.DLHD or nil
  local U = dl ~= nil and dl.Utils or nil
  local cur = U ~= nil and U.BinaryCompress or nil
  if cur == BinaryCompressDiff then
    if when ~= "load" then Log("ev=check|binarycompress=active|when=" .. when .. "|turn=" .. Turn()) end
    return
  end
  if type(cur) ~= "function" then
    if not g_skipLogged then
      g_skipLogged = true
      Log("ev=install|binarycompress=skipped|orig=" .. (U == nil and "no_hid_table" or "missing") .. "|when=" .. when)
    end
    return
  end
  if cur == g_rejected then return end
  local ok, why = SelfTest(cur)
  if not ok then
    g_rejected = cur
    Log("ev=install|binarycompress=not_installed|orig=found|selftest=fail|" .. tostring(why) .. "|when=" .. when
      .. "|hid=" .. HidVersion())
    return
  end
  local again = (g_orig ~= nil)
  g_orig = cur
  U.BinaryCompress = BinaryCompressDiff
  Log("ev=install|binarycompress=" .. (again and "reinstalled" or "installed") .. "|orig=found|selftest=ok|when="
    .. when .. "|turn=" .. Turn() .. "|maxexp=" .. tostring(MAX_EXP) .. "|hid=" .. HidVersion()
    .. "|hid_prints=" .. (KEEP_HID_PRINTS and "kept" or "dropped") .. "|clock=" .. tostring(clock ~= nil))
end

local function FlushTurn()
  local owners = {}
  for o, n in pairs(S.byOwner) do owners[#owners + 1] = { o, n } end
  table.sort(owners, function(a, b) if a[2] ~= b[2] then return a[2] > b[2] end return a[1] < b[1] end)
  local top = {}
  for i = 1, math.min(3, #owners) do top[i] = owners[i][1] .. ":" .. owners[i][2] end
  Log(string.format("ev=turn|turn=%d|calls=%d|unchanged=%d|writes=%d|setprops=%d|orig_setprops=%d|flips=%d|orig_flips=%d|ms=%.0f|top=%s|active=%s",
    Turn(), S.calls, S.unchanged, S.writes, S.setprops, S.orig_setprops, S.flips, S.orig_flips, S.sec * 1000,
    (#top > 0) and table.concat(top, ",") or "-", tostring(g_orig ~= nil)))
  ResetCounters()
end

local function AddHandler(tbl, name, fn)
  if tbl ~= nil and tbl[name] ~= nil then pcall(function() tbl[name].Add(fn) end) end
end

TryInstall("load")
-- Re-check once the game view is up (LoadGameViewStateDone fires for new games and loaded saves; HID itself
-- registers its PlayerTurnStarted handlers there). Without HID these only log nothing more and return.
AddHandler(Events, "LoadGameViewStateDone", function() TryInstall("LoadGameViewStateDone") end)
AddHandler(Events, "LoadScreenClose", function() TryInstall("LoadScreenClose") end)
-- Registered after HID's OnGameTurnEnded handlers (higher LoadOrder), so the turn-end BinaryCompress calls
-- (amenities, policies, governors, St. Basil's) are in the line of the turn that ends.
AddHandler(GameEvents, "OnGameTurnEnded", function()
  if g_orig ~= nil then FlushTurn() end
end)
