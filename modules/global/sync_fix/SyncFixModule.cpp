// SyncFixModule - O(1) FlatKeyMap side index for FGameSyncManager::Register / Unregister.
// Eliminates O(N^2) single-bucket hash-chain walks during save loads and late-game turns
// without altering a single byte of Civ 6's underlying eastl::hash_map or allocator behavior.

#ifndef CIV6_PLUGIN_GLOBAL
#define CIV6_PLUGIN_GLOBAL
#endif
#include "HookAPI.h"
#include "../../../core/Module.h"
#include "../../../core/Telemetry.h"
#include "SyncFixCore.h"
#include "SyncFixTargets.h"

#include <process.h>
#include <cstdio>
#include <string>

namespace civ6perf::syncfix {

namespace {

typedef bool(__fastcall* FnRegister)(void* manager, void* archive);
typedef void(__fastcall* FnUnregister)(void* manager, void* archive);

static Logger* g_log = nullptr;
static FnRegister g_origRegister = nullptr;
static FnUnregister g_origUnregister = nullptr;
static Helpers g_h{};
static const void* g_vtable = nullptr;

static CRITICAL_SECTION g_cs;
static bool g_csReady = false;
static Index g_index;
static volatile LONG g_fast = 0;

static bool g_cfgEnable = true;
static int64_t g_cfgVerify = 0;
static bool g_cfgAudit = true;
static int64_t g_cfgBurstGapMs = 2000;

static int64_t g_verifyLeft = 0;
static int64_t g_mismatchLines = 0;
static Burst g_burst{};
static Burst g_total{};
static int64_t g_burstNo = 0;
static bool g_auditPending = false;
static double g_nsPerStep = 0.0;

static HANDLE g_flushThread = nullptr;
static HANDLE g_stopEvent = nullptr;

static constexpr const char* kMod = "SyncFix";

static void Disable(const char* why) {
    if (InterlockedExchange(&g_fast, 0) == 1 && g_log) {
        g_log->ModuleSay(kMod, "fast path OFF for session: %s (falling back to vanilla)", why);
    }
    g_index.Invalidate();
}

static void AddBurst(const Burst& d) {
    Burst* rows[2] = { &g_burst, &g_total };
    for (Burst* r : rows) {
        r->regCalls += d.regCalls;
        r->regInserted += d.regInserted;
        r->regAlready += d.regAlready;
        r->regOriginal += d.regOriginal;
        r->unregCalls += d.unregCalls;
        r->unregErased += d.unregErased;
        r->unregOriginal += d.unregOriginal;
        r->rehashes += d.rehashes;
        r->rebuilds += d.rebuilds;
        r->verified += d.verified;
        r->mismatches += d.mismatches;
        r->insChainSum += d.insChainSum;
        r->delChainSum += d.delChainSum;
        r->delPosSum += d.delPosSum;
        r->delPosCount += d.delPosCount;
        r->ticks += d.ticks;
        if (!r->firstQpc) r->firstQpc = d.firstQpc;
        r->lastQpc = d.lastQpc;
        if (d.maxChainSeen > r->maxChainSeen) r->maxChainSeen = d.maxChainSeen;
    }
}

static void WriteBurstLine(const char* label, int64_t no, const Burst& b) {
    if (!g_log) return;
    uint32_t longest = 0, longestBucket = 0;
    size_t nonEmpty = 0;
    if (g_index.Valid()) g_index.ChainStats(&longest, &longestBucket, &nonEmpty);
    const double delSteps = b.delPosCount
                                ? 2.0 * static_cast<double>(b.delPosSum) * static_cast<double>(b.unregErased) /
                                      static_cast<double>(b.delPosCount)
                                : static_cast<double>(b.delChainSum);
    const double steps = 3.0 * static_cast<double>(b.insChainSum) + delSteps;
    char est[96] = "n/a (no audit yet)";
    if (g_nsPerStep > 0.0) snprintf(est, sizeof est, "%.1f s at %.2f ns/step", steps * g_nsPerStep * 1e-9, g_nsPerStep);
    g_log->ModuleFileLine(
        kMod,
        "%s %lld: %.1f s wall; register=%lld (inserted %lld, already %lld, orig %lld) unregister=%lld "
        "(erased %lld, orig %lld); table %u entries; longest chain %u (bucket %u), %zu non-empty, max %u; "
        "rehash %lld, rebuild %lld, verified %lld, mismatch %lld; hook %.1f ms; avoided ~%.3g steps -> ~%s",
        label, static_cast<long long>(no), Clock::ToMs(b.lastQpc - b.firstQpc) / 1000.0,
        static_cast<long long>(b.regCalls), static_cast<long long>(b.regInserted),
        static_cast<long long>(b.regAlready), static_cast<long long>(b.regOriginal),
        static_cast<long long>(b.unregCalls), static_cast<long long>(b.unregErased),
        static_cast<long long>(b.unregOriginal),
        g_index.Valid() ? static_cast<unsigned>(g_index.Size()) : 0u,
        longest, longestBucket, nonEmpty, b.maxChainSeen,
        static_cast<long long>(b.rehashes), static_cast<long long>(b.rebuilds),
        static_cast<long long>(b.verified), static_cast<long long>(b.mismatches),
        Clock::ToMs(b.ticks), steps, est);
}

static void FlushBurstLocked() {
    if (!g_burst.Any()) return;
    WriteBurstLine("burst", ++g_burstNo, g_burst);
    g_burst = Burst{};
    g_auditPending = g_cfgAudit;
}

static unsigned __stdcall FlushThreadProc(void*) {
    while (g_stopEvent && WaitForSingleObject(g_stopEvent, 500) == WAIT_TIMEOUT) {
        if (!g_csReady) continue;
        EnterCriticalSection(&g_cs);
        if (g_burst.Any() && Clock::ToMs(Clock::Now() - g_burst.lastQpc) >= static_cast<double>(g_cfgBurstGapMs)) {
            FlushBurstLocked();
        }
        LeaveCriticalSection(&g_cs);
    }
    return 0;
}

static bool EnsureIndex(Table* t, Burst* d) {
    if (g_index.Matches(t)) return true;
    const bool hadIndex = g_index.Valid();
    std::string why;
    if (!g_index.Rebuild(t, &why)) {
        Disable(("table inconsistent: " + why).c_str());
        return false;
    }
    ++d->rebuilds;
    if (g_log && (hadIndex || g_total.regCalls + g_total.unregCalls > 0)) {
        g_log->ModuleFileLine(kMod, "index rebuilt (%u entries, %u buckets)%s",
                              t->nElements, t->nBuckets, hadIndex ? " [external modification]" : "");
    }
    return true;
}

static void RunAudit(Table* t) {
    g_auditPending = false;
    if (!g_fast || !g_index.Valid()) return;
    const int64_t a0 = Clock::Now();
    std::string why;
    if (!g_index.Audit(t, &why)) {
        if (g_log) g_log->ModuleSay(kMod, "AUDIT MISMATCH: %s", why.c_str());
        Disable("audit mismatch");
        return;
    }
    const int64_t a1 = Clock::Now();
    uint32_t longest = 0, lb = 0;
    size_t nonEmpty = 0;
    g_index.ChainStats(&longest, &lb, &nonEmpty);
    double ns = 0.0;
    if (longest >= 2000 && lb < t->nBuckets) {
        const int64_t w0 = Clock::Now();
        volatile uint64_t sink = 0;
        uint32_t n = 0;
        for (Node* x = t->buckets[lb]; x; x = x->next, ++n) sink = sink + x->key;
        const int64_t w1 = Clock::Now();
        if (n) ns = Clock::ToNs(w1 - w0) / static_cast<double>(n);
        if (ns > 0.0) g_nsPerStep = ns;
    }
    if (g_log) {
        g_log->ModuleFileLine(kMod, "audit ok: %u entries, %u buckets, longest chain %u (%.2f ns/step), %.1f ms",
                              t->nElements, t->nBuckets, longest, ns, Clock::ToMs(a1 - a0));
    }
}

static void BurstStart(int64_t now, Table* t) {
    if (g_burst.Any() && Clock::ToMs(now - g_burst.lastQpc) >= static_cast<double>(g_cfgBurstGapMs)) {
        FlushBurstLocked();
    }
    if (g_auditPending) RunAudit(t);
}

static void Mismatch(const char* what, uint64_t key, Burst* d) {
    ++d->mismatches;
    if (++g_mismatchLines <= 20 && g_log) {
        g_log->ModuleSay(kMod, "VERIFY MISMATCH (%s) id=0x%016llx", what, static_cast<unsigned long long>(key));
    }
    Disable("verify mismatch");
}

static bool VerifyBefore(Table* t, uint64_t key, void* archive, bool isRegister, Burst* d) {
    if (g_verifyLeft <= 0) return true;
    if (--g_verifyLeft == 0 && g_log) {
        g_log->ModuleSay(kMod, "Verify quota completed (mismatches=%lld)",
                         static_cast<long long>(g_total.mismatches + d->mismatches));
    }
    ++d->verified;
    Node* pred = nullptr;
    uint32_t pos = 0;
    Node* v = VanillaFind(t, key, &pred, &pos);
    const Index::Entry* e = g_index.Find(key);
    if ((v != nullptr) != (e != nullptr) || (v && (e->node != v || e->prev != pred))) {
        Mismatch(isRegister ? "register lookup" : "unregister lookup", key, d);
        return false;
    }
    if (!isRegister && v && v->value == archive) {
        d->delPosSum += pos;
        ++d->delPosCount;
    }
    return true;
}

static bool VerifyAfterInsert(Table* t, uint64_t key, uint32_t countBefore, Burst* d) {
    const uint32_t b = static_cast<uint32_t>(key) % t->nBuckets;
    Node* head = t->buckets[b];
    if (!head || head->key != key || t->nElements != countBefore + 1 || !g_index.Matches(t)) {
        Mismatch("after insert", key, d);
        return false;
    }
    return true;
}

static bool __fastcall Detour_Register(void* manager, void* archive) {
    if (!g_fast || !archive || *static_cast<void* const*>(manager) != g_vtable) {
        return g_origRegister(manager, archive);
    }
    const uint64_t key = *reinterpret_cast<const uint64_t*>(static_cast<char*>(archive) + kOffArchiveId);
    if (key == 0) return g_origRegister(manager, archive);

    Table* t = reinterpret_cast<Table*>(static_cast<char*>(manager) + kOffTableInManager);
    EnterCriticalSection(&g_cs);
    const int64_t t0 = Clock::Now();
    BurstStart(t0, t);
    Burst d{};
    d.regCalls = 1;
    bool ret = false, done = false;
    try {
        if (g_fast && EnsureIndex(t, &d) && VerifyBefore(t, key, archive, true, &d)) {
            const uint32_t countBefore = t->nElements;
            OpInfo info{};
            Op op = g_index.Register(t, key, archive, g_h, &ret, &info);
            if (op == Op::Inconsistent) {
                std::string why;
                if (g_index.Rebuild(t, &why)) {
                    ++d.rebuilds;
                    if (g_log) g_log->ModuleFileLine(kMod, "index inconsistent at register id=0x%016llx - rebuilt",
                                                     static_cast<unsigned long long>(key));
                    info = OpInfo{};
                    op = g_index.Register(t, key, archive, g_h, &ret, &info);
                } else {
                    Disable(("table inconsistent: " + why).c_str());
                }
                if (op == Op::Inconsistent) {
                    Disable("index inconsistent after rebuild");
                    op = Op::Slow;
                }
            }
            if (op == Op::Done) {
                done = true;
                if (info.inserted) {
                    ++d.regInserted;
                    d.insChainSum += info.chainBefore;
                    if (info.chainBefore > d.maxChainSeen) d.maxChainSeen = info.chainBefore;
                    if (info.rehashed) ++d.rehashes;
                    if (!g_index.Valid()) Disable(("index lost after insert: " + g_index.LastError()).c_str());
                    else if (d.verified) VerifyAfterInsert(t, key, countBefore, &d);
                } else {
                    ++d.regAlready;
                }
            }
        }
    } catch (...) {
        Disable("out of memory in side index");
    }
    if (!done) {
        ret = g_origRegister(manager, archive);
        ++d.regOriginal;
        if (g_fast && !g_index.Matches(t)) {
            try { EnsureIndex(t, &d); } catch (...) { Disable("out of memory in side index"); }
        }
    }
    const int64_t t1 = Clock::Now();
    d.ticks = t1 - t0;
    d.firstQpc = t0;
    d.lastQpc = t1;
    AddBurst(d);
    LeaveCriticalSection(&g_cs);
    return ret;
}

static void __fastcall Detour_Unregister(void* manager, void* archive) {
    if (!g_fast || !archive || *static_cast<void* const*>(manager) != g_vtable ||
        *(static_cast<const uint8_t*>(archive) + kOffArchiveFlag) == 0) {
        g_origUnregister(manager, archive);
        return;
    }
    const uint64_t key = *reinterpret_cast<const uint64_t*>(static_cast<char*>(archive) + kOffArchiveId);
    if (key == 0) {
        g_origUnregister(manager, archive);
        return;
    }
    Table* t = reinterpret_cast<Table*>(static_cast<char*>(manager) + kOffTableInManager);
    EnterCriticalSection(&g_cs);
    const int64_t t0 = Clock::Now();
    BurstStart(t0, t);
    Burst d{};
    d.unregCalls = 1;
    bool done = false;
    try {
        if (g_fast && EnsureIndex(t, &d) && VerifyBefore(t, key, archive, false, &d)) {
            OpInfo info{};
            Op op = g_index.Unregister(t, key, archive, g_h, &info);
            if (op == Op::Inconsistent) {
                std::string why;
                if (g_index.Rebuild(t, &why)) {
                    ++d.rebuilds;
                    if (g_log) g_log->ModuleFileLine(kMod, "index inconsistent at unregister id=0x%016llx - rebuilt",
                                                     static_cast<unsigned long long>(key));
                    info = OpInfo{};
                    op = g_index.Unregister(t, key, archive, g_h, &info);
                } else {
                    Disable(("table inconsistent: " + why).c_str());
                }
                if (op == Op::Inconsistent) {
                    Disable("index inconsistent after rebuild");
                    op = Op::Slow;
                }
            }
            if (op == Op::Done) {
                done = true;
                ++d.unregErased;
                d.delChainSum += info.chainBefore;
                if (info.chainBefore > d.maxChainSeen) d.maxChainSeen = info.chainBefore;
            }
        }
    } catch (...) {
        Disable("out of memory in side index");
    }
    if (!done) {
        g_origUnregister(manager, archive);
        ++d.unregOriginal;
        if (g_fast && !g_index.Matches(t)) {
            try { EnsureIndex(t, &d); } catch (...) { Disable("out of memory in side index"); }
        }
    }
    const int64_t t1 = Clock::Now();
    d.ticks = t1 - t0;
    d.firstQpc = t0;
    d.lastQpc = t1;
    AddBurst(d);
    LeaveCriticalSection(&g_cs);
}

class SyncFixModule final : public IPerfModule {
public:
    const char* Name() const override { return kMod; }
    const char* Description() const override {
        return "O(1) FlatKeyMap side index for FGameSyncManager::Register/Unregister";
    }
    ModuleDomain Domain() const override { return ModuleDomain::Global; }
    int Priority() const override { return 10; }

