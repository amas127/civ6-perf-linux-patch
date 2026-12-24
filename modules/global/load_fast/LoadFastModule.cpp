// LoadFastModule - Save-load content loading accelerator (DX11 + DX12).
//
// Filters non-active languages out of <LocalizedText> XML buffers before Database::XMLSerializer::Load
// parses and inserts them into the Localization SQLite database.
//
// In Civilization VI, DLC translation files (e.g. Expansion2_Translations_Text.xml, 19.4 MB, 75,493 rows)
// contain all 12 languages and are re-parsed into SQLite on every save load, even though Civ 6 only uses
// the active display language + en_US fallback during a session (changing language requires restarting
// the game). Filtering non-active language rows reduces 182,748 rows -> ~30,458 rows (6x smaller),
// cutting both LocalizedText XML loading (~2.36 s) and Localization StringDictionary caching (~0.40 s)
// with 100% identical StringDictionary lookup results and zero gameplay/save impact.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "core/Module.h"
#include "core/Telemetry.h"
#include "LoadFastTargets.h"
#include "LocalizedTextFilter.h"

#include <cstdio>
#include <cstring>
#include <string>

namespace civ6perf::load_fast {

namespace {

typedef bool(__fastcall* FnLocLoadXml)(void* self, void* fileInfo);
typedef int(__fastcall* FnXmlSerializerLoad)(void* self, const char* filename, const char* xmlBuf, size_t len);
typedef const void*(__fastcall* FnGetCurrentLanguage)();
typedef const char*(__fastcall* FnLanguageGetType)(const void* lang);

static constexpr const char* kMod = "LoadFast";

static Logger* g_log = nullptr;
static FnLocLoadXml g_origLocLoadXml = nullptr;
static FnXmlSerializerLoad g_origXmlSerializerLoad = nullptr;
static FnGetCurrentLanguage g_getCurrentLanguage = nullptr;
static FnLanguageGetType g_languageGetType = nullptr;

static bool g_cfgEnable = true;
static bool g_cfgFilterLocalizedText = true;
static char g_cfgExtraLangs[128] = {};

static volatile LONG g_active = 0;

// Burst telemetry (protected by SRWLOCK; zero background threads, zero atexit).
static SRWLOCK g_statsLock = SRWLOCK_INIT;
static int64_t g_burstStartTick = 0;
static int64_t g_burstLastTick = 0;
static uint64_t g_burstFilesSeen = 0;
static uint64_t g_burstFilesFiltered = 0;
static uint64_t g_burstRowsKept = 0;
static uint64_t g_burstRowsSkipped = 0;
static uint64_t g_burstBytesIn = 0;
static uint64_t g_burstBytesOut = 0;
static int64_t g_burstFilterTicks = 0;
static int64_t g_burstXmlLoadTicks = 0;
static char g_lastLangLogged[32] = {};

static thread_local int t_inLocLoadXml = 0;

static void BuildAllowedLanguages(AllowedLanguages& allowed, char* activeOut, size_t activeOutCap) {
    allowed.Clear();
    allowed.Add("en_US");

    if (activeOut && activeOutCap > 0) activeOut[0] = '\0';

    if (g_getCurrentLanguage && g_languageGetType) {
        const void* langObj = g_getCurrentLanguage();
        if (langObj) {
            const char* langType = g_languageGetType(langObj);
            if (langType && langType[0] != '\0') {
                allowed.Add(langType);
                if (activeOut && activeOutCap > 0) {
                    snprintf(activeOut, activeOutCap, "%s", langType);
                }
            }
        }
    }

    // Parse optional comma-separated ExtraLanguages from INI.
    const char* p = g_cfgExtraLangs;
    while (p && *p) {
        const char* comma = std::strchr(p, ',');
        const size_t n = comma ? static_cast<size_t>(comma - p) : std::strlen(p);
        if (n > 0) allowed.Add(std::string_view(p, n));
        p = comma ? (comma + 1) : nullptr;
    }
}

static void FlushBurstLocked(int64_t now) {
    if (g_burstFilesSeen == 0 || !g_log) return;
    const double wallMs = Clock::ToMs(g_burstLastTick - g_burstStartTick);
    const double filterMs = Clock::ToMs(g_burstFilterTicks);
    const double parseMs = Clock::ToMs(g_burstXmlLoadTicks);
    g_log->ModuleFileLine(
        kMod,
        "LocalizedText burst (lang=%s): %llu/%llu files filtered, skipped %llu rows (kept %llu), %.2f MiB -> %.2f MiB (filter %.1f ms, parse %.1f ms, span %.1f ms)",
        g_lastLangLogged[0] ? g_lastLangLogged : "unknown",
        static_cast<unsigned long long>(g_burstFilesFiltered),
        static_cast<unsigned long long>(g_burstFilesSeen),
        static_cast<unsigned long long>(g_burstRowsSkipped),
        static_cast<unsigned long long>(g_burstRowsKept),
        static_cast<double>(g_burstBytesIn) / (1024.0 * 1024.0),
        static_cast<double>(g_burstBytesOut) / (1024.0 * 1024.0),
        filterMs, parseMs, wallMs);
    g_burstStartTick = now;
    g_burstLastTick = now;
    g_burstFilesSeen = 0;
    g_burstFilesFiltered = 0;
    g_burstRowsKept = 0;
    g_burstRowsSkipped = 0;
    g_burstBytesIn = 0;
    g_burstBytesOut = 0;
    g_burstFilterTicks = 0;
    g_burstXmlLoadTicks = 0;
}

static void RecordStats(const char* activeLang, bool filtered, const FilterStats& st,
                        int64_t filterTicks, int64_t xmlTicks) {
    const int64_t now = Clock::Now();
    AcquireSRWLockExclusive(&g_statsLock);
    // If more than 2 seconds elapsed since previous LocalizedText XML, flush previous burst first.
    if (g_burstFilesSeen > 0 && Clock::ToMs(now - g_burstLastTick) > 2000.0) {
        FlushBurstLocked(now);
    }
    if (g_burstFilesSeen == 0) {
        g_burstStartTick = now;
    }
    g_burstLastTick = now;
    ++g_burstFilesSeen;
    if (filtered) ++g_burstFilesFiltered;
    g_burstRowsKept += st.rowsKept;
    g_burstRowsSkipped += st.rowsSkipped;
    g_burstBytesIn += st.bytesIn;
    g_burstBytesOut += st.bytesOut;
    g_burstFilterTicks += filterTicks;
    g_burstXmlLoadTicks += xmlTicks;
    if (activeLang && activeLang[0]) {
        snprintf(g_lastLangLogged, sizeof g_lastLangLogged, "%s", activeLang);
    }
    ReleaseSRWLockExclusive(&g_statsLock);
}

static bool __fastcall Detour_LocLoadXml(void* self, void* fileInfo) {
    ++t_inLocLoadXml;
    const bool ok = g_origLocLoadXml(self, fileInfo);
    --t_inLocLoadXml;
    return ok;
}

static int __fastcall Detour_XmlSerializerLoad(void* self, const char* filename, const char* xmlBuf, size_t len) {
    if (t_inLocLoadXml <= 0 || !g_active || !g_cfgFilterLocalizedText || !xmlBuf) {
        return g_origXmlSerializerLoad(self, filename, xmlBuf, len);
    }

    char activeLang[32] = {};
    AllowedLanguages allowed;
    BuildAllowedLanguages(allowed, activeLang, sizeof activeLang);

    // Fail-closed: if we couldn't resolve the active display language from Localization DLL,
    // never risk filtering out the active language — pass through untouched.
    if (activeLang[0] == '\0') {
        return g_origXmlSerializerLoad(self, filename, xmlBuf, len);
    }

    const size_t inLen = (len == ~static_cast<size_t>(0)) ? std::strlen(xmlBuf) : len;
    const int64_t t0 = Clock::Now();
    std::string filtered;
    FilterStats st{};
    const bool didFilter = FilterLocalizedTextXml(std::string_view(xmlBuf, inLen), allowed, filtered, &st);
    const int64_t t1 = Clock::Now();

    int rc = 0;
    if (didFilter) {
        const size_t passLen = (len == ~static_cast<size_t>(0)) ? len : filtered.size();
        rc = g_origXmlSerializerLoad(self, filename, filtered.c_str(), passLen);
    } else {
        st.bytesIn = inLen;
        st.bytesOut = inLen;
        rc = g_origXmlSerializerLoad(self, filename, xmlBuf, len);
    }
    const int64_t t2 = Clock::Now();

    RecordStats(activeLang, didFilter, st, t1 - t0, t2 - t1);
    return rc;
}

class LoadFastModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "LocalizedText active-language XML filter (skips unused languages during content load)";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 60; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgFilterLocalizedText = cfg.GetBool(kMod, "FilterLocalizedText", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        std::string extra = cfg.GetString(kMod, "ExtraLanguages", "");
        snprintf(g_cfgExtraLangs, sizeof g_cfgExtraLangs, "%s", extra.c_str());
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        const bool dx12 = ctx.image.isDx12;
        const RangeRef* ranges = dx12 ? kTargetsDX12 : kTargetsDX11;
        const size_t count = dx12 ? std::size(kTargetsDX12) : std::size(kTargetsDX11);
        if (!VerifyRanges(ctx.image, ranges, count, &failReason)) {
            return false;
        }
        HMODULE hLoc = GetModuleHandleW(kLocalizationDllName);
        if (!hLoc) {
            failReason = "Localization_FinalRelease.dll not loaded";
            return false;
        }
        g_getCurrentLanguage = reinterpret_cast<FnGetCurrentLanguage>(
            GetProcAddress(hLoc, kGetCurrentLanguageExport));
        g_languageGetType = reinterpret_cast<FnLanguageGetType>(
            GetProcAddress(hLoc, kLanguageGetTypeExport));
        if (!g_getCurrentLanguage || !g_languageGetType) {
            failReason = "Localization_FinalRelease.dll language exports missing";
            return false;
        }
        return true;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        const bool dx12 = ctx.image.isDx12;
        const uint32_t rLoc = dx12 ? kR_LocLoadXml_DX12 : kR_LocLoadXml_DX11;
        const uint32_t rXml = dx12 ? kR_XmlSerializer_DX12 : kR_XmlSerializer_DX11;

        std::string reason;
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(rLoc),
                reinterpret_cast<void*>(&Detour_LocLoadXml),
                reinterpret_cast<void**>(&g_origLocLoadXml),
                kMod, &reason)) {
            detail = reason.empty() ? "Loc_LoadXML hook failed" : reason;
            return ModuleStatus::Yielded;
        }
        if (!ctx.mux->InstallExclusive(
                ctx.image.MutPtr(rXml),
                reinterpret_cast<void*>(&Detour_XmlSerializerLoad),
                reinterpret_cast<void**>(&g_origXmlSerializerLoad),
                kMod, &reason)) {
            detail = reason.empty() ? "XMLSerializer_Load hook failed" : reason;
            return ModuleStatus::Yielded;
        }

        InterlockedExchange(&g_active, 1);

        char activeLang[32] = {};
        AllowedLanguages allowed;
        BuildAllowedLanguages(allowed, activeLang, sizeof activeLang);

        char buf[192];
        snprintf(buf, sizeof buf, "LocalizedText filter=%s (lang=%s, keep=%zu langs)",
                 g_cfgFilterLocalizedText ? "on" : "off",
                 activeLang[0] ? activeLang : "pending",
                 allowed.count);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_active, 0);
        AcquireSRWLockExclusive(&g_statsLock);
        FlushBurstLocked(Clock::Now());
        ReleaseSRWLockExclusive(&g_statsLock);
    }

    void OnProcessExit() noexcept override {
        InterlockedExchange(&g_active, 0);
    }
};

REGISTER_GLOBAL_PERF_MODULE(LoadFastModule);

}  // namespace
}  // namespace civ6perf::load_fast
