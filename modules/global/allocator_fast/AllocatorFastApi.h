#pragma once

// Lightweight cross-module hook so EngineModule's TBB worker detour can inform
// mimalloc that the current thread belongs to a long-lived threadpool.

namespace civ6perf::allocator_fast {

bool IsAllocatorFastActive() noexcept;
void NotifyThreadpoolWorker() noexcept;

}  // namespace civ6perf::allocator_fast