    void LoadConfig(const Config& cfg, Logger& log) override {
        std::string w;
        g_cfgEnable = cfg.GetBool(kMod, "Enable", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgVerify = cfg.GetInt64(kMod, "Verify", 0, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgVerify < 0) g_cfgVerify = 0;
        g_cfgAudit = cfg.GetBool(kMod, "Audit", true, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        g_cfgBurstGapMs = cfg.GetInt64(kMod, "BurstGapMs", 2000, &w);
        if (!w.empty()) { log.ModuleSay(kMod, "config warning: %s", w.c_str()); w.clear(); }
        if (g_cfgBurstGapMs < 100) g_cfgBurstGapMs = 100;
    }

    bool IsEnabled() const override { return g_cfgEnable; }

    bool VerifyTargets(const ModuleContext& ctx, std::string& failReason) override {
        tg_ = ctx.image.isDx12 ? &kTargetsDX12 : ctx.image.isDx11 ? &kTargetsDX11 : nullptr;
        if (!tg_) {
            failReason = "unknown executable";
            return false;
        }
        bool ok = VerifyRanges(ctx.image, tg_->r, kRangeCount, &failReason);
        const auto* vt = reinterpret_cast<const uintptr_t*>(ctx.image.Ptr(tg_->vtable, 16));
        if (!vt || vt[0] != ctx.image.base + tg_->r[kR_Register].rva ||
            vt[1] != ctx.image.base + tg_->r[kR_Unregister].rva) {
            failReason += (failReason.empty() ? "" : ", ") + std::string("FGameSyncManager vtable slots 0/1");
            ok = false;
        }
        return ok;
    }

    ModuleStatus Install(ModuleContext& ctx, std::string& detail) override {
        g_log = ctx.log;
        const RangeRef* r = tg_->r;
        g_h.getRehash = reinterpret_cast<FnGetRehash>(ctx.image.base + r[kR_GetRehashRequired].rva);
        g_h.alloc     = reinterpret_cast<FnAlloc>(ctx.image.base + r[kR_Alloc].rva);
        g_h.rehash    = reinterpret_cast<FnRehash>(ctx.image.base + r[kR_DoRehash].rva);
        g_h.free      = reinterpret_cast<FnFree>(ctx.image.base + r[kR_Free].rva);
        g_vtable      = reinterpret_cast<const void*>(ctx.image.base + tg_->vtable);

        if (!g_csReady) {
            InitializeCriticalSectionAndSpinCount(&g_cs, 4000);
            g_csReady = true;
        }
        g_verifyLeft = g_cfgVerify;
        g_auditPending = false;

        std::string reason;
        const bool regOk = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(r[kR_Register].rva),
            reinterpret_cast<void*>(&Detour_Register),
            reinterpret_cast<void**>(&g_origRegister), kMod, &reason);
        if (!regOk) {
            detail = "yielded Register (" + reason + ")";
            return ModuleStatus::Yielded;
        }
        const bool unregOk = ctx.mux->InstallExclusive(
            ctx.image.MutPtr(r[kR_Unregister].rva),
            reinterpret_cast<void*>(&Detour_Unregister),
            reinterpret_cast<void**>(&g_origUnregister), kMod, &reason);
        if (!unregOk) {
            detail = "yielded Unregister (" + reason + ")";
            return ModuleStatus::Yielded;
        }

        InterlockedExchange(&g_fast, 1);
        g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (g_stopEvent) {
            g_flushThread = reinterpret_cast<HANDLE>(_beginthreadex(nullptr, 0, &FlushThreadProc, nullptr, 0, nullptr));
            if (g_flushThread) SetThreadPriority(g_flushThread, THREAD_PRIORITY_BELOW_NORMAL);
        }

        char buf[160];
        snprintf(buf, sizeof buf, "FlatKeyMap active (%d ranges, Verify=%lld, Audit=%d)",
                 static_cast<int>(kRangeCount), static_cast<long long>(g_cfgVerify), g_cfgAudit ? 1 : 0);
        detail = buf;
        return ModuleStatus::Active;
    }

    void Shutdown(ModuleContext& /*ctx*/) override {
        InterlockedExchange(&g_fast, 0);
        if (g_stopEvent) SetEvent(g_stopEvent);
        if (g_flushThread) {
            WaitForSingleObject(g_flushThread, 1500);
            CloseHandle(g_flushThread);
            g_flushThread = nullptr;
        }
        if (g_stopEvent) {
            CloseHandle(g_stopEvent);
            g_stopEvent = nullptr;
        }
        if (g_csReady) {
            EnterCriticalSection(&g_cs);
            FlushBurstLocked();
            if (g_total.Any()) WriteBurstLine("session total", 0, g_total);
            LeaveCriticalSection(&g_cs);
        }
    }

private:
    const ExeTargets* tg_ = nullptr;
};

REGISTER_GLOBAL_PERF_MODULE(SyncFixModule);

}  // namespace
}  // namespace civ6perf::syncfix
