#pragma once

#include "Types.hpp"
#include "Atomic.hpp"
#include "Compiler.hpp"
namespace sl
{
    /* A 64-bit ever increasing counter that can be read locklessly. On targets
     * with 64-bit atomics this is easy, for 32-bit targes we need to be clever.
     */
    template<bool Split>
    class BasicWideGeneration;

    template<>
    class BasicWideGeneration<false>
    {
    private:
        Atomic<uint64_t> value;

    public:
        constexpr BasicWideGeneration()
            : value(0)
        {}

        BasicWideGeneration(const BasicWideGeneration&) = delete;
        BasicWideGeneration& operator=(const BasicWideGeneration&) = delete;

        void Init(uint64_t to)
        {
            value.Store(to, Relaxed);
        }

        uint64_t LoadLocked() const
        {
            return value.Load(Relaxed);
        }

        uint64_t LoadLockless() const
        {
            return value.Load(Acquire);
        }

        uint64_t LoadLocklessSeqCst() const
        {
            return value.Load(SeqCst);
        }

        void StoreLocked(uint64_t to)
        {
            value.Store(to, Release);
        }
    };

    template<>
    class BasicWideGeneration<true>
    {
    private:
        Atomic<uint32_t> low;
        Atomic<uint32_t> high;

        static constexpr uint64_t Join(uint32_t lo, uint32_t hi)
        {
            return (static_cast<uint64_t>(hi) << 32) | lo;
        }

    public:
        constexpr BasicWideGeneration()
            : low(0), high(0)
        {}

        BasicWideGeneration(const BasicWideGeneration&) = delete;
        BasicWideGeneration& operator=(const BasicWideGeneration&) = delete;

        void Init(uint64_t to)
        {
            high.Store(static_cast<uint32_t>(to >> 32), Relaxed);
            low.Store(static_cast<uint32_t>(to), Relaxed);
        }

        uint64_t LoadLocked() const
        {
            return Join(low.Load(Relaxed), high.Load(Relaxed));
        }

        uint64_t LoadLockless() const
        {
            const uint32_t lo = low.Load(Acquire);
            const uint32_t hi = high.Load(Relaxed);

            return Join(lo, hi);
        }

        uint64_t LoadLocklessSeqCst() const
        {
            const uint32_t lo = low.Load(SeqCst);
            const uint32_t hi = high.Load(Relaxed);

            return Join(lo, hi);
        }

        void StoreLocked(uint64_t to)
        {
            const uint32_t hi = static_cast<uint32_t>(to >> 32);
            if (hi != high.Load(Relaxed))
                high.Store(hi, Relaxed);

            low.Store(static_cast<uint32_t>(to), Release);
        }
    };

    using WideGeneration =
        BasicWideGeneration<!SL_ATOMIC_ALWAYS_LOCK_FREE(sizeof(uint64_t))>;
}
