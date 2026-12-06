/*
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Copyright (c) 2025-2026, Michael VanLoon
 * All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions are met:
 *
 * 1. Redistributions of source code must retain the above copyright notice, this
 *    list of conditions and the following disclaimer.
 *
 * 2. Redistributions in binary form must reproduce the above copyright notice,
 *    this list of conditions and the following disclaimer in the documentation
 *    and/or other materials provided with the distribution.
 *
 * 3. Neither the name of the copyright holder nor the names of its
 *    contributors may be used to endorse or promote products derived from
 *    this software without specific prior written permission.
 *
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS"
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE
 * DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE
 * FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL
 * DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR
 * SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
 * CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY,
 * OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#ifndef MLVLIB_SPINLOCK_HPP_
#define MLVLIB_SPINLOCK_HPP_

#include <atomic>
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86) || defined(_M_ARM64) || defined(_M_ARM))
#  include <intrin.h>
#endif

#include "lock_traits.hpp"


// ThreadSanitizer annotations for custom synchronization primitives
// These tell TSan about happens-before relationships in our SpinLock.
// GCC defines __SANITIZE_THREAD__; Clang uses __has_feature(thread_sanitizer).
#ifdef __SANITIZE_THREAD__
  #define TSAN_ENABLED 1
// #elifdef is C++23; keep #elif defined for C++20 Validation cells.
#elif defined(__has_feature) // NOLINT(readability-use-concise-preprocessor-directives)
  #if __has_feature(thread_sanitizer)
    #define TSAN_ENABLED 1
  #endif
#endif

#ifdef TSAN_ENABLED
extern "C" {
    void __tsan_acquire(void *addr);
    void __tsan_release(void *addr);
}
#define TSAN_ANNOTATE_HAPPENS_BEFORE(addr) __tsan_release(addr)
#define TSAN_ANNOTATE_HAPPENS_AFTER(addr)  __tsan_acquire(addr)
#else
#define TSAN_ANNOTATE_HAPPENS_BEFORE(addr)
#define TSAN_ANNOTATE_HAPPENS_AFTER(addr)
#endif


namespace mlvlib
{

namespace detail
{
    inline void cpu_pause() noexcept;
} // namespace detail


// Three-state hybrid TTAS spinlock backed by native 32-bit atomic::wait().
//
// Blocking/wakeup protocol follows Ulrich Drepper, "Futexes Are Tricky" (2005),
// Algorithm 3 ("Mutex, Take 3"); see docs/IMPLEMENTATION.md for the full
// state-machine proof and invariants.
//
// States:
//   kUnlocked  (0) — free
//   kLocked    (1) — held, no sleeping waiters
//   kContended (2) — held, one or more waiters may be blocked in wait()
//
// Using std::atomic<std::uint32_t> (native futex / WaitOnAddress / ulock word
// width) avoids GCC libstdc++'s 16-entry global proxy waiter pool used for
// 1-byte std::atomic_flag, and tracking kContended lets uncontended unlock()
// skip notify_one() completely.
class SpinLock
{
public:
    SpinLock() = default;
    ~SpinLock() = default;

    void lock();
    bool try_lock();
    void unlock();

#ifndef NDEBUG
    // Debug-only introspection (TSan-clean via relaxed atomics).
    [[nodiscard]] bool debug_is_locked() const noexcept;
    [[nodiscard]] bool debug_is_owned_by_current_thread() const noexcept;
#endif

private: // constants
    static constexpr std::uint32_t kUnlocked  = 0;
    static constexpr std::uint32_t kLocked    = 1;
    static constexpr std::uint32_t kContended = 2;

private: // methods
    SpinLock(const SpinLock&) = delete;
    SpinLock& operator=(const SpinLock&) = delete;
    SpinLock(SpinLock&&) = delete;
    SpinLock& operator=(SpinLock&&) = delete;

    // Debug-only owner tracking: catch unlock-by-non-owner / double-unlock.
    // Release builds omit these members and checks (state-only SpinLock).
    void mark_locked();
    void mark_unlocked();

    // Contended TTAS + pause + native futex wait. Kept out of lock()'s hot
    // path so uncontended acquire stays a single inline 0 -> 1 CAS.
    void lock_contended();

private: // data members
    std::atomic<std::uint32_t> state_{kUnlocked};
#ifndef NDEBUG
    std::atomic<std::thread::id> owner_{};
#endif
};


inline void detail::cpu_pause() noexcept
{
#if (defined(__GNUC__) || defined(__clang__)) && (defined(__x86_64__) || defined(__i386__))
    __builtin_ia32_pause();
#elif defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif (defined(__GNUC__) || defined(__clang__)) && (defined(__aarch64__) || defined(__arm__))
    asm volatile("yield" ::: "memory");
#elif defined(_MSC_VER) && (defined(_M_ARM64) || defined(_M_ARM))
    __yield();
#else
    std::this_thread::yield();
#endif
}


inline void SpinLock::lock()
{
    // Uncontended fast path: single 0 -> 1 CAS; preserves kContended if set.
    std::uint32_t expected = kUnlocked;
    if (state_.compare_exchange_strong(
            expected, kLocked, std::memory_order_acquire, std::memory_order_relaxed)) [[likely]]
    {
        TSAN_ANNOTATE_HAPPENS_AFTER(this);
        mark_locked();
        return;
    }
    lock_contended();
}


#if defined(__GNUC__) || defined(__clang__)
__attribute__((noinline))
#endif
inline void SpinLock::lock_contended()
{
    // Phase 1: Exponentially backed-off user-space TTAS spin (1, 2, 4, 8, 16, 32
    // CPU pauses) while no waiters are parked (state_ != kContended). Staggering
    // pause lengths reduces simultaneous CAS collisions under high contention
    // while keeping short critical sections in user space.
    for (int pauses = 1; pauses <= 32; pauses <<= 1)
    {
        for (int p = 0; p < pauses; ++p)
        {
            detail::cpu_pause();
        }
        const std::uint32_t cur = state_.load(std::memory_order_relaxed);
        if (cur == kContended)
        {
            break;
        }
        if (cur == kUnlocked)
        {
            std::uint32_t expected = kUnlocked;
            if (state_.compare_exchange_weak(
                    expected, kLocked, std::memory_order_acquire, std::memory_order_relaxed))
            {
                TSAN_ANNOTATE_HAPPENS_AFTER(this);
                mark_locked();
                return;
            }
        }
    }

    // Phase 2: Yield once before escalating to kContended / futex wait so a
    // preempted lock holder can finish without forcing every contender into
    // kernel sleep/wake cycles.
    if (state_.load(std::memory_order_relaxed) != kContended)
    {
        std::this_thread::yield();
        std::uint32_t expected = kUnlocked;
        if (state_.compare_exchange_weak(
                expected, kLocked, std::memory_order_acquire, std::memory_order_relaxed))
        {
            TSAN_ANNOTATE_HAPPENS_AFTER(this);
            mark_locked();
            return;
        }
    }

    // Phase 3: Park via native 32-bit atomic::wait() (Drepper, "Futexes Are
    // Tricky", Algorithm 3). Every thread reaching this loop must acquire via
    // exchange(kContended) so unlock() still wakes any remaining parked
    // waiters (prevents lost wakeups; see docs/IMPLEMENTATION.md).
    while (state_.exchange(kContended, std::memory_order_acquire) != kUnlocked)
    {
        state_.wait(kContended, std::memory_order_relaxed);
    }

    TSAN_ANNOTATE_HAPPENS_AFTER(this);
    mark_locked();
}


inline bool SpinLock::try_lock()
{
    // Direct 0 -> 1 CAS (avoids an extra load+branch on the overwhelmingly
    // uncontended fast path such as sharded allocator try_lock()); preserves
    // kContended if already set.
    std::uint32_t expected = kUnlocked;
    if (state_.compare_exchange_strong(
            expected, kLocked, std::memory_order_acquire, std::memory_order_relaxed))
    {
        TSAN_ANNOTATE_HAPPENS_AFTER(this);
        mark_locked();
        return true;
    }
    return false;
}


inline void SpinLock::unlock()
{
    mark_unlocked();
    TSAN_ANNOTATE_HAPPENS_BEFORE(this);
    // Atomic exchange (not load+store) ensures a concurrent 1 -> 2 promotion
    // in lock_contended() cannot be clobbered without waking the waiter.
    if (state_.exchange(kUnlocked, std::memory_order_release) == kContended) [[unlikely]]
    {
        state_.notify_one();
    }
}


inline void SpinLock::mark_locked()
{
#ifndef NDEBUG
    assert(owner_.load(std::memory_order_relaxed) == std::thread::id{} &&
           "SpinLock acquired while owner id still set");
    owner_.store(std::this_thread::get_id(), std::memory_order_relaxed);
#endif
}


inline void SpinLock::mark_unlocked()
{
#ifndef NDEBUG
    assert(owner_.load(std::memory_order_relaxed) == std::this_thread::get_id() &&
           "SpinLock::unlock by non-owner or while not held");
    owner_.store(std::thread::id{}, std::memory_order_relaxed);
#endif
}


#ifndef NDEBUG
inline bool SpinLock::debug_is_locked() const noexcept
{
    return state_.load(std::memory_order_relaxed) != kUnlocked;
}


inline bool SpinLock::debug_is_owned_by_current_thread() const noexcept
{
    return owner_.load(std::memory_order_relaxed) == std::this_thread::get_id();
}
#endif


template<>
struct lock_traits<SpinLock> : detail::lock_traits_base<SpinLock>
{
    static constexpr std::string_view name = "spinlock";
};


} // namespace mlvlib

#endif // MLVLIB_SPINLOCK_HPP_
