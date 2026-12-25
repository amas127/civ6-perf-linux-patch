#include "core/Config.h"
#include "core/HookMux.h"
#include "core/Logger.h"
#include "core/Module.h"
#include "core/Platform.h"
#include "core/TargetVerify.h"
#include "core/Telemetry.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <type_traits>
#include <vector>

using namespace civ6perf;

static void TestConfig() {
    const std::string ini =
        "\xEF\xBB\xBF"
        "; top comment\n"
        "[General]\n"
        "EnableGlobal = yes ; inline comment\n"
        "[Engine]\n"
        "Enable=1\n"
        "EOSThrottleMs = -1\n"
        "HybridPCoreAffinity = 2\n"
        "BadBool = maybe\n"
        "BadInt = 12x\n"
        "NoEqualsLine\n"
        "[MalformedSection\n";

    Config cfg = Config::Parse(ini);
    assert(cfg.HasSection("General"));
    assert(cfg.HasSection("engine"));
    assert(!cfg.HasSection("Missing"));
    assert(cfg.GetBool("general", "enableglobal", false) == true);
    assert(cfg.GetInt("Engine", "EOSThrottleMs", 250) == -1);
    assert(cfg.GetInt("Engine", "HybridPCoreAffinity", 1) == 2);

    std::string warn;
    assert(cfg.GetBool("Engine", "BadBool", true, &warn) == true);
    assert(!warn.empty());
    warn.clear();
    assert(cfg.GetInt64("Engine", "BadInt", 99, &warn) == 99);
    assert(!warn.empty());
    assert(cfg.warnings.size() == 2);
    printf("PASS: TestConfig\n");
}

static void TestConfigUpdate() {
    const std::string orig =
        "; Header comment\n"
        "[General]\n"
        "EnableGlobal=1 ; keep inline\n"
        "EnableGameCore=1\n"
        "\n"
        "[Engine]\n"
        "; Engine note\n"
        "Enable=1\n"
        "EOSThrottleMs=250\n";

    std::vector<Config::EntryUpdate> updates = {
        {"General", "EnableGlobal", "0"},
        {"Engine", "EOSThrottleMs", "500"},
        {"Engine", "HybridPCoreAffinity", "2"},
        {"Profiler", "Enable", "0"},
        {"Profiler", "LogEveryTurn", "0"},
    };

    const std::string updated = Config::UpdateText(orig, updates);
    assert(updated.find("; Header comment\n") != std::string::npos);
    assert(updated.find("; Engine note\n") != std::string::npos);
    assert(updated.find("EnableGlobal=0 ; keep inline\n") != std::string::npos);

    Config parsed = Config::Parse(updated);
    assert(parsed.GetBool("General", "EnableGlobal", true) == false);
    assert(parsed.GetBool("General", "EnableGameCore", false) == true);
    assert(parsed.GetBool("Engine", "Enable", false) == true);
    assert(parsed.GetInt("Engine", "EOSThrottleMs", 0) == 500);
    assert(parsed.GetInt("Engine", "HybridPCoreAffinity", 0) == 2);
    assert(parsed.GetBool("Profiler", "Enable", true) == false);
    assert(parsed.GetBool("Profiler", "LogEveryTurn", true) == false);
    printf("PASS: TestConfigUpdate\n");
}

static void TestTargetVerify() {
    uint8_t buf[64]{};
    for (size_t i = 0; i < sizeof(buf); ++i) buf[i] = static_cast<uint8_t>(i * 7 + 3);

    ImageView img{};
    img.base = reinterpret_cast<uintptr_t>(buf);
    img.size = sizeof(buf);

    const uint64_t h0 = Fnv1a64(buf + 4, 16);
    RangeRef refs[1] = { { "FnA", 4, 16, h0 } };
    std::string failed;
    assert(VerifyRanges(img, refs, 1, &failed) == true);
    assert(failed.empty());

    buf[10] ^= 0xFF;
    assert(VerifyRanges(img, refs, 1, &failed) == false);
    assert(failed.find("FnA") != std::string::npos);

    // Prologue classification: exact, E9 MinHook jump + NOP padding, mismatch
    const uint8_t origPro[12] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20, 0x33, 0xC0 };
    uint8_t livePro[12];
    memcpy(livePro, origPro, sizeof(origPro));
    assert(ClassifyPrologue(livePro, origPro, sizeof(origPro)) == EntryState::Match);

    livePro[0] = 0xE9; livePro[1] = 0x11; livePro[2] = 0x22; livePro[3] = 0x33; livePro[4] = 0x44;
    livePro[5] = 0x90;  // padding byte after jump
    assert(ClassifyPrologue(livePro, origPro, sizeof(origPro)) == EntryState::HookedByOther);

    livePro[11] = 0xFF;
    assert(ClassifyPrologue(livePro, origPro, sizeof(origPro)) == EntryState::Mismatch);

    // CheckRel32 & FindRel32CallTo
    uint8_t code[32]{};
    code[4] = 0xE8;
    const int32_t disp = 0x10;  // 4 + 5 + 0x10 = 0x19
    memcpy(code + 5, &disp, 4);
    ImageView codeImg{};
    codeImg.base = reinterpret_cast<uintptr_t>(code);
    codeImg.size = sizeof(code);
    assert(CheckRel32(codeImg, 4, 1, 5, 0x19) == true);
    assert(CheckRel32(codeImg, 4, 1, 5, 0x1A) == false);
    assert(FindRel32CallTo(code, sizeof(code), code + 0x19) == true);
    assert(FindRel32CallTo(code, sizeof(code), code + 0x1A) == false);
    printf("PASS: TestTargetVerify\n");
}

