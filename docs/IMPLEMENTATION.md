# Implementation Guide

Architecture, concurrency protocols, invariants, and design trade-offs for
`mlvlib`.

| Doc | Role |
|-----|------|
| [API.md](API.md) | Public contracts, signatures, and quick reference |
| This file | Internal algorithms, invariants, and design rationale |
| [SpinLock Analysis](deepdive/SpinLock_Analysis.md) | Historical correctness deep dive + 3-state redesign notes |
| [README](../README.md) | Layout, build types, and tests |

---

## Table of contents

- [Component map](#component-map)
- [SpinLock (Drepper 3-state futex protocol)](#spinlock-drepper-3-state-futex-protocol)
- [NullLock](#nulllock)
- [lock_traits](#lock_traits)
- [LifetimeObserver](#lifetimeobserver)
- [Helpers](#helpers)
- [Debugging & sanitizers](#debugging--sanitizers)

---

## Component map

| Header | Primary role |
|--------|--------------|
| `mlvlib/spinlock.hpp` | Hybrid TTAS + pause/yield + native 32-bit futex mutex (`SpinLock`) |
| `mlvlib/null_lock.hpp` | Zero-overhead no-op lock for single-threaded builds (`NullLock`) |
| `mlvlib/lock_traits.hpp` | C++20 lock concepts (`BasicLockable`, `Lockable`), `lock_traits<L>`, `assert_lock_held()` |
| `mlvlib/lifetimeobserver.hpp` | Intrusive strong/weak liveness control block (`LifetimeObserver`) |
| `mlvlib/helper.hpp` | Print/debug-print shims, `runtime_assert`, binary size literals, cache-line helpers |

`mlvlib` is header-only (C++20 minimum, tested through C++26) with no external
runtime dependencies beyond the C++ standard library.

---

## SpinLock (Drepper 3-state futex protocol)

`mlvlib::SpinLock` (`mlvlib/spinlock.hpp`) is a 4-byte (in `NDEBUG`) hybrid
lock optimized for **short critical sections** that degrades gracefully to OS
parking under sustained contention or oversubscription.

### Why 32-bit `std::atomic<std::uint32_t>` instead of 1-byte `std::atomic_flag`

The original `SpinLock` used a 1-byte `std::atomic_flag` and called
`lock_flag.notify_one()` unconditionally in `unlock()`. Multi-threaded
benchmarking on Linux with GCC 14 `libstdc++` uncovered two severe bottlenecks:

1. **Global proxy waiter-pool serialization:** Linux `futex(2)` operates on
   32-bit aligned words. For 1-byte atomics (`std::atomic_flag`), `libstdc++`
   (`<bits/atomic_wait.h>`) cannot wait on the object address directly; instead,
   `notify_one()` hashes `(uintptr_t(addr) >> 2) % 16` into a 16-entry global
   proxy waiter table and executes `__atomic_fetch_add(&__w[key]._M_ver, 1,
   __ATOMIC_SEQ_CST)` on every unlock. Disjoint cache-line-aligned locks
   (`alignas(64)` at offset 0) all hash to bucket `0`, serializing cores across
   unrelated locks (~30 ns/op flat across 4–8 cores).
2. **Timer-slack stalls in `sleep_for(ns)`:** `std::this_thread::sleep_for(1..16ns)`
   in the old backoff path lowered to Linux `nanosleep`, incurring ~50 µs kernel
   timer slack under real contention.

Using `std::atomic<std::uint32_t>` matches the native wait word width on Linux
(`futex`), macOS (`ulock` / `os_sync_wait_on_address`), FreeBSD (`_umtx_op`),
and Windows (`WaitOnAddress`), allowing direct per-address waits without proxy
table hashing on platforms whose C++ standard library enables 32-bit native
sync. Even where the standard library still uses a global contention table for
32-bit `wait()`/`notify_one()` (notably Apple `libc++` on macOS, see
[Platform notes](#platform-notes-linux-x86-64-vs-macos-apple-silicon) below),
tracking `kContended` lets uncontended `unlock()` skip `notify_one()` entirely.

### Protocol: Ulrich Drepper's "Futexes Are Tricky" (Algorithm 3)

The blocking/wakeup state machine follows Algorithm 3 ("Mutex, Take 3") from
Ulrich Drepper, *"Futexes Are Tricky"* (2005), using three states encoded in a
single 32-bit atomic word `state_`:

| Value | Name | Meaning |
|------:|------|---------|
| `0` | `kUnlocked` | Free |
| `1` | `kLocked` | Held; no waiters are known to be parked in `wait()` |
| `2` | `kContended` | Held; one or more waiters may be parked in `wait()` |

#### State transitions

- **`lock()` fast path:** Single inline `state_.compare_exchange_strong(0 -> 1, acquire, relaxed)`.
  - Succeeds in one atomic RMW when uncontended.
  - Preserves `kContended (2)` if already set (unlike `exchange(1)`), falling
    through to out-of-line `lock_contended()`.
- **`try_lock()`:** Single inline `state_.compare_exchange_strong(0 -> 1, acquire, relaxed)`.
  - Avoids an extra load+branch on the overwhelmingly uncontended fast path
    (e.g., sharded allocator shard acquisition), while never overwriting `2`.
- **`unlock()`:** Single `prev = state_.exchange(kUnlocked, release)`.
  - If `prev == kLocked (1)`: returns immediately (**zero `notify_one()`, zero
    syscall, zero shared waiter-table traffic**).
  - If `prev == kContended (2)`: calls `state_.notify_one()` to wake one parked
    waiter.
  - Using `exchange(0)` rather than `load()` + `store(0)` is required so a
    concurrent contender promoting `1 -> 2` cannot be clobbered before `unlock()`
    observes `2`.
- **`lock_contended()` (3 phases, out-of-line `noinline`):**
  1. **Phase 1 — Exponential pause TTAS spin:** Spins `1, 2, 4, 8, 16, 32`
     iterations of `detail::cpu_pause()` (`__builtin_ia32_pause` / `_mm_pause` /
     ARM `yield`), checking `state_.load(relaxed)` after each burst. Breaks
     immediately if `state_ == kContended` (stopping pointless spinning once
     threads are already parked), or attempts `CAS(0 -> 1, acquire)` if `0`.
  2. **Phase 2 — Single yield:** If `state_ != kContended`, calls
     `std::this_thread::yield()` once and retries `CAS(0 -> 1, acquire)`. Lets
     a preempted lock holder finish before escalating to kernel parking.
  3. **Phase 3 — Drepper parking loop:**
     ```cpp
     while (state_.exchange(kContended, std::memory_order_acquire) != kUnlocked)
     {
         state_.wait(kContended, std::memory_order_relaxed);
     }
     ```

### Correctness invariants (why no wakeups can be lost)

**Why Phase 3 must acquire with `exchange(kContended)` instead of `CAS(0 -> 1)`:**

Consider Thread A holding the lock (`state_ == 2`) while **both** Thread B and
Thread C are parked in `state_.wait(2)`:
1. Thread A calls `unlock()`: `exchange(0)` sees `2` and calls `notify_one()`,
   waking only Thread B (Thread C remains parked).
2. If Thread B acquired with `0 -> 1`, Thread B's later `unlock()` would observe
   `1`, skip `notify_one()`, and leave Thread C deadlocked forever (Drepper's
   "Take 2" bug).
3. Because Phase 3 acquires via `exchange(2)`, Thread B enters its critical
   section with `state_ == 2`. When Thread B unlocks, `exchange(0)` sees `2` and
   wakes Thread C. Thread C acquires with `2`, unlocks with one final no-op
   `notify_one()`, and `state_` returns cleanly to `0` so subsequent uncontended
   callers resume `0 <-> 1`.

**Why concurrent `try_lock()` or Phase-1 spin steals remain deadlock-free:**

If Thread D steals `0 -> 1` while Thread B is waking from `wait(2)`:
- If D unlocks (`1 -> 0`) before B executes `exchange(2)`, B sees `0`, acquires
  with `state_ = 2`, and wakes C on unlock.
- If B executes `exchange(2)` while D still holds `1`, B atomically promotes
  `1 -> 2` and re-enters `wait(2)`. When D later unlocks, `exchange(0)` observes
  `2` and wakes a parked waiter.

**Global invariant:** Whenever at least one thread is parked in `wait(2)`,
either `state_ == 2` or at least one woken thread is runnable and guaranteed to
execute `exchange(2)` before returning from `lock()`.

### Memory ordering & TSan

- Acquisition (`compare_exchange_*` / `exchange` returning `kUnlocked`) uses
  `std::memory_order_acquire`; release (`exchange(kUnlocked)`) uses
  `std::memory_order_release`.
- Spin loads and `state_.wait(kContended, std::memory_order_relaxed)` use
  `relaxed` because synchronization is established strictly by the acquire RMW
  that actually claims the lock.
- Explicit `TSAN_ANNOTATE_HAPPENS_BEFORE(this)` (before `exchange(0)`) and
  `TSAN_ANNOTATE_HAPPENS_AFTER(this)` (after successful acquire) mirror the
  lock edges for ThreadSanitizer.
- Non-`NDEBUG` builds store a relaxed `std::atomic<std::thread::id> owner_` to
  catch unlock-without-hold and unlock-by-non-owner via `assert`, and expose
  `debug_is_locked()` / `debug_is_owned_by_current_thread()`. Release builds
  omit `owner_` (`sizeof(SpinLock) == 4`).

### Platform notes (Linux x86-64 vs macOS Apple Silicon)

Verified on both Linux x86-64 (Clang 20, GCC 14 `libstdc++`) and macOS ARM64
(Apple M3 Max, 12P+4E cores, `hw.cachelinesize = 128`, macOS 27.2.1, Apple
Clang 21 `libc++`, `-std=c++26 -O3 -DNDEBUG`). The same portable 4-byte 3-state
implementation performs well on both platforms without platform-specific
divergence:

- **Apple `libc++` contention table (`_LIBCPP_AVAILABILITY_HAS_NEW_SYNC == 0`):**
  In Apple's macOS `libc++` ABI, `__cxx_contention_t` is 64-bit (`int64_t`), so
  both 1-byte `std::atomic_flag` and 4-byte `std::atomic<std::uint32_t>`
  dispatch `wait()`/`notify_one()` through `libc++`'s 256-entry global
  contention table (`__cxx_atomic_notify_one` / `__libcpp_atomic_wait`, with
  ~4 µs of userspace polling before kernel `ulock_wait`), whereas
  `std::atomic<std::int64_t>` uses direct 64-bit `ulock`.
  - **Why the 3-state redesign still wins decisively on macOS:** The old
    `atomic_flag` lock called `notify_one()` unconditionally on every
    `unlock()`, paying dylib + global-table cache-line traffic on 100% of
    uncontended unlocks — and if *any* unrelated thread in the process was
    parked on `std::atomic::wait()` (e.g., `std::barrier`), colliding locks
    triggered a kernel `__ulock_wake` syscall on every uncontended `unlock()`
    (`~280 ns` ST, `>1,000 ns/op` at 16T). Skipping `notify_one()` when
    `prev != kContended` eliminates both pathologies completely (`1.87 ns/op`
    uncontended ST / `1.83 ns` MT-proc on M3 Max: 2.22× faster than the old
    design, 2.66× faster than `std::mutex` [`4.97 ns`, 64 B, no single-thread
    elision on macOS], and at parity with `os_unfair_lock` [`1.95 ns`, 4 B]).
  - **Why `state_` stays 4 bytes (`uint32_t`) instead of 8 bytes (`int64_t`):**
    Testing an 8-byte `int64_t` variant on M3 Max only improved 4T–12T
    single-lock short critical sections (where two 6-core P-clusters contend on
    one word), tied on uncontended, 16T–32T short CS, medium CS, and sharded
    `try_lock()` hopping, slightly worsened 16T–32T fairness, and doubled
    `sizeof(SpinLock)` to 8 bytes. Keeping 4 bytes preserves native word-width
    parity with Linux `futex`, Windows `WaitOnAddress`, and Darwin
    `os_unfair_lock`, and automatically gains direct 32-bit `ulock` if Apple
    enables `_LIBCPP_AVAILABILITY_HAS_NEW_SYNC` in a future SDK.
- **ARM64 `cpu_pause()` (`yield` vs `isb`) and Phase 2 `std::this_thread::yield()`:**
  - On Apple M3 Max, `yield` outperforms `isb` across 8T–32T contended
    short/medium critical sections and sharded `try_lock()` hopping: `isb`
    flushes the pipeline (~10–15 ns), prolonging cross-cluster Phase 1 spinning
    instead of transitioning cleanly to `sched_yield()` and `wait()`.
  - Phase 2 `std::this_thread::yield()` is critical for oversubscription
    fairness on Apple Silicon: omitting it caused 549×–620× `max/min`
    starvation at 32T short CS and 85×–111× at 32T medium CS, whereas the
    3-phase protocol bounds 32T fairness to ~3.7×–4.4× while still beating
    `std::mutex` and `os_unfair_lock` on medium critical sections (~330 ns).
- **Cache-line padding for callers (128 B on Apple Silicon vs 64 B on x86-64):**
  `SpinLock` is intentionally unpadded (`4 B`) so compact structs pay minimal
  overhead. Callers storing independent `SpinLock`s per shard or table slot
  should space them with `mlvlib::hardware_destructive_interference_size`
  (exposed as `mlvlib::cache_line_aligned<T>`) — **128 bytes on Apple Silicon**
  (`hw.cachelinesize = 128`), with a stable **64-byte** constant elsewhere
  (we deliberately avoid `std::hardware_destructive_interference_size` in the
  public header: GCC's `-Werror=interference-size` rejects it as ABI-unstable
  under varying `-mtune`/`-mcpu`, and many libcs still advertise 64 on Apple
  Silicon anyway). On M3 Max, `alignas(64)` packs two 4-byte locks per
  128-byte cache line and incurs 2.25×–4.09× false sharing on disjoint MT
  (`0.25–0.22 ns/op` at 8T–16T with `alignas(128)` vs `1.02–0.58 ns/op` with
  `alignas(64)`) and 2.17×–2.59× on 8-shard `try_lock()` hopping
  (`1.58–1.40 ns/op` at 16T–32T with `alignas(128)` vs `3.41–3.63 ns/op` with
  `alignas(64)`).

---

## NullLock

`mlvlib::NullLock` (`mlvlib/null_lock.hpp`) satisfies `Lockable` for
single-threaded or externally serialized code:

- **Release (`NDEBUG`):** Empty class (`std::is_empty_v<NullLock> == true`),
  occupying 0 bytes when declared with `MLVLIB_NO_UNIQUE_ADDRESS`. All methods
  compile to no-ops (`try_lock()` returns `true`).
- **Debug (`!NDEBUG`):** Tracks owning `std::thread::id` (plain non-atomic, as
  `NullLock` is non-thread-safe) to abort on re-entrant `lock()`,
  unlock-without-hold, or unlock-by-non-owner, and provides the same debug
  introspection methods as `SpinLock`.
- Intentionally emits **no** TSan annotations so accidental concurrent use under
  `BUILD_TYPE=threadsan` is surfaced as a real data race.

---

## lock_traits

`mlvlib/lock_traits.hpp` decouples generic data structures (e.g., `spallocator::Slab`)
from concrete lock types via C++20 concepts (`BasicLockable`, `Lockable`,
`DebugIntrospectableLock`) and `lock_traits<Lock>`:

- Third-party `BasicLockable` types automatically inherit safe defaults
  (`is_thread_safe = true`, `supports_try_lock = Lockable<L>`,
  `has_debug_introspection = DebugIntrospectableLock<L>`).
- `std::mutex`, `SpinLock`, and `NullLock` provide explicit specializations for
  diagnostic `name` and (for `NullLock`) `is_thread_safe = false` / `is_noop = true`.
- `assert_lock_held(lock)` checks `debug_is_owned_by_current_thread()` in
  `!NDEBUG` when supported and compiles away otherwise.
- `MLVLIB_NO_UNIQUE_ADDRESS` abstracts `[[no_unique_address]]` vs MSVC's
  `[[msvc::no_unique_address]]`.

---

## LifetimeObserver

`mlvlib/lifetimeobserver.hpp` implements a `shared_ptr`/`weak_ptr`-inspired
control block (`ControlBlock` holding atomic `owner_count` and `observer_count`)
for intrusive liveness checks:

- `isAlive()` performs an `acquire` load of `owner_count > 0`, synchronizing
  with the `release` decrement that destroys the last owner.
- Counter operations are race-free, but `isAlive() == true` is a snapshot —
  cross-thread callbacks must serialize `isAlive()` + object access under the
  same mutex/strand that guards destruction.

---

## Helpers

`mlvlib/helper.hpp` provides:
- `print` / `println` (C++23 `std::print` when available, otherwise `std::format`
  fallback).
- `debug_print` / `debug_println` macros that skip argument evaluation unless
  both `VDEBUG` is defined and `NDEBUG` is not.
- `runtime_assert` (debug-only abort with `std::source_location`).
- Binary size user-defined literals (`_KB`, `_MB`, `_GB`).
- `hardware_destructive_interference_size` and `cache_line_aligned<T>` for
  spacing independently contended objects (128 B on Apple Silicon; otherwise a
  stable 64 B — not `std::hardware_destructive_interference_size`, which GCC
  rejects in public ABIs under `-Werror=interference-size`).

---

## Debugging & sanitizers

`mlvlib` tests run under mutually exclusive sanitizer profiles in `Makefile`:
- `BUILD_TYPE=addrsan`: ASan + UBSan (`-DDEBUG -O0 -g`), plus LSan on Linux
  (LSan is automatically skipped on macOS where Apple Clang does not support
  `-fsanitize=leak`).
- `BUILD_TYPE=threadsan`: TSan (`-DDEBUG -O0 -g`, UBSan disabled for TSan
  compatibility); `SpinLockTest.MultiWaiterWakeupChainAndTryLockSteal` exercises
  the 3-state `kContended` wakeup chain under concurrent `try_lock()` steals.
- `BUILD_TYPE=release`: `-DNDEBUG -O3`, guarding release-only layout invariants
  (`sizeof(SpinLock) == sizeof(std::uint32_t)`, `std::is_empty_v<NullLock>`).
  `make coverage` selects `gcov` (GCC), `llvm-cov` (Linux/Homebrew Clang), or
  `xcrun llvm-cov` (macOS Apple Clang).
