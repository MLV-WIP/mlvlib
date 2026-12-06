/*
 * Feature-surface demo for clang-tidy.
 *
 * No gtest — keeps clang-tidy from parsing the Google Test tree. Exercises the
 * public mlvlib API so instantiated templates under mlvlib/ are visible to tidy.
 */

#include <cstdlib>
#include <mutex>
#include <string_view>

#include "mlvlib/mlvlib.hpp"

using namespace mlvlib;

namespace
{
    [[noreturn]] void fail(std::string_view msg)
    {
        println("demo_tidy_surface FAIL: {}", msg);
        std::abort();
    }

    void require(bool cond, std::string_view msg)
    {
        if (!cond)
        {
            fail(msg);
        }
    }

    class Tracked : public LifetimeObserver
    {
    public:
        explicit Tracked(int id) : id_(id) {}

        [[nodiscard]] int id() const { return id_; }

    private:
        int id_;
    };

    void exercise_helpers()
    {
        require(4_KB == 4096, "4_KB");
        require(1_MB == static_cast<std::size_t>(1024) * 1024, "1_MB");
        require(hardware_destructive_interference_size == 64 ||
                    hardware_destructive_interference_size == 128,
                "cache-line constant");
        require(kVersionString[0] != '\0', "version string");
        require(kVersionMajor >= 1, "version major");

        cache_line_aligned<int> padded{7};
        require(*padded == 7, "cache_line_aligned");
        runtime_assert(true, "runtime_assert should not fire");
    }

    void exercise_spinlock()
    {
        SpinLock lock;
        require(lock_traits<SpinLock>::name == "spinlock", "spinlock trait name");
        require(lock_traits<SpinLock>::is_thread_safe, "spinlock thread-safe");
        require(!lock_traits<SpinLock>::is_noop, "spinlock not noop");

        {
            lock_traits<SpinLock>::guard_type guard(lock);
            assert_lock_held(lock);
#ifndef NDEBUG
            require(lock.debug_is_locked(), "spinlock held");
            require(lock.debug_is_owned_by_current_thread(), "spinlock owner");
#endif
        }

        require(lock.try_lock(), "spinlock try_lock");
        lock.unlock();
    }

    void exercise_null_lock()
    {
        NullLock lock;
        require(lock_traits<NullLock>::name == "null", "null trait name");
        require(!lock_traits<NullLock>::is_thread_safe, "null not thread-safe");
        require(lock_traits<NullLock>::is_noop, "null is noop");

        lock.lock();
        assert_lock_held(lock);
#ifndef NDEBUG
        // Debug NullLock: already held → try_lock fails.
        require(!lock.try_lock(), "null try_lock while held");
#endif
        lock.unlock();
        require(lock.try_lock(), "null try_lock free");
        lock.unlock();
    }

    void exercise_mutex_traits()
    {
        require(lock_traits<std::mutex>::name == "std::mutex", "mutex trait name");
        require(lock_traits<std::mutex>::is_thread_safe, "mutex thread-safe");
        std::mutex m;
        {
            lock_traits<std::mutex>::guard_type guard(m);
            assert_lock_held(m); // no-op without debug introspection
        }
    }

    void exercise_lifetime_observer()
    {
        // Same pattern as demos/demo_lifetime_observer.cpp: public copy ctor /
        // return-slot elision; default/move assign stay protected.
        auto* obj = new Tracked(42);
        require(obj->isAlive(), "owner alive");
        require(static_cast<bool>(*obj), "owner bool");
        require(obj->getCount(LifetimeObserver::e_refType::owner) >= 1, "owner count");

        LifetimeObserver weak = obj->getObserver();
        require(weak.isAlive(), "observer sees live owner");
        require(obj->getCount(LifetimeObserver::e_refType::observer) >= 1,
                "observer count");
        require(obj->id() == 42, "tracked id");

        delete obj;
        require(!weak.isAlive(), "observer sees dead owner");
        require(!static_cast<bool>(weak), "dead bool");
    }
} // namespace

int main()
{
    println("demo_tidy_surface: mlvlib feature surface (no gtest)");

    exercise_helpers();
    exercise_spinlock();
    exercise_null_lock();
    exercise_mutex_traits();
    exercise_lifetime_observer();

    println("demo_tidy_surface: ok");
    return 0;
}