static int g_fakeInstallCalls = 0;
static bool FakeInstallHook(void* target, void* /*detour*/, void** original) {
    ++g_fakeInstallCalls;
    *original = reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(target) + 0x1000);
    return true;
}

static void TestHookMux() {
    HookMux mux;
    g_fakeInstallCalls = 0;
    mux.Init(&FakeInstallHook);

    int dummyA = 1, dummyB = 2;
    void* orig = nullptr;
    std::string reason;
    assert(mux.InstallExclusive(&dummyA, reinterpret_cast<void*>(0x100), &orig, "ModA", &reason) == true);
    assert(orig != nullptr);
    assert(mux.IsOwnedBy(&dummyA, "ModA"));
    // Second exclusive claim on same address inside host must be rejected cleanly
    assert(mux.InstallExclusive(&dummyA, reinterpret_cast<void*>(0x200), &orig, "ModB", &reason) == false);
    assert(reason.find("ModA") != std::string::npos);

    // Shared hook multiplexer + priority-ordered Close observers
    void* closeOrig = nullptr;
    assert(mux.EnsureSharedHook(&dummyB, reinterpret_cast<void*>(0x300), &closeOrig, "Close") == true);
    assert(mux.EnsureSharedHook(&dummyB, reinterpret_cast<void*>(0x300), &closeOrig, "Close") == true);
    assert(g_fakeInstallCalls == 2);  // installed only once for shared target!

    std::vector<int> order;
    HookMux::CloseObserver obsLate{};
    obsLate.owner = "Late";
    obsLate.priority = 50;
    obsLate.userCtx = &order;
    obsLate.preClose = [](void*, void* u) -> uint32_t {
        static_cast<std::vector<int>*>(u)->push_back(2);
        return 0;
    };
    HookMux::CloseObserver obsEarly{};
    obsEarly.owner = "Early";
    obsEarly.priority = 10;
    obsEarly.userCtx = &order;
    obsEarly.preClose = [](void*, void* u) -> uint32_t {
        static_cast<std::vector<int>*>(u)->push_back(1);
        return 7;
    };
    mux.AddCloseObserver(obsLate);
    mux.AddCloseObserver(obsEarly);
    assert(mux.DispatchPreClose(nullptr) == 7);
    assert(order.size() == 2 && order[0] == 1 && order[1] == 2);

    mux.RemoveCloseObservers("Early");
    order.clear();
    assert(mux.DispatchPreClose(nullptr) == 0);
    assert(order.size() == 1 && order[0] == 2);

    // Process-exit emergency bypass must silence observers lock-free.
    mux.DisableAllObservers();
    order.clear();
    assert(mux.DispatchPreClose(nullptr) == 0);
    mux.DispatchPostClose(nullptr, 0, 0);
    assert(order.empty());
    printf("PASS: TestHookMux\n");
}

static void ProbeHybrid13900HX(int out[4], int leaf, int /*subleaf*/, int cpu) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (leaf == 0) {
        out[0] = 0x20;
        return;
    }
    if (leaf == 0x1A) {
        // CPUs 0..15 = P-cores (0x40), CPUs 16..31 = E-cores (0x20)
        out[0] = (cpu < 16) ? (0x40 << 24) : (0x20 << 24);
    }
}

static void ProbeUniformCpu(int out[4], int leaf, int /*subleaf*/, int /*cpu*/) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (leaf == 0) out[0] = 0x20;
    if (leaf == 0x1A) out[0] = (0x40 << 24);
}

static void ProbeNoLeaf1A(int out[4], int leaf, int /*subleaf*/, int /*cpu*/) {
    out[0] = out[1] = out[2] = out[3] = 0;
    if (leaf == 0) out[0] = 0x16;
}

