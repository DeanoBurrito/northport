#pragma once

#include <Hardware.hpp>
#include <lib/List.hpp>
#include <lib/LruCache.hpp>
#include <lib/Queue.hpp>
#include <lib/Locks.hpp>
#include <lib/Bitmap.hpp>
#include <lib/Efi.hpp>
#include <lib/Stats.hpp>

namespace Npk 
{ 
    [[noreturn]]
    void Panic(sl::StringSpan msg, TrapFrame* frame, ...);
}

/* Defines a per-cpu variable: `T` is the type, `id` is the identifier.
 */
#define CPU_LOCAL(T, id) SL_TAGGED(cpulocal, Npk::CpuLocal<T> id)

/* Defines a per-node variable: `T` is the type, `id` is the identifier.
 */
#define NODE_LOCAL(T, id) SL_TAGGED(nodelocal, Npk::NodeLocal<T> id)

#define CPU_LOCAL_CTOR(BODY) CPU_LOCAL_CTOR2(BODY, __COUNTER__)
#define CPU_LOCAL_CTOR2(BODY, ID) CPU_LOCAL_CTOR3(BODY, ID)
#define CPU_LOCAL_CTOR3(BODY, ID) \
    static void cpu_local_ctor_##ID() BODY \
    SL_USED \
    SL_SECTION(".preinit_array", static auto* cpu_local_ctor_ptr_##ID) \
        = &cpu_local_ctor_##ID;

/* Fatal error checking path: if `cond` evaluates to false the kernel panics
 * emitting an error message containing the condition + source file and line
 * info.
 */
#define NPK_ASSERT(cond) \
    if (SL_UNLIKELY(!(cond))) \
    { \
        Npk::Panic("Assert failed %s:%i: %s, caller=%p", nullptr, \
            SL_FILENAME_MACRO, __LINE__, #cond, SL_RETURN_ADDR); \
    }

/* Used to indicate a codepath should not be reached: if execution reaches this
 * macro the kernel will panic.
 */
#define NPK_UNREACHABLE() \
    do \
    { \
        NPK_ASSERT(!"Unreachable code reached."); \
        SL_UNREACHABLE(); \
    } \
    while (false)

/* Soft error checking path: if `cond` evaluates to false, an error message is
 * logged and `ret` is returned to the caller.
 */
#define NPK_CHECK(cond, ret) \
    if (SL_UNLIKELY(!(cond))) \
    { \
        Npk::Log("Check failed %s:%i: %s, caller=%p", LogLevel::Error, \
            SL_FILENAME_MACRO, __LINE__, #cond, SL_RETURN_ADDR); \
        return ret; \
    }

#define NPK_ASSERT_STRINGIFY2(x) #x
#define NPK_ASSERT_STRINGIFY(x) NPK_ASSERT_STRINGIFY2(x)
#define NPK_WAIT_LOCATION \
    SL_FILENAME_MACRO ":" NPK_ASSERT_STRINGIFY(__LINE__)

/* Sugar macro: emits a log of level `lvl` indicating that `status` was an not
 * expected at the current location. Has no effect on control flow.
 */
#define NPK_UNEXPECTED_STATUS(status, lvl) \
    Log("(" SL_FILENAME_MACRO ":" NPK_ASSERT_STRINGIFY(__LINE__) \
        ") Unexpected status code %zu, %s", lvl, \
    status, StatusStr(status))

extern "C"
{
    SL_HIDDEN extern char KERNEL_CPULOCALS_BEGIN[];
    SL_HIDDEN extern char KERNEL_NODELOCALS_BEGIN[];
}

namespace sl
{
    struct Sdt;
}

namespace Npk
{
    using HeapTag = uint32_t;

    constexpr uint8_t MinPriority = 0;
    constexpr uint8_t MaxPriority = 255;

    /* Fixed priority of idle-class threads
     */
    constexpr uint8_t IdlePriority = MinPriority;

    /* Minimum priority for realtime-class threads
     */
    constexpr uint8_t MinRtPriority = MaxPriority / 2;

    /* Maximum priority for realtime-class threads
     */
    constexpr uint8_t MaxRtPriority = MaxPriority;

    /* Minimum priority for timeshared-class (aka general purpose) threads
     */
    constexpr uint8_t MinTsPriority = IdlePriority + 1;

    /* Maximum priority for timeshared-class (aka general purpose) threads
     */
    constexpr uint8_t MaxTsPriority = MinRtPriority - 1;

    /* Lowest possible niceness value, in absolute form. This is interpreted
     * as relative to `BaseNiceness`.
     */
    constexpr uint8_t MinNiceness = 0;

    /* Default niceness value, this value is also treated as the midpoint for
     * nice values. Anything below this is considered a negative value.
     * Niceness values are an additional input when computing thread priorities,
     * the intent is that setting a thread's priority is a privileged operation
     * while adjusting niceness can be less privileged.
     * Niceness values are clamped by `MinNiceness` and `MaxNiceness`.
     */
    constexpr uint8_t BaseNiceness = 20;

    /* Highest possible niceness value, in absolute form. This is interpreted
     * as relative to `BaseNiceness`.
     */
    constexpr uint8_t MaxNiceness = 39;

    /* Upper limit on count ofarguments accepted by a user activation.
     */
    constexpr size_t MaxActivationArgs = 5;

    struct CpuBitsetAlloc;

    using CpuBitset = sl::InlineBitmap<1, CpuBitsetAlloc>;

    /* Spinlock which disables interrupts on the local cpu while held.
     */
    class IntrSpinLock
    {
    private:
        sl::SpinLock lock;
        bool prevIntrs;

    public:
        constexpr IntrSpinLock() : lock {}, prevIntrs(false)
        {}

        inline void Lock()
        {
            const bool restoreIntrs = IntrsOff();
            lock.Lock();
            prevIntrs = restoreIntrs;
        }

        inline bool TryLock()
        {
            const bool restoreIntrs = IntrsOff();
            const bool success = lock.TryLock();

            if (success)
                prevIntrs = restoreIntrs;
            else if (restoreIntrs)
                IntrsOn();

            return success;
        }

        inline void Unlock()
        {
            const bool restoreIntrs = prevIntrs;
            lock.Unlock();
            if (restoreIntrs)
                IntrsOn();
        }
    };

    /* Spinlock which can only be acquired when the `min <= current IPL <= max`.
     * If unspecified, `min` is Ipl::Passive meaning the template param defines
     * the maximum IPL the lock can be taken at. If required, holding this lock
     * raises the local IPL to `max` level.
     */
    template<Ipl max, Ipl min = Ipl::Passive>
    class IplSpinLock
    {
    private:
        sl::SpinLock lock;
        Ipl prevIpl;

    public:
        constexpr IplSpinLock() : lock {}, prevIpl {}
        {}

        inline void Lock();
        inline bool TryLock();
        inline void Unlock();
    };

    enum class ConfigRootType
    {
        Rsdp,
        Fdt,
        BootInfo,
    };

    template<typename T>
    class CpuLocal
    {
    private:
        alignas(T) char store[sizeof(T)];

    public:
        constexpr CpuLocal() = default;

        T* Get()
        {
            const uintptr_t base = MyCpuLocals();
            const uintptr_t offset = reinterpret_cast<uintptr_t>(this) -
                reinterpret_cast<uintptr_t>(KERNEL_CPULOCALS_BEGIN);

            return reinterpret_cast<T*>(base + offset);
        }

        T* operator&()
        {
             return Get();
        }

        T* operator->()
        {
            return Get();
        }

        T& operator*()
        {
            return *Get();
        }

        void operator=(const T& latest)
        {
            *Get() = latest;
        }
    };

    namespace Private
    {
        uintptr_t MyNodeLocals();
    }

    template<typename T>
    class NodeLocal
    {
    private:
        alignas(T) char store[sizeof(T)];

    public:
        constexpr NodeLocal() = default;

        T* Get()
        {
            const uintptr_t base = Private::MyNodeLocals();
            const uintptr_t offset = reinterpret_cast<uintptr_t>(this) -
                reinterpret_cast<uintptr_t>(KERNEL_NODELOCALS_BEGIN);

            return reinterpret_cast<T*>(base + offset);
        }

        T* operator&()
        {
             return Get();
        }

        T* operator->()
        {
            return Get();
        }

        T& operator*()
        {
            return *Get();
        }

        void operator=(const T& latest)
        {
            *Get() = latest;
        }
    };

    namespace Private
    {
        bool PmaCacheSetEntry(size_t slot, void** curVaddr, Paddr curPaddr, 
            Paddr nextPaddr);
    };

    using PageAccessCache = sl::LruCache<Paddr, void*, 
        Private::PmaCacheSetEntry>;

    struct PageAccessRef
    {
    private:
        PageAccessCache::CacheRef slot;

    public:
        void* vaddr;
        Paddr paddr;

        PageAccessRef() 
            : slot {}, vaddr { nullptr }, paddr {}
        {}

        PageAccessRef(PageAccessCache::CacheRef slot)
            : slot(sl::Move(slot)), 
            vaddr { this->slot->value }, paddr { this->slot->key }
        {}
        
        bool Valid()
        {
            return vaddr != nullptr;
        }

    };

    enum class CompletionType : uintptr_t
    {
        None,
        Condition,
        Dpc,
        WorkItem,
        Apc,
        EventPort,
    };

    /* A snapshot of a completion target, this form is more expensive to store
     * than a `struct Completion` and cannot be modified atomically. This
     * version is useful for intermediate processing, it costs memory but is
     * easier to work with as there are no atomic operations to use it.
     */
    struct CompletionTarget
    {
        void* data;
        CompletionType type;
    };

    /* Represents an follow-up to an operation, stored as a single pointer
     * sized word. This struct uses atomic operations internally so it is
     * more expensive to work with, for local work on a completion see
     * `struct CompletionTarget` instead. This version should be preferred for
     * embedding in other structs due to its small size.
     */
    struct Completion
    {
        constexpr static uintptr_t TypeMask = 0b111;

        sl::Atomic<uintptr_t> value;

        SL_ALWAYS_INLINE
        void Set(void* data, CompletionType type)
        {
            auto ptr = reinterpret_cast<uintptr_t>(data);
            NPK_ASSERT((ptr & TypeMask) == 0);

            ptr |= static_cast<decltype(ptr)>(type) & TypeMask;

            value.Store(ptr, sl::Release);
        }

        SL_ALWAYS_INLINE
        CompletionTarget Get() const
        {
            auto data = value.Load(sl::Acquire);

            CompletionTarget target {};
            target.data = reinterpret_cast<void*>(data & ~TypeMask);
            target.type = static_cast<CompletionType>(data & TypeMask);

            return target;
        }
    };

    struct Dpc;

    using DpcEntry = void (*)(Dpc* self, void* arg);

    struct Dpc
    {
        sl::FwdListHook hook;
        DpcEntry function;
        void* arg;
        sl::Atomic<bool> complete;
    };

    using DpcQueue = sl::FwdList<Dpc, &Dpc::hook>;

    struct WorkItem;
    struct RemoteCpuStatus;

    using WorkItemEntry = void (*)(WorkItem* self, void* arg);

    enum class WorkItemState
    {
        Invalid,
        Idle,
        Pending,
        Executing,
        PendingCancel,
    };

    struct WorkItem
    {
        sl::QueueMpScHook hook;
        WorkItemEntry function;
        void* arg;
        sl::Atomic<WorkItemState> state;
    };

    using WorkItemQueue = sl::QueueMpSc<WorkItem, &WorkItem::hook>;

    enum class CycleAccount
    {
        User,
        Kernel,
        KernelInterrupt,
        Driver,
        DriverInterrupt,
        Idle,

        Count
    };

    using CycleAccountStats = sl::Stats<CycleAccount, 
        (size_t)CycleAccount::Count>;

    enum class ClockEventState
    {
        Idle,
        Armed,
        Expired,
    };

    /* A `ClockEvent` is a way to queue a completion target to run after an
     * amount of time has passed, either one-shot or periodicially.
     * The details of this struct are private to the implementation and should
     * not be modified directly, instead use the helper functions.
     * Before using a clock event it should be reset by calling
     * `ResetClockEvent()` on it.
     */
    struct ClockEvent
    {
        sl::ListHook hook;
        Completion completion;
        sl::TimePoint expiry;
        uint64_t periodNs;
        sl::Atomic<CpuId> owner;
        sl::Atomic<ClockEventState> state;
    };

    using ClockList = sl::List<ClockEvent, &ClockEvent::hook>;

    enum class ClockStat
    {
        EventsArmed,
        EventsCancelled,
        EventsExpired,
        RemoteCancels,
        AlarmPasses,
        EmptyPasses,
        TimerArms,
        PeriodsMissed,
        QueueDepth,

        Count
    };

    using ClockStats = sl::Stats<ClockStat, (size_t)ClockStat::Count>;

    /* What should be done with a vigil runs overtime.
     */
    enum class VigilAction : uint8_t
    {
        /* Emit a scary log message.
         */
        Log,

        /* Consumer-defined, whatever cancel would mean for the monitored op.
         * If not possible this should become a `Panic`.
         */
        Cancel,

        /* Panics the system with the reason describing the monitored op.
         */
        Panic,
    };

    struct Vigil;

    /* Callback for when a vigil has run overtime, specially for `elapseNs`.
     * The callback runs at `Alarm` IPL, while the vigil and its monitored code
     * are still active, just interrupted. Called at most once per armed vigil.
     */
    using VigilOverrun = void (*)(Vigil* vigil, uint64_t elapsedNs);

    /* Represents a section of work with a time budget. Context to the overrun
     */
    struct Vigil
    {
        Vigil* outer;
        VigilOverrun overrun;
        sl::TimePoint began;
        uint64_t budgetNs;
        Ipl entryIpl;
        bool reported;
    };

    enum class WaitStatus : uint8_t
    {
        Blocked,
        Satisfied,
        Timedout,
        Cancelled,
        Reset,
    };

    enum class WaitableType : uint8_t
    {
        Condition,
        Timer,
        Mutex,
        SxMutex,
    };

    struct WaitEntry;
    struct ThreadContext;
    struct Waitable;

    struct WaitEntry
    {
        sl::ListHook waitableQueueHook;

        ThreadContext* thread;
        Waitable* waitable;
        bool satisfied;
        bool isExclusive;
        bool inList;
    };

    using WaitEntryList = sl::List<WaitEntry, &WaitEntry::waitableQueueHook>;

    /* Represents an object that threads can block on, and resume execution
     * when some condition is met. The exact behaviour of a waitable depends
     * on its `type` and `ticket` count fields. A waitable must be reset
     * via a call to `ResetWaitable()` before it can be used.
     *
     * `Condition` types act like reference count. Resetting them sets their
     * ticket count to the requested value, signalling decrements the ticket
     * count by one until it reaches zero. Once the ticket count is zero, all
     * waits (current and future) are satisfied immediately until the object
     * is reset. While it has a non-zero ticket count, any waits on this object
     * will block.
     *
     * `Timer` types block all waiters until the integrated `ClockEvent`
     * expires, after which it will satisfy all current and future waiters until
     * reset again. This type of event is signalled by the clock subsystem,
     * there is no mechanism to signal it manually.
     *
     * `Mutex` types are intended for use as blocking locks. The ticket count
     * represents the number of locks available, typically this will be reset
     * to just one, for a true mutex. Threads will block on mutexes with a 
     * ticket count of 0, and will only be satisfied when they can successfully
     * decrement the ticket count without it going below zero.
     *
     * `SxMutex` types are similar to `Mutex` types but can be held shared or
     * exclusive. An SxMutex that is held shared can be acquired shared by
     * other threads, and if the SxMutex is held exclusive no other thread
     * can acquire it. An SxMutex also has a batching mechanism where if many 
     * threads attempt to acquire an SxMutex shared but cannot (and therefore
     * block) they will all be woken at the same time, provided there are enough
     * tickets available.
     */
    struct Waitable
    {
        WaitableType type;
        IplSpinLock<Ipl::Dpc> listLock;
        sl::Atomic<bool> pending;

        sl::Atomic<size_t> tickets;
        WaitEntryList waitersList;
        sl::QueueMpScHook mpscHook;
        sl::FwdListHook ownerListHook;

        ThreadContext* owner;
    };

    using Condition = Waitable;
    using Mutex = Waitable;
    using SxMutex = Waitable;

    /* Waiters use `base`, this is a separate type because a `ClockEvent` has
     * grown into quite a beast of a struct.
     */
    struct Timer
    {
        Waitable base;
        ClockEvent event;
    };

    SL_ASSERT_OFFSET(Timer, base, 0);

    using WaitableMpScQueue = sl::QueueMpSc<Waitable, &Waitable::mpscHook>;
    using WaitableOwnerList = sl::FwdList<Waitable, &Waitable::ownerListHook>;
    
    using MailFunction = void (*)(void* arg);

    struct SmpMail
    {
        sl::QueueMpScHook mpscHook;

        MailFunction function;
        void* arg;
        Completion completion;
    };

    using MailQueue = sl::QueueMpSc<SmpMail, &SmpMail::mpscHook>;

    struct LocalScheduler;

    struct RemoteCpuStatus
    {
        LocalScheduler* scheduler;
        WorkItemQueue workItems;
        Condition workItemsPending;
        TrapFrame* lastIntrFrame;
        sl::Atomic<void*> extendedOwner;
        sl::Atomic<uint8_t> performanceCapacity;
        sl::Atomic<uint8_t> efficiencyClass;
    };

    struct alignas(HwGetStaticCacheLineSize()) SmpControl
    {
        MailQueue mail;
        RemoteCpuStatus status;
    };

    enum class LogLevel
    {
        Error,
        Warning,
        Info,
        Verbose,
        Trace,
        Debug,
    };

    struct LogSinkMessage
    {
        sl::StringSpan text;
        sl::StringSpan who;
        sl::TimePoint when;
        LogLevel level;
        CpuId cpu;
    };

    struct LogSink
    {
        sl::ListHook listHook;

        void (*Reset)();
        void (*Write)(LogSinkMessage msg);
        void (*BeginPanic)();
    };

    using LogSinkList = sl::List<LogSink, &LogSink::listHook>;

    /* Possible states of existence for a thread.
     */
    enum class ThreadState : uint8_t
    {
        /* Thread has finished executing and its resources are pending cleanup.
         * The only way for a thread to move away from this state is by calling
         * `ResetThread()` and then `PrepareThread()`.
         * Freshly created thread blocks also have this state.
         */
        Dead,

        /* Thread control block is in a valid state, but not pending execution
         * anywhere. `EnqueueThread()` should be called to schedule the thread.
         */
        Standby,

        /* Thread is queued for execution on a core, either by being in its
         * run queues or being placed in the `NextThread` slot. The
         * `scheduling.affinity` field indicates which core the thread is
         * readied on.
         */
        Ready,

        /* Thread is currently running the core indicated by
         * `scheduling.affinity`. It may move to any of the other states.
         */
        Executing,

        /* Internal state: indicates a thread is currently executing but will
         * transition to Waiting instead of Ready when next scheduled away from.
         */
        WaitPending,

        /* Thread is currently waiting on an event/waitable. When the wait is
         * completed (by satisfaction or by timing out) the thread will wake
         * and be placed in a core's run queues and move to the `Ready` state.
         */
        Waiting,
    };

    enum class PowerHint : uint8_t
    {
        Default,
        Efficient,
        Performance,
    };

    struct SchedulerStats
    {
        sl::Atomic<uint64_t> version;
        uint64_t contextSwitchCount;
        uint64_t quantumEndCount;
        uint64_t preemptCount;
        uint64_t yieldCount;
        uint64_t stealsAttempted;
        uint64_t stealsSuccessful;
        uint64_t migrationsTo;
        uint64_t migrationsFrom;
        uint64_t idleCount;
    };

    /* Per ExecContext status flags.
     */
    enum class ExecStatusFlag
    {
        /* If set indicates sumac is bypassed/off, and the thread is inside a
         * user access window.
         */
        UserAccess = 0,
    };

    using ExecStatus = sl::Flags<ExecStatusFlag, uint32_t>;

    struct ThreadStats
    {
        sl::Atomic<uint64_t> version;
        uint64_t contextSwitchCount;
        uint64_t quantumEnds;
        uint64_t migrationCount;
        uint64_t waitPercentage;
        uint64_t userNanos;
        uint64_t kernelNanos;
    };

    struct ThreadContext
    {
        ThreadStats accounting;

        struct
        {
            IplSpinLock<Ipl::Dpc> lock;
            HwThreadContext* context;

            CpuId affinity;
            sl::TimePoint sleepBegin;
            uint32_t sleepTime;
            uint32_t runTime;
            uint8_t basePriority;
            uint8_t boostPriority;
            bool isPinned;
            ThreadState state;
            bool isInteractive;
            uint8_t niceness;
            PowerHint powerHint;
            bool agingBoost; //TODO: implement
            bool inRunQueue;
            sl::Atomic<bool> wakePending;

            sl::Span<WaitEntry> waitingOn;
            WaitableOwnerList heldLocks;
        } scheduling;
        sl::ListHook queueHook; //NOTE: protected by queuesLock

        struct
        {
            sl::Atomic<WaitStatus> status;
            Dpc* wakeDpc;
            IplSpinLock<Ipl::Dpc> lock;
            sl::StringSpan reason;
        } waiting;

        /* Head of the vigils stack for this thread. Written only by the thread
         * itself.
         */
        sl::Atomic<Vigil*> vigils;
    };

    using ThreadQueue = sl::List<ThreadContext, &ThreadContext::queueHook>;

    struct EbrItem;
    struct EbrDomain;

    using EbrCallback = void (*)(EbrItem* item);
    using EbrNudgeActor = void (*)(EbrDomain& dom, size_t id);

    /* Represents a deferred callback for the EBR engine to execute when deemed
     * safe to do so. The owner of this is responsible for populating `callback`
     * before passing the item to `EbrCall()`/`RcuCall()`.
     */
    struct EbrItem
    {
        /* Internal use: queue hook.
         */
        sl::FwdListHook hook;

        /* The domain's epoch when this item was enqueued. Once all actors
         * have passed this epoch the callback is safe to execute.
         */
        size_t epoch;

        /* Callback function to execute.
         */
        EbrCallback callback;
    };

    using EbrItemList = sl::FwdList<EbrItem, &EbrItem::hook>;

    /* Represents an active participant in an EBR domain: something that
     * has a local epoch and reports idle/quiescent states. An actor typically
     * represents a thread or cpu core, in the case of the RCU each actor
     * represents a cpu core.
     */
    struct EbrActor
    {
        /* Last observed global epoch while this actor was idle.
         */
        sl::Atomic<size_t> epoch;

        /* Used for extended idle states: even if the actor is active and may
         * be taking read locks and modifying its local epoch, odd if the actor
         * is not currently participating in EBR activies (and can be assumed
         * not to hold any EBR managed pointers). E.g. in the RCU policy a cpu
         * that is idle or in userspace is in an extended idle state, and
         * therefore there is no need to check its local epoch to determine if
         * it's safe to fire callback items.
         */
        sl::Atomic<size_t> idle;

        IplSpinLock<Ipl::Dpc> listLock;
        EbrItemList list;
        size_t listLength;

        struct
        {
            size_t idleCache;
            bool done;
            bool nudged;
        } engine;
    };

    /* - ebr is a general mechanism, RCU is the policy must users are after.
     */
    struct EbrDomain
    {
        alignas(HwGetStaticCacheLineSize()) 
        sl::Atomic<size_t> epoch;

        alignas(HwGetStaticCacheLineSize()) 
        sl::Atomic<size_t> pending;
        sl::Span<EbrActor> actors;
        EbrNudgeActor nudge;

        struct
        {
            WorkItem workItem;
            ClockEvent clockEvent;
            Dpc clockDpc;
            size_t targetEpoch;
            sl::Atomic<bool> inFlight;
            sl::Atomic<size_t> expediteEpoch;
        } engine;
    };

    using RcuItem = EbrItem;
    using RcuReadToken = Ipl;

    struct VmSpace;

    /* Per-domain stat items for the trimmer. Notable comparisons:
     * - `Promotions` vs `Demotions`: the ratio between the two tells us churn,
     *   a value closer to 1 means the trimmer is picking pages that are used
     *   again shortly. Means limited reclamation for a lot of effort.
     * - `Skipped` vs `Passes`: the ratio here tells us contention on object
     *   locks.
     * - `Shootdowns` vs `Demotions`: the ratio describes how effective map
     *   batching is, lower is better.
     * - `Aged` vs `SecondChances`: describes the rate pages are being accessed.
     */
    enum class TrimStat
    {
        /* Number of scans (passes) run.
         */
        Passes,

        /* Lifetime total count of pages made available for trimming. The
         * difference between this and `Untracked` gives the approximate live
         * value.
         */
        Tracked,

        /* Lifetime total count of pages removed from tracking lists.
         */
        Untracked,

        /* Count of pages removed from their owner while the trimmer held them.
         * These pages are defer-freed by the trimmer instead of the remover.
         */
        Doomed,

        /* Count of pages moved from an active list to a standby-class list
         * (the page stayed resident but was unmapped).
         */
        Demotions,

        /* Count of pages moved from a standby-class list to an active list
         * because they were mapped again. Dirty pages parked on an active list
         * for having nowhere to be written are not counted.
         */
        Promotions,

        /* Count of pages moved to a younger active list due to being accessed.
         */
        SecondChances,

        /* Count of pages returned to their list because the trimmer failed a
         * try-lock on the owner.
         */
        SkippedBusy,

        /* Count of pages returned to their list because they have no owner.
         * These pages are stuck permanently on a list until an owner claims
         * them.
         */
        SkippedNoOwner,

        /* Count of pages skipped during isolation because their refcount is 0.
         */
        SkippedDying,

        /* Count of writeback operations (not pages!) issued through a pager or
         * swap store.
         */
        Writebacks,

        /* Similar to `Writebacks` but in pages, can be used to determine
         * an average effective cluster size.
         */
        WritebackPages,

        /* Count of pages whose writeback failed.
         */
        WritebackFailures,

        /* Count of pages that were dirtied while being written back.
         * Different to a failure in that the writeback completed successfully,
         * the data written is just outdated.
         */
        WritebackRevoked,

        /* Pages returned to the page allocator.
         */
        Reclaimed,

        /* Map updates completed synchronously, implies blocking on an
         * expedited epoch across the domain.
         */
        Shootdowns,

        /* Count of passes made without sleeping first: the trimmer moved on a
         * pass due to memory pressure.
         */
        PressurePasses,

        /* Count of passes a pool drained its caches and made free pages
         * available.
         */
        PoolDrains,

        /* Count of pages a pool returned from its caches to the page allocator.
         */
        PoolPagesReclaimed,

        /* Count of pages moved to an older generation by a trimmer pass.
         */
        Aged,

        Count
    };

    using TrimStats = sl::Stats<TrimStat, (size_t)TrimStat::Count>;

    enum class LiveList
    {
        Probation,
        Active0,
        Active1,
        Active2,
        Active3,
        Dirty,
        Standby,

        Count
    };

    struct LiveListHead
    {
        PageList pages;
        size_t length;
    };

    struct SystemDomain
    {
        Paddr physOffset;
        PageInfo* pfndb;
        size_t pfndbCount;

        CpuId smpBase;
        sl::Span<SmpControl> smpControls;

        EbrDomain rcu;
        EbrDomain tlb;

        uintptr_t pmaBase;
        HwMap* kernelMap;
        VmSpace* kernelSpace;
        Paddr zeroPage; //readonly zeroes, valid ram
        Paddr bogusPage; //writeonly, valid ram

        struct
        {
            IplSpinLock<Ipl::Dpc> lock;
            size_t pageCount;
            PageList free;
            PageList zeroed;
        } freeLists;

        struct 
        {
            Mutex lock;
            LiveListHead heads[(size_t)LiveList::Count];
            TrimStats stats; //writers hold `lock` above
        } liveLists;

        struct
        {
            /* If the free page count falls below this level the system is
             * critically low on liquid pages. Callers of `PageAlloc()` wait
             * or fail immediately, clustered page in stops.
             */
            size_t minPages;
            
            /* If the free page count falls below this level the trimmer runs
             * continuously and reclaims pages more aggressively based on
             * how close the free page count is to `minPages`. `AllocPage()`
             * still functions as normal.
             */
            size_t lowPages;

            /* A hysteresis target for the trimmer. Once the free page count
             * reaches this level the trimmer switches to a periodic mode and
             * runs passes less aggressively.
             */
            size_t highPages;

            /* Incremented by threads waiting for free pages: this is a hint for
             * many *extra* pages the trimmer should try to reclaim since they
             * will be allocated shortly.
             */
            sl::Atomic<size_t> debt;

            /* What the trimmer sleeps on between passes. Signal it to bring the
             * next pass forward.
             */
            Condition wakeTrimmer;

            /* Threads waiting for more pages to be available can sleep on this,
             * it will be set after an attempt at freeing pages, and when frees
             * lift the free count above `minPages`.
             */
            Condition pagesAvail;
        } pressure;
    };

    /* A best-effort snapshot of page counters for a `SystemDomain`. See that
     * struct for descriptions of each counter.
     */
    struct MemoryPressure
    {
        size_t freePages;
        size_t minPages;
        size_t lowPages;
        size_t highPages;
        size_t debtPages;
    };

    struct Activation
    {
        sl::ListHook hook;

        uintptr_t entry;
        uintptr_t stack;
        uintptr_t result;
        uintptr_t args[MaxActivationArgs];
        HwUserExitInfo exitInfo;
        void* hwPrivate;
        bool resultIsError;
        bool linked;
    };

    struct ActivationList 
        : public sl::List<Activation, &Activation::hook> 
    {
        //a little bit of fuckery here so we can forward declare this in
        //`Hardware.hpp` directly, getting our type safety but not exposing
        //the implementation details.
        //This technique is abhorrent and has so many sharp edges it's not
        //funny, but a lot of them are mitigated by the restrictions of how
        //the list template is defined and then how memory management works in
        //the kernel.
    };

    extern SystemDomain sysDomain0;

    /* Can be called from any IPL, appends a message to the kernel log queue.
     * There are no lifetime guarantees for a log message once in the queue,
     * but a written message will eventually be consumed by any active log
     * sinks. The `msg` argument may contain printf style format specifiers.
     */
    SL_PRINTF_FUNC(1, 3)
    void Log(const char* msg, LogLevel level, ...);

    /* Similar to `Log()` except the function brings down the entire system,
     * captures and displays some debug info alongside the panic message.
     * If `frame` is non-null, the stored program state will also be included
     * in the debug data and can aid later diagnostics. Like `Log()`, `msg` may
     * contain printf style format specifiers.
     * This function can be called from any IPL and never returns.
     */
    [[noreturn]]
    void Panic(sl::StringSpan msg, TrapFrame* frame, ...);

    /* Registers a sink as a destination for kernel log output. The sink begins
     * receiving messages from this point on, and is reset first if it provides
     * a `Reset` callback. A given sink should only be registered once.
     * Safe to call at any IPL.
     */
    void AddLogSink(LogSink& sink);

    /* Detaches a previously registered log sink. Once removed the sink receives
     * no further messages and can be safely torn down.
     * Safe to call at any IPL.
     */
    void RemoveLogSink(LogSink& sink);

    /* Enum value to string function for `enum LogLevel`.
     */
    sl::StringSpan LogLevelStr(LogLevel which);

    void AssertIpl(Ipl target);

    /* Returns the current IPL for the local CPU. Note the return value is
     * only meaningful if preemption is disabled, otherwise the value may be
     * stale if a thread is migrated between calling this function and using
     * the value.
     */
    Ipl CurrentIpl();

    /* Strictly raises the local cpu's IPL to `target`, masking any activity
     * that runs at or below the previous level. Returns the previous IPL so it
     * can be later restored via a call to `LowerIpl()`.
     */
    SL_ALWAYS_INLINE
    Ipl RaiseIpl(Ipl target)
    {
        const auto prev = static_cast<Ipl>(HwGetIplWord() & IplWordLevelMask);
        NPK_ASSERT(target > prev);

        HwSetIpl(target);
        sl::AtomicSignalFence(sl::AcqRel);

        return prev;
    }

    /* Similar to `RaiseIpl()` but it tolerates the local IPL already being at
     * `target` level. The local IPL before the call is returned so it can be
     * restored via a call to `LowerIpl()`.
     */
    SL_ALWAYS_INLINE
    Ipl EnsureIpl(Ipl target)
    {
        const auto prev = static_cast<Ipl>(HwGetIplWord() & IplWordLevelMask);
        NPK_ASSERT(target >= prev);

        HwSetIpl(target);
        sl::AtomicSignalFence(sl::AcqRel);

        return prev;
    }

    namespace Private
    {
        void LowerIplSlowPath(Ipl target);
    }

    /* Strict lowers the local cpu's IPL to `target`, unmasking any activity
     * that held off at higher levels. Any work at the newly unmasked levels is
     * performed before this function returns.
     */
    SL_ALWAYS_INLINE
    void LowerIpl(Ipl target)
    {
        auto word = HwGetIplWord();
        const Ipl current = static_cast<Ipl>(word & IplWordLevelMask);
        NPK_ASSERT(target < current);

        const auto pendingMask = [](Ipl target) -> auto
        {
            switch (target)
            {
            case Ipl::Passive:
                return IplWordAlarmBit | IplWordDpcBit | IplWordWaitableBit
                    | IplWordRcuBit | IplWordSwitchBit;

            case Ipl::Dpc:
                return IplWordAlarmBit;

            default:
                return uint32_t {};
            }
        }(target);

        if (current < Ipl::Tlb && (word & pendingMask) == 0)
        {
            const auto newWord = (word & ~IplWordLevelMask) | (IplWord)target;
            if (HwCompareExchangeIplWord(word, newWord))
                return;
        }

        Private::LowerIplSlowPath(target);
    }

    /* Similar to `LowerIpl()` but it tolerates the local IPL already being at
     * `target` level, companion function to EnsureIpl.
     */
    SL_ALWAYS_INLINE
    void RestoreIpl(Ipl target)
    {
        const auto prev = static_cast<Ipl>(HwGetIplWord() & IplWordLevelMask);
        if (target == prev)
            return;

        LowerIpl(target);
    }

    /* Acquires the lock, must be called at IPL <= max IPL of lock.
     */
    template<Ipl max, Ipl min>
    inline void IplSpinLock<max, min>::Lock()
    {
        const auto lastIpl = CurrentIpl();
        if (lastIpl > max || min > lastIpl)
            Panic("Bad IPL when acquiring IplSpinLock", nullptr);

        if (lastIpl < max)
            RaiseIpl(max);

        lock.Lock();
        prevIpl = lastIpl;
    }

    /* TryAcquire version of `IplSpinLock::Lock()`. Attempts to acquire the lock
     * once before returning. Returns whether the lock was successfully acquired
     * or not.
     */
    template<Ipl max, Ipl min>
    inline bool IplSpinLock<max, min>::TryLock()
    {
        const auto lastIpl = CurrentIpl();
        if (lastIpl > max || min > lastIpl)
            Panic("Bad IPL when trying to acquire IplSpinLock", nullptr);

        if (lastIpl < max)
            RaiseIpl(max);
        const bool success = lock.TryLock();

        if (!success)
        {
            if (lastIpl < max)
                LowerIpl(lastIpl);
        }
        else
            prevIpl = lastIpl;

        return success;
    }

    /* Releases the lock and restores the local IPL to the level it was at when
     * the lock was acquired.
     */
    template<Ipl max, Ipl min>
    inline void IplSpinLock<max, min>::Unlock()
    {
        const auto lastIpl = prevIpl;
        lock.Unlock();

        if (lastIpl < max)
            LowerIpl(lastIpl);
    }

    /* Resets and initializes a DPC instance struct.
     */
    NpkStatus ResetDpc(Dpc* dpc, DpcEntry func, void* arg, bool force);

    /* Queues a DPC for execution on the current cpu. This function can be
     * called at any level: if run from below IPL::DPC, it will raise the local
     * ipl and execute the DPC immediately.
     */
    void QueueDpc(Dpc* dpc);

    /* Only safe to call if DPC is not queued on the current CPU, can be called
     * at any IPL.
     */
    void SpinUntilDpcCompleted(Dpc* dpc);

    /* Resets a work item struct to it's initial (usable) state, this function
     * can be called on an idle struct or one that has been zero-initialized.
     * This function has no IPL requirement.
     */
    NpkStatus ResetWorkItem(WorkItem* item, WorkItemEntry func, void* arg);

    /* Places a work item in a queue, optionally on a specific cpu. This
     * function can be called on idle or executing work items (a work item can
     * re-queue itself while running). Work item functions are allowed to take
     * mutexes and otherwise block, but they are not recommended for waiting on
     * long-running tasks. This function has no IPL requirement.
     */
    NpkStatus QueueWorkItem(WorkItem* item, sl::Opt<CpuId> who);

    /* This functions only returns when `item` has been marked as idle, meaning
     * it's not queued anywhere and is not currently executing.
     * The `spin` flag determines if this function busy waits on the work item,
     * or uses a blocking wait. If called with `spin = false`, it must be done
     * so at passive IPL, otherwise there is no IPL requirement.
     */
    NpkStatus WaitUntilWorkItemComplete(WorkItem* item, bool spin);

    /* Requests cancellation of a work item: if the item is queued or pending
     * execution the item is skipped, if the item is executing already it is
     * allowed to complete. The `wait` and `spin` arguments control when this
     * function returns: `wait` determines if the function should ensure the
     * work item has finished before returning, `spin` determines how the wait
     * happens (`spin = true` spins, `spin = false` uses blocking).
     * There is no IPL requirement for this function unless 
     * `wait = true, spin = false` is passed, in which can the caller must be
     * at passive IPL.
     */
    NpkStatus CancelWorkItem(WorkItem* item, bool wait, bool spin);

    /* Get access to some cpu-local variables of another cpu. This can be an
     * expensive operation, best used sparingly.
     */
    RemoteCpuStatus* RemoteStatus(CpuId who);

    /* Resets a mail item and initializes callback and completion elements.
     */
    NpkStatus ResetMail(SmpMail* mail, MailFunction func, void* arg,
        const Completion& onComplete);

    /* Queue a function to run on a remote cpu, mail is processed at interrupt
     * IPL and can be a heavy primitive to use. For less-than-urgent work
     * consider using a work item.
     * Returns whether the mail was successfully delivered, and this function
     * can fail. If the caller is waiting on an action or result of this mail
     * they should check the return value to ensure it was actually sent.
     */
    NpkStatus SendMail(CpuId who, SmpMail* mail);

    /* Ensures instruction caches are synchronized on all cpus in the current
     * domain, for address ranges between `base` and `base + length`.
     * If a non success code is returned caches cannot be assumed in-sync,
     * so the caller must handle that.
     *
     * Must be called at passive IPL.
     */
    NpkStatus SyncInstructionCaches(uintptr_t base, size_t length);

    /* Attempts to freeze all other cpus in the system. Upon success it will
     * returns the number of frozen cpus +1 (read: total number of cpus in the
     * system, since current cpu isn't counted as being frozen). Once frozen,
     * `RunOnFrozenCpus()` can be used to execute commands across all cpus, and
     * `ThawAllCpus()` must be called to resume normal system operation.
     * Calling this function does not modify the local IPL.
     * If another cpu has already begun a freeze, the behaviour depends on
     * `allowDefer`. If `allowDefer` is set, this function will let the current
     * cpu become frozen and will try to initiate a freeze again after becoming
     * thawed. If `allowDefer` is cleared, this functions returns immediately
     * with a value of 0, indicating no cpus were frozen. The caller should
     * ensure that this cpu eventually ends up frozen (lowering IPL is often
     * enough).
     */
    size_t FreezeAllCpus(bool allowDefer);

    /* Unfreezes all other cpus in the system, enabling them to continue normal
     * execution.
     */
    void ThawAllCpus();

    /* Synchronously runs a function on all frozen cpus. If no cpus are frozen
     * (`FreezeAllCpus()` has not been called) this function does nothing.
     * This function is not reentrant, but can practically only be called
     * from the cpu that called `FreezeAllCpus()`.
     * If `includeSelf` is set, `What` will also run on the local cpu.
     * The callback function must not modify the current IPL or interrupt state.
     */
    void RunOnFrozenCpus(void (*What)(void* arg), void* arg, bool includeSelf);

    /* Similar to `RunOnFrozenCpus()` but only targets a single CPU. 
     */
    void RunOnFrozenCpu(CpuId who, void (*What)(void* arg), void* arg);
    
    /* Switches the bucket that the local cpu's elapsed time is attributed to,
     * closing the time spent since the previous switch against the old bucket
     * (and the running thread) before the new one takes over. 
     * Returns the previously active bucket, so callers can restore it once 
     * their accounting window is over.
     * Safe to call at any IPL.
     */
    CycleAccount SetCycleAccount(CycleAccount who);

    /* Attempts to obtain the cycle accounting data for the specified cpu.
     * Can be called any IPL.
     */
    NpkStatus GetCycleAccounting(CycleAccountStats& outStats, CpuId who);

    /* Initializes a clock event (`event`) with an expiry time and completion
     * target. The `period` argument allows for the event to re-arm with itself
     * unless cancelled with the specified period. If `period` has 0 for either
     * field of the count, it is ignored and the event is treated as a oneshot.
     * Note that if `period` is too small (sub nanosecond range) it may be
     * rejected due to conversion limitations.
     * Can be called at any IPL.
     */
    NpkStatus ResetClockEvent(ClockEvent* event, sl::TimePoint expiry,
        sl::TimeCount period, const Completion& completion);

    /* Arms `event` and places it in the local clock event queue. Events with
     * expiry times in the past are still placed in the queue and completed
     * next time the queue is observed.
     * Note that the event must have been reset before being passed to this
     * function, or it will be rejected.
     * Must be called at or below alarm IPL.
     */
    NpkStatus AddClockEvent(ClockEvent* event);

    /* Attempts to cancel a clock event, this function returns when it is
     * certain the clock event is no longer is any queues and returns a
     * status describing the event's state before cancellation. Note this
     * function makes no guarantees about the state of a clock event's 
     * completion: that may be pending and synchronizing with it is left to
     * the caller.
     * Must be called at or below alarm IPL if the event is queued on the
     * current cpu, or at passive IPL otherwise. If unsure where the event is
     * queued, call this function at passive IPL.
     * This function returns `NotAvailable` if the event was already idle,
     * `TooLate` if the event has expired (and the callback has either executed
     * or is about to and cannot be cancelled), or `Success` if the event was
     * removed from a queue.
     */
    NpkStatus CancelClockEvent(ClockEvent* event);

    /* Returns (as a best effort) the expiry time of the next clock event for
     * the current cpu, if any.
     * Must be called at or below alarm IPL.
     */
    sl::Opt<sl::TimePoint> NextClockEvent();

    /* Marks the start of a monitored section of threaded code that must
     * complete within a time budget. The `vigil` argument stores monitor state
     * and must live until `EndVigil` is called, `budget` is the allowed
     * time, and `overrun` is the handler that runs if the budget is consumed
     * before `EndVigil()` is called.
     * Vigils are attached to a thread and are best effort. Vigil overruns can
     * only be detected while the thread is below `Alarm` IPL, so sections that
     * spend time at or above that level will still be monitored but their
     * overrun wont be noticed until they lower below that level.
     *
     * Vigils can also nest and their budgets are consumed in parallel.
     * Budget is counted against the wall clock, not against thread runtime, so
     * a thread that blocks or is preempted can overrun that way. Threads that
     * overrun while blocked will be woken so their overrun function can run,
     * preempted threads report next time they run.
     *
     * If an error is returned, `EndVigil()` should not be called on `vigil`
     * until another successful call to `BeginVigil()` on it.
     * Must be called at or below DPC IPL.
     */
    NpkStatus BeginVigil(Vigil& vigil, sl::TimeCount budget,
        VigilOverrun overrun);

    /* Marks the end of a monitored section by `vigil`, and it must be the
     * innermost vigil of the thread.
     * Same IPL requirements as `BeginVigil()`.
     */
    void EndVigil(Vigil& vigil);

    /* Reads and converts a config string's text into a useful enum value.
     * If the key is unrecognised or absent, `defaultValue` is returned. If no
     * default is given, `Panic` is returned instead, or `Log` if the debugger
     * is active on the current system. No IPL requirement.
     */
    VigilAction ReadVigilActionConfig(sl::StringSpan key,
        sl::Opt<VigilAction> defaultValue = {});

    /* Returns the current wall clock time. Safe to call at any IPL.
     */
    sl::TimePoint GetTime();

    /* Returns the offset applied to the monotonic clock to determine wall time.
     * Safe to call at any IPL.
     */
    sl::TimePoint GetTimeOffset();

    /* Sets the offset applied to the monotonic clock when wall clock time is
     * desired, the result of this is available as `GetTime()`.
     * Can be called at any IPL.
     */
    void SetTimeOffset(sl::TimePoint offset);

    /* Reads and returns the system's monotonic clock, the returned value is
     * not affected by the time offset like `GetTime()` is.
     * May be called at any IPL.
     */
    SL_ALWAYS_INLINE
    sl::TimePoint GetMonotonicTime()
    {
        return HwReadTimestamp();
    }

    /* Sets the backing store used by the kernel config manager. This is usually
     * the command line provided by the bootloader, but is not required to be.
     * The backing store is referenced, not copied, so it must be available
     * until the next call to `SetConfigStore()`. The `noLog` argument can be
     * used to suppress logging during this function so that it may be called
     * before logging is initialized. Safe to call at any IPL.
     */
    void SetConfigStore(sl::StringSpan store, bool noLog);

    /* If the current config store contains an element with a matching `key`,
     * this function returns the stored value interpreted as an unsigned 
     * integer. Otherwise it returns `defaultValue`. No IPL requirement.
     */
    size_t ReadConfigUint(sl::StringSpan key, size_t defaultValue);

    /* Similar to `ReadConfigUint()` but the stored value is returned as text
     * data rather than being interpreted as an unsigned integer. If no matching
     * config element is present in the store, `defaultValue` is returned.
     * No IPL requirement.
     */
    sl::StringSpan ReadConfigString(sl::StringSpan key,
        sl::StringSpan defaultValue);

    /* Returns the physical address for the configuration root type, if that
     * type is present on this system. Can be called at any IPL.
     */
    sl::Opt<Paddr> GetConfigRoot(ConfigRootType type);

    /* Attempts to find the first ACPI table with the matching `signature`.
     * Can be called at any IPL.
     */
    sl::Opt<sl::Sdt*> GetAcpiTable(sl::StringSpan signature);

    /* If EFI runtime services are available and have been successfully
     * enabled on this system, this function returns a pointer to the runtime
     * services table in kernel virtual memory.
     * Otherwise an empty opt is returned. Can be called at any IPL.
     */
    sl::Opt<sl::EfiRuntimeServices*> GetEfiRtServices();

    /* Attempts to lookup the `struct PageInfo` for `paddr`. Note that `paddr`
     * must be a valid address of usable memory, one that originated from a 
     * call to `AllocPage()`. This function does not enforce this requirement,
     * and may return non-null but junk values if `paddr` is invalid.
     * No IPL requirement.
     */
    SL_ALWAYS_INLINE
    PageInfo* LookupPageInfo(Paddr paddr)
    {
        const size_t index = (paddr - sysDomain0.physOffset) >> PfnShift();

        return &sysDomain0.pfndb[index];
    }

    /* Inverse of `LookupPageInfo()`, also no IPL requirement.
     */
    SL_ALWAYS_INLINE
    Paddr LookupPagePaddr(PageInfo* info)
    {
        const Paddr paddr = (info - sysDomain0.pfndb) << PfnShift();

        return paddr + sysDomain0.physOffset;
    }

    SL_ALWAYS_INLINE
    uint32_t PfndbIndex(const PageInfo* page)
    {
        return static_cast<uint32_t>(page - sysDomain0.pfndb) + 1;
    }

    SL_ALWAYS_INLINE
    PageInfo* PfndbEntry(uint32_t index)
    {
        return &sysDomain0.pfndb[index - 1];
    }

    SL_ALWAYS_INLINE
    bool PageHasFlag(const PageInfo* page, PageVmFlag flag)
    {
        const uint16_t bit = 1 << static_cast<unsigned>(flag);

        return (page->flags.Load(sl::Relaxed) & bit) != 0;
    }

    SL_ALWAYS_INLINE
    void PageSetFlag(PageInfo* page, PageVmFlag flag)
    {
        const uint16_t bit = 1 << static_cast<unsigned>(flag);
        page->flags.FetchOr(bit, sl::Relaxed);
    }

    SL_ALWAYS_INLINE
    void PageClearFlag(PageInfo* page, PageVmFlag flag)
    {
        const uint16_t bit = 1 << static_cast<unsigned>(flag);
        page->flags.FetchAnd(static_cast<uint16_t>(~bit), sl::Relaxed);
    }

    /* Returns whether `paddr` has a valid page info struct, implying that the 
     * paddr is runtime usable ram (although this is not necessarily true).
     * If this function returns true it means it is safe to pass `paddr` to
     * the `LookupPageInfo()` and `LookupPagePaddr()` functions.
     */
    SL_ALWAYS_INLINE
    bool PaddrHasPageInfo(Paddr paddr)
    {
        const Paddr offset = paddr - sysDomain0.physOffset;
        if ((offset >> PfnShift()) >= sysDomain0.pfndbCount)
            return false;

        auto page = LookupPageInfo(paddr);

        return !PageHasFlag(page, PageVmFlag::Poison);
    }

    /* Returns whether `paddr` corresponds to a zero page for the current
     * domain. Assumes `paddr` is managed by the current domain.
     */
    SL_ALWAYS_INLINE
    bool IsZeroPage(Paddr paddr)
    {
        return paddr == sysDomain0.zeroPage;
    }

    /* returns whether `paddr` corresponds to a bogus page for the current
     * domain. Assumes `paddr` is managed by the current domain.
     */
    SL_ALWAYS_INLINE
    bool IsBogusPage(Paddr paddr)
    {
        return paddr == sysDomain0.bogusPage;
    }

    /* Helper function for accessing `PageInfo::owner` field, which is a
     * tagged pointer. This function returns the usable pointer stored in
     * `info->owner` and the type of the pointed at value in `outType`.
     */
    SL_ALWAYS_INLINE
    void* PageInfoGetVmOwner(PageVmOwnerType& outType, PageInfo* info)
    {
        const auto ptr = info->owner.Load(sl::Acquire);
        outType = static_cast<PageVmOwnerType>(ptr & PageVmOwnerTypeMask);

        return reinterpret_cast<void*>(ptr & ~PageVmOwnerTypeMask);
    }

    /* Helper function for accessing `PageInfo::owner` field, which is a
     * tagged pointer. This function constructs the tagged pointer for a page
     * info struct from `ptr` and `type`, and stores it into `info->owner`.
     */
    SL_ALWAYS_INLINE
    void PageInfoSetVmOwner(PageInfo* info, void* ptr, PageVmOwnerType type)
    {
        auto value = reinterpret_cast<uintptr_t>(ptr);
        NPK_ASSERT((value & PageVmOwnerTypeMask) == 0);

        value |= static_cast<decltype(value)>(type);

        info->owner.Store(value, sl::Release);
    }

    /* Returns the system domain for the current cpu.
     */
    SystemDomain& MySystemDomain();

    /* Returns the software assigned id of the current cpu, relative to the
     * base cpu id for current system domain.
     */
    SL_ALWAYS_INLINE
    CpuId MyRelativeCoreId()
    {
        return MyCoreId() - MySystemDomain().smpBase;
    }

    /* Attempts to allocate a page of zero-filled usable memory.
     * If `canFail` is set, the function returns `nullptr` upon exhaustion,
     * otherwise it waits for a reclaimer to produce one. 
     * The failing form may be called at passive or dpc IPL, the infalliable
     * form must be called at passive IPL and with no page owner locks held
     * to prevent deadlocks.
     */
    PageInfo* AllocPage(bool canFail);

    /* Returns memory pressure counters for the current `SystemDomain`.
     */
    MemoryPressure GetMemoryPressure();

    /* Returns where the current system domain is low (but not critically so)
     * on pages. This call is cheap and advisory only, intended for best effort
     * policy decisions.
     */
    bool MemoryIsLow();

    /* Returns whether current system domain is critically low on pages. See
     * the description of `SystemDomain::pressure::minPages` for the effects
     * of this state.
     */
    bool MemoryIsCritical();

    /* Asks the trimmer to try reclaim an additional `pages` count beyond the
     * high level. This is a hint to say there is a caller wanting to allocate
     * `page`-count pages, so it's purely advisory. Domain-wide debt is reset
     * per trim cycle.
     * Safe to call at any IPL.
     */
    void AddPageDebt(size_t pages);

    /* Blocks the current thread until pages are available for general use
     * (i.e. the trimmer has lifted the free count > minPages) or the timeout.
     * Callers of this function may not see any memory available by the time try
     * to allocate again and should be prepared to call this function in a loop.
     *
     * Must be called at passive IPL and with no VM owner or range locks held.
     */
    NpkStatus WaitForPages(sl::TimeCount timeout);

    /* Marks a page (and its PageInfo metadata) as no longer in use and free for
     * use by the rest of the system.
     */
    void FreePage(PageInfo* page);

    /* Similar to `FreePage()`, but accepts a list of pages. Note `PageList`
     * uses the memory management subsystem hook in `struct PageInfo`, meaning
     * these pages cannot be in use by that subsystem.
     * All free pages will be removed from the list.
     */
    void FreePageList(PageList& pages);

    /* Attempts to copy `buffer.Size()` bytes into the memory specified by
     * `buffer` from the physical memory range starting at `base`.
     * Returns the number of bytes copied, which may be less than 
     * `buffer.Size()`.
     * This function is not safe to use on non-ram types of memory as access
     * widths used are unspecified.
     */
    size_t CopyFromPhysical(Paddr base, sl::Span<char> buffer);

    /* Attempts to retrieve a mapping for access to the page at `paddr`, which
     * must be page-aligned; an unaligned address yields an invalid reference.
     * On success the returned struct will have a non-null `vaddr` field, the
     * `paddr` field contains the same value as the `paddr` argument.
     *
     * The mapping only exists until the nearest page boundary either side of
     * `paddr` and until the returned struct has its destructor called. The
     * mapping is local to this cpu, and therefore callers should ensure it is
     * accessed only on the core it was minted on. This function must also be
     * called at DPC IPL, which causes preemption to be disabled.
     *
     * Note that this mechanism is only intended for general purpose memory
     * types (e.g. firmware or system provided data). It's not safe to use this
     * for accessing devices or other mmio as no caching control is provided to
     * the caller.
     */
    PageAccessRef AccessPage(Paddr paddr);

    /* Manually call the destructor for a page access struct. After calling
     * this function `*ref` is considered invalid and should not be used.
     * 
     * Must be called at DPC IPL.
     */
    void DestroyPageAccess(PageAccessRef* ref);

    /* Sugar function: Gets the paddr for `page` and calls `AccessPage(paddr)`.
     */
    SL_ALWAYS_INLINE
    PageAccessRef AccessPage(PageInfo* page)
    {
        return AccessPage(LookupPagePaddr(page));
    }

    /* Updates the relative performance and efficiency values for a specific
     * cpu. These values server as hints to the scheduler.
     * This function is intended for use by the hardware layer or system specific
     * drivers that can obtain this information. The set details remain until
     * this function is called again or the system is reset, they do remain
     * across sleep states and individual cores being powered on/off.
     */
    void SetCpuPerformanceData(CpuId who, uint8_t performance,
        uint8_t efficiency);

    /* Resets a thread context. The thread must be a dead (freshly allocated or
     * exited) state for this call to succeed. After a successful reset the 
     * thread can be initialized with `PrepareThread()` and friends.
     */
    NpkStatus ResetThread(ThreadContext* thread);

    /* Prepares a (reset) thread context for execution. The `entry`, `arg` and
     * `stack` arguments should be self explanatory, `affinity` is optional and
     * gives the thread context a hard affinity for the specified cpu core, 
     * which is applied the first time the thread is scheduled.
     * Must be called at or below DPC IPL.
     */
    NpkStatus PrepareThread(ThreadContext* thread, uintptr_t entry,
        uintptr_t arg, uintptr_t stack, sl::Opt<CpuId> affinity);

    /* Must be called at passive IPL with no locks held. This function does not
     * return and terminates the current thread. The exit code (`code`) is
     * stored for later retrieval, and is opaque to this function (i.e it's just
     * data, no observable changes).
     */
    [[noreturn]]
    void ExitThread(size_t code);

    /* Must be called at passive IPL. Voluntarily ends the current thread's
     * control of the current cpu, this function will eventually return when
     * the thread later resumes execution. Note that this is not a wait, no
     * control over when the thread resumes is provided.
     */
    void Yield();

    /* Must be called at passive or dpc IPL. This function moves `thread` from
     * the standby state to the ready state, and prepares it for execution by
     * placing into a cpu's run queue.
     */
    void EnqueueThread(ThreadContext* thread);

    /* Sets the niceness value for a thread. See `MinNiceness`, `MaxNiceness`,
     * and `BaseNiceness` for the meanings of nice values.
     */
    void SetThreadNiceness(ThreadContext* thread, uint8_t value);

    /* Sets the base priority of a thread, see `xyzPriority` values at the top
     * of Core.hpp for related info.
     */
    void SetThreadPriority(ThreadContext* thread, uint8_t value);

    /* Pins a thread a thread to the specified cpu. Pinning may not take effect
     * until the next time the thread is executed, e.g. if the thread is
     * currently running and has disabled preemption it will not migrate cpus
     * until it re-enables preemption.
     */
    void SetThreadAffinity(ThreadContext* thread, CpuId who);

    /* Sets the power *hint* for a thread, which affects which effects the
     * preferred cpus when scheduling this thread. Changes to this hint may not
     * take effect immediately.
     * Must be called at passive IPL.
     */
    void SetThreadPowerHint(ThreadContext* thread, PowerHint hint);

    /* Removes the pinned status of `thread`, allowing it migrate cpus again.
     */
    void ClearThreadAffinity(ThreadContext* thread);

    /* Attempts to get the current niceness value of `thread`.
     */
    sl::Opt<uint8_t> GetThreadNiceness(ThreadContext* thread);

    /* Attempts to get the current base priority of `thread`. This is the value
     * previously set by a call to `SetThreadPriority()` and may be lower
     * than the thread's effective priority.
     */
    sl::Opt<uint8_t> GetThreadPriority(ThreadContext* thread);

    /* Attempts to get the current effective priority of `thread`. This may be
     * base priority or a higher value based on priority boosts applied to
     * the thread.
     */
    sl::Opt<uint8_t> GetThreadEffectivePriority(ThreadContext* thread);

    /* Attempts to get cpu affinity and pinned status for `thread`. The valid
     * state of the return value also applies to `pinned`. If `pinned` is
     * cleared upon return, the affinity value is a hint of where the thread
     * may execute next, based on the last cpu it ran on.
     */
    sl::Opt<CpuId> GetThreadAffinity(ThreadContext* thread, bool& pinned);

    /* Attempts to get the current power hint for `thread`.
     */
    sl::Opt<PowerHint> GetThreadPowerHint(ThreadContext* thread);

    /* Attempts to cancel a preparing or ongoing wait operation for a thread.
     * Returns whether a wait was successfully cancelled or not. Waiting
     * threads will be woken with an `Aborted` status.
     * Safe to call at any IPL.
     */
    NpkStatus CancelWait(ThreadContext* thread);

    /* Must be called from passive IPL. Blocks the calling thread until the
     * waitables in `what` can be acquired, or until `timeout` expires.
     * The `entries` array must be caller-allocated with at least `what.Size()`
     * elements. For `SxMutex` type waitables, the corresponding entry's
     * `isExclusive` field must be pre-set by the caller before this call.
     * The `timeout` argument is a relative duration, passing `sl::NoTimeout`
     * blocks indefinitely. A zero-tick count makes a single non-blocking
     * acquisition attempt, returning `Timeout` if no waitable can be acquired
     * immediately.
     * The `reason` argument is an optional debug label recorded in the thread's
     * wait state while blocked.
     * Returns `Timeout` if the deadline expired before any waitable was
     * acquired, `Aborted` if the wait was cancelled via `CancelWait()`, or
     * `Reset` if a waitable was reset while the thread was blocked.
     */
    NpkStatus WaitMany(sl::Span<Waitable*> what, WaitEntry* entries,
        sl::TimeCount timeout, sl::StringSpan reason = {});

    /* Must be called from passive IPL. Convenience wrapper around `WaitMany()`,
     * all other notes are identical.
     */
    NpkStatus WaitOne(Waitable* what, WaitEntry* entry, sl::TimeCount timeout,
        sl::StringSpan reason = {});

    /* Must be called from passive IPL. Prepares `what` for use as a condition,
     * initializing it with `tickets` as the countdown value. Any threads
     * currently waiting on this object are woken with a `Reset` status.
     * While the ticket count is non-zero, waiting threads block; once it
     * reaches zero (via calls to `SetCondition()`) all current and future
     * waiters are immediately satisfied until the condition is reset again.
     * Returns `Busy` if the waitable is currently held as a mutex or sxmutex
     * and cannot safely be repurposed.
     * The reset includes a full atomic fence.
     */
    NpkStatus ResetCondition(Condition* what, size_t tickets);

    /* Must be called from passive IPL. Prepares `what` for use as a timer,
     * recording `expiry` as the initial absolute fire time. Any threads
     * currently waiting are woken with a `Reset` status. The timer does not
     * begin counting until `SetTimer()` is called; `ResetTimer()` only
     * establishes the type and initial state.
     * Returns `Busy` if the waitable is currently held and cannot be reset.
     */
    NpkStatus ResetTimer(Timer* what, sl::TimePoint expiry);

    /* Must be called from passive IPL. Prepares `what` for use as a blocking
     * mutex (semaphore), setting `tickets` as the initial number of available
     * acquisitions. Any threads currently waiting are woken with a `Reset`
     * status.
     * Returns `Busy` if the waitable is currently held as a mutex.
     */
    NpkStatus ResetMutex(Mutex* what, size_t tickets);

    /* Must be called from passive IPL. Prepares `what` for use as a shared/
     * exclusive mutex, initializing it to the unheld state. Any threads
     * currently waiting are woken with a `Reset` status.
     * Returns `Busy` if the sxmutex is currently held in any mode (shared or
     * exclusive) and cannot safely be reset.
     */
    NpkStatus ResetSxMutex(SxMutex* what);

    /* Can be called from any IPL. Decrements the ticket count of `what` by
     * `count`, stopping at zero. If this brings the count to zero, all waiting
     * threads are woken and future waits will be satisfied immediately until
     * the condition is reset. If the ticket count stays above zero, no threads
     * are woken. Once at zero, further signals do nothing.
     */
    void SetCondition(Condition* what, size_t count = 1);

    /* Can be called from any IPL. Sets the ticket count of `what` to value.
     * If `value` is zero, all waiting threads are woken and future waits will
     * be immediately satisfied until the condition is reset. If `value` is
     * non-zero no threads are woken and no waits are satisfied.
     */
    void SetConditionTo(Condition* what, size_t value);

    /* Must be called from passive IPL. Arms `what` to fire at the expiry
     * recorded during `ResetTimer()`. If `expiry` has a value it overrides
     * the previously stored expiry before arming.
     * Has no effect if the timer has already fired; it must be reset via
     * `ResetTimer()` before it can be armed again.
     */
    void SetTimer(Timer* timer, sl::Opt<sl::TimePoint> expiry);

    /* Must be called from passive IPL. Blocks the calling thread until
     * `mutex` can be acquired, or until `timeout` expires. On success the
     * calling thread becomes the recorded owner.
     * The `timeout` and `reason` arguments have the same semantics as in
     * `WaitMany()`.
     */
    NpkStatus AcquireMutex(Mutex* mutex, sl::TimeCount timeout,
        sl::StringSpan reason = {});

    /* Can be called from any IPL. Releases `mutex` and wakes at most one
     * waiting thread, which will then compete to acquire it.
     */
    void ReleaseMutex(Mutex* mutex);

    /* Returns whether `mutex` is held by the current thread, as a best effort.
     * It will only be wrong in the safe direction: `true` is reliable, `false`
     * is not.
     * Safe at any IPL.
     */
    bool MutexHeldByCaller(Mutex* mutex);

    /* Must be called from passive IPL. Acquires `mutex` for shared access.
     * Multiple threads may hold an sxmutex shared simultaneously. Blocks if
     * an exclusive holder exists, or if there are pending exclusive waiters
     * and this thread is not yet queued (to prevent starvation of exclusive
     * waiters).
     * The `timeout` and `reason` arguments have the same semantics as in
     * `WaitMany()`.
     */
    NpkStatus AcquireSxMutexShared(SxMutex* mutex, sl::TimeCount timeout,
        sl::StringSpan reason = {});

    /* Must be called from passive IPL. Acquires `mutex` for exclusive access.
     * Only one thread may hold an sxmutex exclusive at a time, and it must
     * wait until both the exclusive-held flag and all shared holders are clear.
     * The `timeout` and `reason` arguments have the same semantics as in
     * `WaitMany()`.
     */
    NpkStatus AcquireSxMutexExclusive(SxMutex* mutex, sl::TimeCount timeout,
        sl::StringSpan reason = {});

    /* Can be called from any IPL. Releases one shared hold on `mutex`. If this
     * was the last holder (no other shared holds and no exclusive hold), 
     * waiting threads will be considered for wakeup.
     */
    void ReleaseSxMutexShared(SxMutex* mutex);

    /* Can be called from any IPL. Releases the exclusive hold on `mutex` and
     * wakes waiting threads.
     */
    void ReleaseSxMutexExclusive(SxMutex* mutex);

    /* Resets and initializes the internal state word of a completion.
     * Must be called on a completion before handing to any componenets that
     * may call `NotifyCompletion()` on it.
     * Safe to call at any IPL.
     */
    NpkStatus ResetCompletion(Completion& comp, CompletionType type,
        void* data);

    /* The exact meaning of this function varies depending on the type of the
     * completion target, but the intent is it queues the target for execution.
     * For example, a Condition target is signalled, a Dpc target is enqueued
     * to the local pending DPC list.
     * The important part is that this function only *queues* the target for
     * running, the target is never run directly inline: it may still appear
     * to run inline for external reasons however. If this behaviour is 
     * undesired its the caller's responsiblity to ensure this can't happen.
     *
     * Safe to call at any IPL.
     */
    void NotifyCompletion(CompletionTarget target);

    /* Resets and initializes an EBR domain with the specified number of
     * actors (`actorCount`). The `nudge` callback is the function used to
     * prompt an actor for their attention, with the intent that they nudge
     * the domain `dom` asap rather than at their own pace.
     *
     * Must be called at passive IPL.
     */
    NpkStatus ResetEbrDomain(EbrDomain& dom, size_t actorCount, 
        EbrNudgeActor nudge);

    /* Notifies the EBR engine that actor `who` is quiescent and updates the
     * actors epoch to match the domain's epoch.
     */
    void NudgeEpoch(EbrDomain& dom, size_t who);

    /* Notifies the EBR engine that actor `who` is entering an extended
     * quiescent state where it will not access any EBR managed pointers
     * until the next call to `ExitNoEpochState()`.
     */
    void EnterNoEpochState(EbrDomain& dom, size_t who);

    /* Undoes the effects of the previous call to `EnterNoEpochState()`: meaning
     * the actor identified by `who` is no longer idle and may acquire EBR
     * managed pointers - so the engine should consider this actor when retiring
     * epochs.
     */
    void ExitNoEpochState(EbrDomain& dom, size_t who);

    /* Queues `item` on the specified actor (`who`) to be excuted when all 
     * actors in the domain have passed the current domain epoch. Note that the
     * item's callback is not necessarily run by the specified actor.
     *
     * The caller is responsible for ensuring any resources `item->callback`
     * wants to release have already been made unobtainable before this call.
     * The EBR engine ensures existing consumers have finished with the resource
     * but it does not prevent new ones obtaining it in the meantime.
     */
    NpkStatus EbrCall(EbrDomain& dom, size_t who, EbrItem* item);

    /* Must be called at passive IPL, this function waits until a full epoch
     * has elapsed on the target domain. This is done via a callback item on
     * the actor `who`. Typically the actor should the local one, but it is not
     * required to be. This is equivalent to an `EbrCall()` which the caller
     * waits on the completion of.
     * If `expedited` is set all other actors in the domain are nudged to
     * reduce the latency of this wait. If clear, actors progress through
     * epochs at their natural rate.
     */
    void EbrSync(EbrDomain& dom, size_t who, bool expedited);

    /* Must be called at passive IPL. This functions waits until all currently
     * outstanding items for `dom` have executed. This requires synchronization
     * with every actor in the domain and is therefore a heavyweight option
     * compared to `EbrSync()`.
     */
    void EbrBarrier(EbrDomain& dom);

    /* Begins an RCU reader-side critical section. When in this section the
     * caller is not allowed to wait or perform any blocking actions, and the
     * RCU engine guarantees that any pointers acquired by `RcuConsume()` will
     * remain valid until a matching call to `RcuReadUnlock()`.
     * This function returns a token that *must* be passed to the matching
     * `RcuReadUnlock()` call. Reader-side locks can be acquired recursively.
     * This function must be called from or at DPC IPL.
     */
    RcuReadToken RcuReadLock();

    /* Marks the end of an RCU read section, requires a token returned from an
     * earlier `RcuReadLock()` call. Any pointers maintained alive by RCU may
     * become invalid after this call unless they are kept alive by another
     * mechanism.
     */
    void RcuReadUnlock(RcuReadToken token);

    /* See `EbrCall()`: the actor is the current cpu.
     */
    NpkStatus RcuCall(RcuItem* item);

    /* See `EbrSync()`: the actor is the current cpu.
     */
    void RcuSync();

    /* See `EbrBarrier()`.
     */
    void RcuBarrier();

    /* Sugar-function: used to correctly update an RCU-managed pointer.
     */
    template<typename T>
    SL_ALWAYS_INLINE
    void RcuPublish(sl::Atomic<T*> ptr, T* value)
    {
        ptr.Store(value, sl::Release);
    }

    /* Sugar-function: used to correct consume/acquire an RCU-managed pointer.
     */
    template<typename T>
    SL_ALWAYS_INLINE
    T* RcuConsume(sl::Atomic<T*> ptr)
    {
        return ptr.Load(sl::Acquire);
    }

    /* Attempts to create an activation, placing a pointer to it in `*outAct` 
     * if successful. The `entry` and `stack` arguments allow for optionally
     * setting these values at creation time (they can be modified later).
     * The `args` argument is similar, note there is a limit to the number of
     * accepted arguments for an activation (see `MaxActivationArgs`).
     * Must be called at passive IPL.
     */
    NpkStatus CreateActivation(Activation** outAct, sl::Opt<uintptr_t> entry, 
        sl::Opt<uintptr_t> stack, sl::Span<uintptr_t> args);

    /* Destroys the activation and any attached resources. Note this does not
     * include the referenced stack as that was provided by the caller. The
     * activation must not be attached to a user context.
     * After calling this function the memory used by the activation is freed
     * should be considered invalid regardless of the return value.
     * Must be called at passive IPL.
     */
    NpkStatus DestroyActivation(Activation* act);

    /* Attaches an activation to a context, placing it as the top-most one for
     * that context. The `act` argument must not already be attached to a user
     * context.
     */
    NpkStatus PushActivation(Activation& act, HwUserContext& context);

    /* Detachs the top-most activation for a context and places it in
     * `*outAct` if success is returned. If an error is returned, `*outAct` is
     * untouched.
     */
    NpkStatus PopActivation(Activation** outAct, HwUserContext& context);

    /* If a context has any attached activations, a pointer to the top-most one
     * is placed in `*outAct` and success if returned. Note that there is no
     * synchronization performed on accessing the user context here, and no
     * lifetime guarantee made about `*outAct`. This is typically fine as this
     * state is protected by a higher level lock, but worth being aware of.
     */
    NpkStatus PeekActivation(Activation** outAct, HwUserContext& context);

    /* If a module blob was provided by the bootloader, this function places 
     * the physical base address and length into its arguments.
     * Returns whether the module blob is available, if a non-success value is
     * returned `outBase` and `outLen` are untouched by this function.
     */
    NpkStatus GetLoaderModule(Paddr& outBase, size_t& outLen);

    /* Performs a MemCopy() operation inside an exception jacket. The jacket is
     * armed for exceptions set in `flags`, see `HwExceptionJacket()` for that
     * mechanism's details. This operation is not atomic, no guarantees about
     * how much data is transferred in case of a recovery are provided.
     * Note that the `flags` argument acts as the return value of the exception
     * jacket call: if an exception was intercepted `flags` will contain it and
     * the returned status is passed through from whatever tripped the jacket.
     */
    NpkStatus JacketedMemCopy(HwExceptionFlags& flags, void* dest,
        const void* src, size_t len);

    /* Similar to `JacketedMemCopy()` but for an `sl::MemSet()` operation.
     */
    NpkStatus JacketedMemSet(HwExceptionFlags& flags, void* dest, int value,
        size_t len);

    /* Performs an atomic load operation to a naturally aligned word of `width`
     * bytes (must be 1, 2, 4; 8 is supported if the platform supports it).
     * All buffers (`out` `target` are expected to hold `width` bytes.
     *
     * Memory order must not be Release or AcqRel.
     */
    NpkStatus JacketedAtomicLoad(HwExceptionFlags& flags, void* out,
        const void* target, size_t width, sl::MemoryOrder order = sl::SeqCst);

    /* Similar to `JacketedAtomicLoad()` but performs a store.
     * Memory order must not be Acquire or AcqRel.
     */
    NpkStatus JacketedAtomicStore(HwExceptionFlags& flags, void* target,
        const void* value, size_t width, sl::MemoryOrder order = sl::SeqCst);

    /* Similar to other jacketed atomic operations, this time an exchange.
     * All memory orders are valid.
     */
    NpkStatus JacketedAtomicExchange(HwExceptionFlags& flags, void* target,
        void* value, size_t width, sl::MemoryOrder order = sl::SeqCst);

    /* A strong comare-exchange operation that is jacketed, see
     * `JacketedAtomicLoad()` for details on this family of functions.
     * If the operation failes due to mis-compare `ValueMismatch` is returned.
     */
    NpkStatus JacketedAtomicCompareExchange(HwExceptionFlags& flags,
        void* target, void* expected, const void* value, size_t width,
        sl::MemoryOrder order = sl::SeqCst);

    /* Exchanges the sumac state for the current thread's execution context.
     * Defaults to `on` which prevents kernel accesses to user memory, can be
     * toggled off temporarily to provide access for CopyFromUser() style
     * functions.
     * Note that that fmaily of functions will managed this state internally,
     * and callers can use them without managing the sumac window themselves.
     * While inside of a sumac window threaded code is not allowed to block or
     * wait on anything, but taking faults is ok.
     * Returns the previous sumac state.
     */
    SL_ALWAYS_INLINE
    bool SumacExchange(bool on)
    {
        auto& status = GetCurrentThread()->exec.status;
        const bool prev = !status.Has(ExecStatusFlag::UserAccess);

        if (on)
        {
            HwSumacExchange(true);
            status.Clear(ExecStatusFlag::UserAccess);
        }
        else
        {
            status.Set(ExecStatusFlag::UserAccess);
            HwSumacExchange(false);
        }

        return prev;
    }

    /* Ensures sumac is being enforced, marking the end of a user access region.
     * Returns the previous state of sumac.
     */
    SL_ALWAYS_INLINE
    bool SumacOn()
    {
        return SumacExchange(true);
    }

    /* Bypasses sumac, leaving it unenforced.
     * Returns the previous sumac state.
     */
    SL_ALWAYS_INLINE
    bool SumacOff()
    {
        return SumacExchange(false);
    }

    /* Returns whether sumac is currently enforced (on). Defaults to true if
     * there is no current thread.
     */
    SL_ALWAYS_INLINE
    bool IsSumacOn()
    {
        auto* thread = GetCurrentThread();
        if (thread == nullptr)
            return true;

        const auto inUar = thread->exec.status.Has(ExecStatusFlag::UserAccess);

        return !inUar;
    }

    /* Copies `length` bytes from `source` in the current thread's user space
     * into the kernel buffer at `dest`. Must be called at passive IPL. The
     * caller does not need to open a sumac window, this function manages its
     * own.
     *
     * Faults on user memory are resolved by the vmm (demand paging,
     * copy-on-write).
     * On failure part of the range may already have been copied.
     */
    NpkStatus ReadUserMemory(void* dest, UserReadAddr source, size_t length);

    /* Copies `length` bytes from the kernel buffer at `source` to `dest` in
     * the current thread's user space. Must be called at passive IPL. The
     * caller does not need to open a sumac window, this function manages its
     * own.
     *
     * Faults on user memory are resolved by the vmm (demand paging,
     * copy-on-write).
     * On failure part of the range may already have been written.
     */
    NpkStatus WriteUserMemory(UserWriteAddr dest, const void* source,
        size_t length);

    /* Sets `length` bytes at `dest` in the current thread's user space to
     * `value`. Must be called at passive IPL. The caller does not need to open
     * a sumac window, this function manages its own.
     *
     * Faults on user memory are resolved by the vmm (demand paging,
     * copy-on-write).
     * On failure part of the range may already have been filled.
     */
    NpkStatus FillUserMemory(UserWriteAddr dest, uint8_t value, size_t length);

    /* Atomically loads a word of `width` bytes from `target` in the current
     * user context's address space, storing it in the kernel buffer at `out`.
     * The `width` must be 1, 2, 4 or 8 (if the platform supports this), and
     * `target` must be naturally aligned to `width`.
     * The load has sequentially consistent semantics and the caller does not
     * need to manage a sumac window, this function does that internally.
     * Must be called at passive IPL, faults on user memory are handled
     * transparently.
     */
    NpkStatus LoadUserWord(void* out, UserReadAddr target, size_t width);

    /* Atomically stores a word of `width` bytes to `target` in the current
     * user context's address space, loading it from the kernel buffer at
     * `value`. The `width` must be 1, 2, 4 or 8 (if the platform supports
     * this), and `target` must be naturally aligned to `width`.
     * The store has sequentially consistent semantics and the caller does not
     * need to manage a sumac window, this function does that internally.
     * Must be called at passive IPL, faults on user memory are handled
     * transparently.
     */
    NpkStatus StoreUserWord(UserWriteAddr target, const void* value,
        size_t width);

    /* Attempts an atomic exchange with sequential consistency semantics on
     * `target` in the current user address space, and `value` pointing at a
     * kernel buffer. Both must be aligned to `width`, which determines the size
     * of the exchange (1, 2, 4 or optionally 8 bytes if supported).
     * Must be called at passive IPL and manages its own sumac window, so the
     * caller does not need to handle that.
     *
     * Faults on user memory are resolved transparently.
     */
    NpkStatus ExchangeUserWord(UserRwAddr target, void* value, size_t width);

    /* Attempts a strong atomic compare-exchange with `target` in the current
     * user address space, and `expected` + `value` being kernel buffers.
     * All three targets must be aligned to `width` which determines the op
     * size: it can be 1, 2 or 4 bytes, optionally 8 bytes if the system
     * supports it.
     * If the contents of `expected` and `target` differ the operation fails and
     * `ValueMismatch` is returned, the actual value at the target is placed
     * in `expected`.
     * The operation has sequential consistency ordering for both failure and
     * success cases.
     *
     * Must be called at passive IPL and manages its own sumac window,
     * also transparently handles page faults on user memory.
     */
    NpkStatus CompareExchangeUserWord(UserRwAddr target, void* expected,
        const void* value, size_t width);
}
