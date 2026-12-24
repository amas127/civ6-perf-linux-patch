#include "modules/global/fts_fast/FtsBatchState.h"

#include <cstdio>

using namespace civ6perf::fts_fast;

static int g_failures = 0;

#define CHECK(cond, msg)                                                       \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, msg); \
            ++g_failures;                                                      \
        }                                                                      \
    } while (0)

struct FakeDb {
    bool inTxn = false;
    bool failBegin = false;
    bool failCommit = false;
    int begins = 0;
    int commits = 0;
};

static bool FakeBegin(void* p) {
    auto* db = static_cast<FakeDb*>(p);
    if (db->failBegin || db->inTxn) return false;
    db->inTxn = true;
    ++db->begins;
    return true;
}

static bool FakeCommit(void* p) {
    auto* db = static_cast<FakeDb*>(p);
    if (db->failCommit || !db->inTxn) return false;
    db->inTxn = false;
    ++db->commits;
    return true;
}

static void TestBasicBatchAndFlush() {
    FakeDb db;
    FtsBatchState st(100);

    for (int i = 0; i < 50; ++i) {
        CHECK(st.BeforeInsert(&db, FakeBegin, FakeCommit), "insert batched");
    }
    CHECK(db.inTxn, "transaction open after 50 inserts");
    CHECK(db.begins == 1 && db.commits == 0, "1 begin, 0 commits so far");
    CHECK(st.Pending() == 50, "50 pending inserts");

    const uint64_t flushed = st.Flush(FakeCommit);
    CHECK(flushed == 50, "flush returned 50");
    CHECK(!db.inTxn, "transaction committed on flush");
    CHECK(db.begins == 1 && db.commits == 1, "1 begin, 1 commit");
    CHECK(st.Flush(FakeCommit) == 0, "second flush is a no-op");
}

static void TestMaxBatchRollover() {
    FakeDb db;
    FtsBatchState st(10);

    for (int i = 0; i < 25; ++i) {
        CHECK(st.BeforeInsert(&db, FakeBegin, FakeCommit), "insert batched");
    }
    // 10 -> rollover (commit 1, begin 2), 20 -> rollover (commit 2, begin 3), 25 -> pending 5
    CHECK(db.begins == 3 && db.commits == 2, "expected 3 begins and 2 commits after 25 inserts with max=10");
    CHECK(st.Pending() == 5, "5 pending");
    CHECK(st.Flush(FakeCommit) == 5, "flush final 5");
    CHECK(db.commits == 3 && !db.inTxn, "all 3 batches committed");
}

static void TestConnectionSwitchAndFailureSafety() {
    FakeDb db1, db2;
    FtsBatchState st(100);

    CHECK(st.BeforeInsert(&db1, FakeBegin, FakeCommit), "db1 insert");
    CHECK(db1.inTxn && !db2.inTxn, "db1 open");
    CHECK(st.BeforeInsert(&db2, FakeBegin, FakeCommit), "switch to db2 flushes db1");
    CHECK(!db1.inTxn && db1.commits == 1 && db2.inTxn, "db1 committed before db2 opened");
    CHECK(st.Flush(FakeCommit) == 1, "flush db2");

    // If Begin fails (e.g., already in transaction externally), state stays clean and never issues bogus COMMIT.
    db1.failBegin = true;
    CHECK(!st.BeforeInsert(&db1, FakeBegin, FakeCommit), "failed begin returns false");
    CHECK(st.ActiveConn() == nullptr && st.Pending() == 0, "no dangling active conn on begin failure");
    CHECK(st.Stats().beginFailures == 1, "beginFailure recorded");
    CHECK(st.Flush(FakeCommit) == 0, "flush after begin failure does nothing");
    CHECK(db1.commits == 1, "no spurious commit issued");
}

int main() {
    TestBasicBatchAndFlush();
    TestMaxBatchRollover();
    TestConnectionSwitchAndFailureSafety();

    if (g_failures == 0) {
        std::printf("PASS: test_fts_fast (all FtsBatchState tests passed)\n");
        return 0;
    }
    std::fprintf(stderr, "FAILED: %d check(s)\n", g_failures);
    return 1;
}