static void TestHybridTopology() {
    int p = 0, e = 0;
    const uint64_t mask = DetectHybridPCoreMask(0xFFFFFFFFull, &p, &e, &ProbeHybrid13900HX);
    assert(p == 16 && e == 16);
    assert(mask == 0x0000FFFFull);

    // Uniform CPU -> returns 0 (no pinning)
    assert(DetectHybridPCoreMask(0xFFFFull, &p, &e, &ProbeUniformCpu) == 0);
    assert(p == 16 && e == 0);

    // Older CPU without leaf 0x1A -> returns 0
    assert(DetectHybridPCoreMask(0xFFFFull, &p, &e, &ProbeNoLeaf1A) == 0);

    // Restricted process affinity with < 4 P-cores -> fail-safe returns 0
    assert(DetectHybridPCoreMask(0x00030003ull, &p, &e, &ProbeHybrid13900HX) == 0);
    assert(p == 2 && e == 2);
    printf("PASS: TestHybridTopology\n");
}

static void TestStripedCounters() {
    StripedCounters<3, 16> sc;
    sc.Reset();
    sc.AddBatch3(0, 10, 1, 200, 2, 1);
    sc.Add(0, 5);
    assert(sc.Peek(0) == 15);
    assert(sc.Peek(1) == 200);
    assert(sc.Peek(2) == 1);
    int64_t out[3]{};
    assert(sc.Drain(out) == true);
    assert(out[0] == 15 && out[1] == 200 && out[2] == 1);
    assert(sc.Drain(out) == false);
    printf("PASS: TestStripedCounters\n");
}

static void TestPodPlotBatch() {
    static_assert(std::is_trivially_destructible_v<PodPlotBatch<32>>,
                  "PodPlotBatch must be trivially destructible for DLL unload safety");
    StripedCounters<3, 16> sc;
    sc.Reset();
    PodPlotBatch<32> b{};

    // 31 calls -> still buffered locally (0 atomic flushes yet)
    for (int i = 0; i < 31; ++i) {
        b.Record(1, 10, (i % 2) == 0, 100, sc, 0, 1, 2);
    }
    assert(sc.Peek(0) == 0);
    // 32nd call triggers batch flush
    b.Record(1, 10, false, 100, sc, 0, 1, 2);
    assert(sc.Peek(0) == 32);
    assert(sc.Peek(1) == 3200);
    assert(sc.Peek(2) == 16);

    // 5 calls on turn 10, then 1 call on turn 11 -> turn change flushes the 5 calls
    for (int i = 0; i < 5; ++i) b.Record(1, 10, true, 50, sc, 0, 1, 2);
    assert(sc.Peek(0) == 32);
    b.Record(1, 11, false, 70, sc, 0, 1, 2);
    assert(sc.Peek(0) == 37);
    assert(sc.Peek(1) == 3450);
    assert(sc.Peek(2) == 21);

    // Explicit flush flushes the pending turn-11 call
    b.Flush(sc, 0, 1, 2);
    assert(sc.Peek(0) == 38);
    assert(sc.Peek(1) == 3520);

    // Generation bump resets stale local state cleanly
    b.Record(1, 11, true, 10, sc, 0, 1, 2);
    sc.Reset();
    b.Record(2, 1, false, 20, sc, 0, 1, 2);
    b.Flush(sc, 0, 1, 2);
    assert(sc.Peek(0) == 1 && sc.Peek(1) == 20 && sc.Peek(2) == 0);
    printf("PASS: TestPodPlotBatch\n");
}

static void TestLogger() {
    const std::string path = "/tmp/civ6perf_test_logger.log";
    Logger log;
    log.Open(path, nullptr, /*truncate=*/true);
    log.FileLine("banner-1");
    log.Close();

    // Append mode preserves prior lines
    log.Open(path, nullptr, /*truncate=*/false);
    std::vector<std::thread> threads;
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&log, t]() {
            for (int i = 0; i < 25; ++i) {
                log.ModuleFileLine("Test", "t=%d i=%d", t, i);
            }
        });
    }
    for (auto& th : threads) th.join();
    log.Close();

    std::ifstream in(path);
    int lines = 0;
    bool hasBanner = false;
    std::string line;
    while (std::getline(in, line)) {
        ++lines;
        if (line == "banner-1") hasBanner = true;
    }
    assert(hasBanner && lines == 101);

    // Truncate mode resets file cleanly
    log.Open(path, nullptr, /*truncate=*/true);
    log.FileLine("fresh");
    log.Close();
    std::ifstream in2(path);
    lines = 0;
    while (std::getline(in2, line)) ++lines;
    assert(lines == 1);
    std::remove(path.c_str());
    printf("PASS: TestLogger\n");
}

int main() {
    TestConfig();
    TestConfigUpdate();
    TestTargetVerify();
    TestHookMux();
    TestHybridTopology();
    TestStripedCounters();
    TestPodPlotBatch();
    TestLogger();
    printf("ALL core tests PASSED!\n");
    return 0;
}
