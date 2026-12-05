#pragma once

#ifndef __GNUC__
#error "sl::Atomic<T> is built with GCC intrinsic functions"
#endif

#include "Compiler.hpp"

namespace sl
{
    enum class MemoryOrder
    {
        SeqCst = __ATOMIC_SEQ_CST,
        Acquire = __ATOMIC_ACQUIRE,
        Release = __ATOMIC_RELEASE,
        AcqRel = __ATOMIC_ACQ_REL,
        Relaxed = __ATOMIC_RELAXED,
    };

    constexpr inline MemoryOrder SeqCst = MemoryOrder::SeqCst;
    constexpr inline MemoryOrder Acquire = MemoryOrder::Acquire;
    constexpr inline MemoryOrder Release = MemoryOrder::Release;
    constexpr inline MemoryOrder AcqRel = MemoryOrder::AcqRel;
    constexpr inline MemoryOrder Relaxed = MemoryOrder::Relaxed;

    /* So: I forgot to include a separate order for CAS-fails when writing this
     * code somewhere, and passed the success order to both, leading to some
     * nice UB much later in time. This function is the bandaid fix for that,
     * it turns the success order into the best-case fail order for correctness.
     */
    constexpr MemoryOrder FailureOrderFor(MemoryOrder order)
    {
        switch (order)
        {
        case MemoryOrder::Release:
            return MemoryOrder::Relaxed;
        case MemoryOrder::AcqRel:
            return MemoryOrder::Acquire;
        default:
            return order;
        }
    }

    inline void AtomicThreadFence(MemoryOrder order)
    { 
        __atomic_thread_fence((int)order);
    }

    inline void AtomicSignalFence(MemoryOrder order)
    { 
        __atomic_signal_fence((int)order);
    }
    
    template<typename T>
    class Atomic
    {
    private:
        constexpr static unsigned minAlignment = 
            (sizeof(T) & (sizeof(T) - 1)) || sizeof(T) > 16 ? 0 : sizeof(T);
        
        constexpr static unsigned alignment = 
            minAlignment > alignof(T) ? minAlignment : alignof(T);

        alignas(alignment) T value;

        static_assert(SL_IS_TRIVIALLY_COPYABLE(T), "Bad atomic type");

    public:
        Atomic() = default;

        Atomic(const Atomic&) = delete;
        Atomic& operator=(const Atomic&) = delete;
        Atomic& operator=(const Atomic&) volatile = delete;

        constexpr Atomic(T initialValue) noexcept : value(initialValue)
        {}

        operator T() const noexcept
        { 
            return Load();
        }

        operator T() const volatile noexcept
        { 
            return Load();
        }

        T operator=(T incoming) noexcept
        { 
            Store(incoming); return incoming;
        }

        T operator=(T incoming) volatile noexcept
        {
            Store(incoming); return incoming;
        }

        bool IsLockFree() const
        { 
            return __atomic_is_lock_free(sizeof(value), 
                reinterpret_cast<void*>(-alignment)); 
        }

        bool IsLockFree() const volatile
        { 
            return __atomic_is_lock_free(sizeof(value), 
                reinterpret_cast<void*>(-alignment)); 
        }

        void Store(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_store(&value, &incoming, (int)order);
        }

        void Store(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_store(&value, &incoming, (int)order);
        }

        T Load(MemoryOrder order = MemoryOrder::SeqCst) const
        { 
            T ret; 
            __atomic_load(&value, &ret, (int)order); 

            return ret;
        }

        T Load(MemoryOrder order = MemoryOrder::SeqCst) const volatile
        { 
            T ret; 
            __atomic_load(&value, &ret, (int)order); 

            return ret;
        }

        T Exchange(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            T ret; 
            __atomic_exchange(&value, &incoming, &ret, (int)order);

            return ret;
        }

        T Exchange(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            T ret; 
            __atomic_exchange(&value, &incoming, &ret, (int)order); 

            return ret;
        }

        bool CompareExchange(T& expected, T desired, 
            MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_compare_exchange(&value, &expected, &desired, 
                false, (int)order, (int)FailureOrderFor(order));
        }

        bool CompareExchange(T& expected, T desired,
            MemoryOrder order = MemoryOrder::SeqCst) volatile
        {
            return __atomic_compare_exchange(&value, &expected, &desired,
                false, (int)order, (int)FailureOrderFor(order));
        }

        T operator++(int)
        { 
            return FetchAdd(1);
        }

        T operator++(int) volatile
        { 
            return FetchAdd(1);
        }

        T operator--(int)
        { 
            return FetchSub(1);
        }

        T operator--(int) volatile
        { 
            return FetchSub(1);
        }

        T operator++()
        { 
            return __atomic_add_fetch(&value, 1, (int)MemoryOrder::SeqCst);
        }

        T operator++() volatile
        { 
            return __atomic_add_fetch(&value, 1, (int)MemoryOrder::SeqCst);
        }

        T operator--()
        { 
            return __atomic_sub_fetch(&value, 1, (int)MemoryOrder::SeqCst);
        }

        T operator--() volatile
        { 
            return __atomic_sub_fetch(&value, 1, (int)MemoryOrder::SeqCst);
        }

        T operator+=(T incoming)
        { 
            return __atomic_add_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator+=(T incoming) volatile
        { 
            return __atomic_add_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator-=(T incoming)
        { 
            return __atomic_sub_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator-=(T incoming) volatile
        { 
            return __atomic_sub_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator&=(T incoming)
        { 
            return __atomic_and_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator&=(T incoming) volatile
        { 
            return __atomic_and_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator|=(T incoming)
        { 
            return __atomic_or_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T operator|=(T incoming) volatile
        { 
            return __atomic_or_fetch(&value, incoming, 
                (int)MemoryOrder::SeqCst);
        }

        T FetchAdd(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_fetch_add(&value, incoming, (int)order);
        }

        T FetchAdd(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            return __atomic_fetch_add(&value, incoming, (int)order);
        }

        T FetchSub(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_fetch_sub(&value, incoming, (int)order);
        }

        T FetchSub(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            return __atomic_fetch_sub(&value, incoming, (int)order);
        }

        T FetchAnd(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_fetch_and(&value, incoming, (int)order);
        }

        T FetchAnd(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            return __atomic_fetch_and(&value, incoming, (int)order);
        }

        T FetchOr(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_fetch_or(&value, incoming, (int)order);
        }

        T FetchOr(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            return __atomic_fetch_or(&value, incoming, (int)order);
        }

        T FetchXor(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            return __atomic_fetch_xor(&value, incoming, (int)order);
        }

        T FetchXor(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            return __atomic_fetch_xor(&value, incoming, (int)order);
        }

        void Add(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_fetch_add(&value, incoming, (int)order);
        }

        void Add(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_fetch_add(&value, incoming, (int)order);
        }

        void Sub(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_fetch_sub(&value, incoming, (int)order);
        }

        void Sub(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_fetch_sub(&value, incoming, (int)order);
        }

        void And(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_fetch_and(&value, incoming, (int)order);
        }

        void And(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_fetch_and(&value, incoming, (int)order);
        }

        void Or(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_fetch_or(&value, incoming, (int)order);
        }

        void Or(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_fetch_or(&value, incoming, (int)order);
        }

        void Xor(T incoming, MemoryOrder order = MemoryOrder::SeqCst)
        { 
            __atomic_fetch_xor(&value, incoming, (int)order);
        }

        void Xor(T incoming, MemoryOrder order = MemoryOrder::SeqCst) volatile
        { 
            __atomic_fetch_xor(&value, incoming, (int)order);
        }
    };
}
