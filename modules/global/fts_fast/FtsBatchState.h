#pragma once

#include <cstddef>
#include <cstdint>

namespace civ6perf::fts_fast {

struct FtsBatchStats {
    uint64_t totalInserts = 0;
    uint64_t batchedInserts = 0;
    uint64_t txnsStarted = 0;
    uint64_t txnsCommitted = 0;
    uint64_t beginFailures = 0;
    uint64_t commitFailures = 0;
    uint64_t vtableSkips = 0;
};

// Pure state machine for lazy SQLite transaction batching on FullTextSearch::AddData.
// Caller must serialize access (e.g. via SRWLOCK).
class FtsBatchState {
public:
    explicit FtsBatchState(uint64_t maxBatch = 4096) : maxBatch_(maxBatch > 0 ? maxBatch : 4096) {}

    void SetMaxBatch(uint64_t maxBatch) {
        maxBatch_ = maxBatch > 0 ? maxBatch : 4096;
    }

    template <typename BeginFn, typename CommitFn>
    bool BeforeInsert(void* conn, BeginFn&& beginFn, CommitFn&& commitFn) {
        ++stats_.totalInserts;
        if (!conn) return false;

        if (activeConn_ && activeConn_ != conn) {
            Flush(commitFn);
        }

        if (activeConn_ == conn && pending_ >= maxBatch_) {
            Flush(commitFn);
        }

        if (!activeConn_) {
            if (!beginFn(conn)) {
                ++stats_.beginFailures;
                return false;
            }
            activeConn_ = conn;
            pending_ = 0;
            ++stats_.txnsStarted;
        }

        ++pending_;
        ++stats_.batchedInserts;
        return true;
    }

    template <typename CommitFn>
    uint64_t Flush(CommitFn&& commitFn) {
        if (!activeConn_) return 0;
        void* conn = activeConn_;
        const uint64_t count = pending_;
        activeConn_ = nullptr;
        pending_ = 0;
        if (commitFn(conn)) {
            ++stats_.txnsCommitted;
        } else {
            ++stats_.commitFailures;
        }
        return count;
    }

    void RecordVtableSkip() { ++stats_.vtableSkips; }

    void* ActiveConn() const { return activeConn_; }
    uint64_t Pending() const { return pending_; }
    const FtsBatchStats& Stats() const { return stats_; }

private:
    void* activeConn_ = nullptr;
    uint64_t pending_ = 0;
    uint64_t maxBatch_ = 4096;
    FtsBatchStats stats_{};
};

}  // namespace civ6perf::fts_fast
