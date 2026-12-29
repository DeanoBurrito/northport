#pragma once

#include <Status.hpp>
#include <lib/Atomic.hpp>
#include <lib/Optional.hpp>
#include <lib/Span.hpp>
#include <lib/Flags.hpp>
#include <lib/Time.hpp>
#include <lib/Memory.hpp>
#include <lib/List.hpp>

namespace Npk
{
    /* The IplWord is a combination of the current IPL for a cpu (lowest 8 bits)
     * and a bitmap (high 24 bits) of pending work. The bitmap and it being
     * in the same word as the level allow for a fastpath when lowering IPL.
     */
    using IplWord = uint32_t;

    constexpr IplWord IplWordLevelMask = 0xFF;
    constexpr IplWord IplWordSwitchBit = 1 << 8;
    constexpr IplWord IplWordRcuBit = 1 << 9;
    constexpr IplWord IplWordWaitableBit = 1 << 10;
    constexpr IplWord IplWordDpcBit = 1 << 11;
    constexpr IplWord IplWordAlarmBit = 1 << 12;
    constexpr IplWord IplWordInSwitchBit = 1 << 13;
    constexpr IplWord IplWordWorkMask = static_cast<IplWord>(~IplWordLevelMask);

    /* Interrupt Priority Level. Higher levels preempt and prevent behaviour
     * from lower IPLs occuring until lowered back to that level.
     */
    enum class Ipl : uint8_t
    {
        Passive,
        Dpc,
        Alarm,
        Tlb,
        Interrupt,
    };

    /* Opaque type, represents a virtual address translation set.
     */
    struct HwMap;

    /* Records invalidations and freed pages that a sequence of mmu operations
     * owes, allowing them to be batched into a single shootdown where
     * practical. See the public VM subsystem header for associated functions,
     * and `HwMapUpdate()`, `MapBatchAddRange()`, and `MapBatchFreePage()`.
     */
    struct MapBatch;

    /* Address Space IDentifier: not required to have as many bits as the type
     * used below, the exact bit count cant be known until runtime on some
     * hardware. These are used as an optimization for local TLB ops, as only
     * entries with the matching asid are updated. The exception is when 
     * `AsidNone` (see below) is used, which indicates the operation should
     * affect tlb entries with no asid tag or other flags that would prevent
     * the operation from normally effecting it (x86 global flag).
     *
     * For systems without asid support, the meaning above still carries but 
     * all values that are not `AsidNone` carry the same meaning and touch
     * all regular tlb entries (those that would carry an asid if present).
     */
    using Asid = uint32_t;

    enum class TlbTarget
    {
        /* Targets all entries not associated with any particular ASID.
         */
        Globals,

        /* Same as `Globals` but with a range constraint.
         */
        GlobalsRange,

        /* Targets all entries associated with the specified ASID.
         */
        Space,

        /* Same as `Space` but with a range constraint.
         */
        SpaceRange,

        /* Targets every entry associated with an ASID. This is the interse of
         * `Globals`.
         */
        AllSpaces,

        /* Targets eveything, this is logically `Globals | AllSpaces`.
         */
        Everything,
    };

    /* Describes a TLB flush oepration. Usage of `asid`/`base`/`length` fields
     * depends on the target.
     */
    struct TlbFlushRequest
    {
        TlbTarget target;
        Asid asid;
        uintptr_t base;
        size_t length;
    };

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushSpace(Asid asid)
    {
        return { TlbTarget::Space, asid, 0, 0 };
    }

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushSpaceRange(Asid asid, uintptr_t base,
        size_t length)
    {
        return { TlbTarget::SpaceRange, asid, base, length };
    }

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushGlobals()
    {
        return { TlbTarget::Globals, 0, 0, 0 };
    }

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushGlobalsRange(uintptr_t base, size_t length)
    {
        return { TlbTarget::GlobalsRange, 0, base, length };
    }

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushAllSpaces()
    {
        return { TlbTarget::AllSpaces, 0, 0, 0 };
    }

    SL_ALWAYS_INLINE
    constexpr TlbFlushRequest FlushEverything()
    {
        return { TlbTarget::Everything, 0, 0, 0 };
    }

    /* Opaque type. Represents stored register state before a synchronous
     * exception/trap was fired.
     */
    struct TrapFrame;

    /* Opaque type. Represents arch-specific thread state, enough to save
     * and restore a kernel thread's state. Extended state used by userspace
     * is not required to be part of this structure.
     */
    struct HwThreadContext;

    /* Opaque type. Represents the blackbox that is userspace, including any
     * resources required to manage, enter, and exit it. A user context is
     * implicitly bound to the kernel thread that created it, although a thread
     * can have multiple user contexts at once, they can only be managed by the
     * thread that created them, and only one context can be entered at once.
     * A user context is referenced implicitly once entered via
     * `HwEnterUserContext()`.
     *
     * Note that a user context by itself is useless and trying to enter it will
     * abort. At least one `HwUserActivation` must exist for the user context
     * to be enterable. The activation contains the register image and execution
     * environment needed for the cpu to continue executing in userspace.
     */
    struct HwUserContext;

    /* Forward declaration, see Core.hpp.
     */
    struct ActivationList;

    /* Describes the major reason for an exit from a user mode context.
     */
    enum class HwUserExitType
    {
        /* The user context has been setup incorrectly or with bad values.
         * The meaning of the subtype field is arch-specific, but generally
         * higher values mean further progress to userspace. For specific
         * meanings the source code should be consulted.
         */
        InvalidEntryState = 0,

        /* The user context is requesting to run a privileged function.
         * The subtype field indicates the function number.
         */
        Syscall = 1,

        /* The user context caused a synchronous exception taht the kernel did
         * not resolve transparently. The subtype field is the arch specific
         * exception number.
         */
        Exception = 2,

        /* The user context was forced to exit due to a kernel context switch,
         * it can be entered again without further action.
         */
        Preempted = 3,
    };

    /* Provides a complete description of why a user context returned to the 
     * kernel.
     */
    struct HwUserExitInfo
    {
        HwUserExitType type;
        size_t subtype;
        uintptr_t faultAddr;
        NpkStatus faultStatus;
    };

    enum class HwUserFeature
    {
        /* Valid values: `0`/`1`.
         * Set to emit a kernel log on the exit request of a user context.
         */
        LogExit,

        /* Valid values: `0`/`1`/`2`.
         * `0` to disable logging, `1` for logging syscall numbers (quick),
         * `2` for logging syscall numbers and arguments (sooooo sloooow).
         */
        LogSyscall,
    };

    /* Opaque type outside of the hardware layer, but must be copyable.
     * Represents the data needed to wake a unique cpu in the system.
     */
    struct HwWakeTarget;

    /* Represents the current progress of a waking cpu. Note this enum is
     * accessed from assembly and its values are enforced by the static asserts
     * below.
     */
    enum class WakeStage : uint32_t
    {
        Unclaimed = 0,
        Entered = 1,
        Online = 2,
        Released = 3,
    };
    static_assert(static_cast<uint32_t>(WakeStage::Unclaimed) == 0);
    static_assert(static_cast<uint32_t>(WakeStage::Entered) == 1);
    static_assert(static_cast<uint32_t>(WakeStage::Online) == 2);
    static_assert(static_cast<uint32_t>(WakeStage::Released) == 3);

    /* Represents a record of a single cpu being woken/booted. This has an
     * implicit id (the software id all portable kernel subsystems use)
     * associated with it, which can be recovered by its offset from the wake
     * table `entries` field.
     *
     * Some of these fields are accessed by assembly, those that are have their
     * offsets enforced by the static asserts below the struct.
     *
     * Most fields are populated by the portable code, the exceptions is `hwData`
     * which can be used to pass arbitary data to the AP during wake. It's for
     * use by the hardware layer.
     */
    struct WakeEntry
    {
        //this group is written once by the bsp, before any cpu is woken
        uint64_t hwData;
        uintptr_t entry;
        uintptr_t stackBase;
        size_t stackLen;
        uintptr_t locals;
        uintptr_t tempMapBase;
        uintptr_t tempSlotsBase;
        size_t tempSlotsCount;
        void* tempMapHwToken;
        void* workerStack;

        //this group is written by the woken cpu after claiming its id
        uint64_t hwId;
        sl::Atomic<WakeStage> stage;
    };
    SL_ASSERT_OFFSET(WakeEntry, hwData, 0);
    SL_ASSERT_OFFSET(WakeEntry, entry, 8);
    SL_ASSERT_OFFSET(WakeEntry, stackBase, 8 + sizeof(uintptr_t));
    SL_ASSERT_OFFSET(WakeEntry, stackLen, 8 + 2 * sizeof(uintptr_t));

    /* Top level structure for waking cpus. Note the asserts below it, they
     * guard the offsets of fields in this structure that are accessed from
     * assembly.
     * Most of these fields are used by the portable code, however `hwFlags` and
     * `hwData` are reserved for use by the hardware layer.
     */
    struct WakeTable
    {
        sl::Atomic<uint32_t> nextCpuId;
        uint32_t entryCount;
        sl::Atomic<uint32_t> lateCpus;
        uint32_t hwFlags;
        uint64_t hwData;
        uint64_t entryStride;

        WakeEntry entries[];
    };
    SL_ASSERT_OFFSET(WakeTable, nextCpuId, 0);
    SL_ASSERT_OFFSET(WakeTable, entryCount, 4);
    SL_ASSERT_OFFSET(WakeTable, lateCpus, 8);
    SL_ASSERT_OFFSET(WakeTable, hwFlags, 12);
    SL_ASSERT_OFFSET(WakeTable, hwData, 16);
    SL_ASSERT_OFFSET(WakeTable, entryStride, 24);
    SL_ASSERT_OFFSET(WakeTable, entries, 32);

    /* Forward declaration, see Core.hpp for the full description.
     */
    struct ThreadContext;

    /* Forward declaration, see Debugger.hpp for the full description.
     */
    enum class DebugEventType;

    /* Determines additional permissions for an operation. Note that a read
     * permission is always implied. If a non-readable mapping is required, dont
     * map it!
     */
    enum class MmuPermission
    {
        Write,
        Fetch,
    };

    using MmuPermissions = sl::Flags<MmuPermission>;

    /* Caching modes for HwMap entries. These are used to describe the intent
     * of the mapping.
     */
    enum class MmuCacheMode
    {
        Default,
        Mmio,
        Framebuffer,
    };

    /* State associated with a live translation.
     */
    enum class MmuPageState
    {
        /* Indicates the translation was read or executed through. May also
         * indicate a write access but this should not be relied upon, see
         * `Dirty` below instead.
         */
        Accessed,

        /* Indicates the translation successfully had a write access through it.
         */
        Dirty,
    };

    using MmuPageStates = sl::Flags<MmuPageState, uint8_t>;

    /* What a harvesting operation should do to a matching entry.
     */
    enum class HwHarvestAction
    {
        /* Keep the entry, clearing the bits named by `clear`.
         */
        Keep,

        /* Remove the entry, `clear` is ignored.
         */
        Remove,

        /* Like `Remove` but conditional on the translation's access bit being
         * clear. Otherwise it acts like `Keep`.
         */
        RemoveIfIdle,
    };

    /* Results of a harvest operation.
     */
    struct HwHarvestResult
    {
        /* If `matched` is set, the state of the translation before the harvest.
         */
        MmuPageStates state;

        /* Set if the requested operation matched a valid translation. If clear,
         * nothing changed.
         */
        bool matched;

        /* Set if the entry was removed, only set if `matched` is also set.
         */
        bool removed;
    };

    /* One valid leaf a range harvest found, and its state before the clear.
     */
    struct MmuRangeHarvest
    {
        Paddr frame;
        uintptr_t vaddr;
        MmuPageStates state;
    };

    /* Cost of clearing an accessed bit, informs scanning and harvesting.
     */
    enum class MmuAgingCost
    {
        /* Reading and clearing the bit locally is cheap: for it to be accurate
         * across the domain an expensive (software driven) shootdown is needed.
         */
        ExpensiveShootdown,

        /* Similar to above but the shootdown is cheap.
         */
        CheapShootdown,

        /* Setting the accessed bit involves taking a minor fault.
         */
        FaultDriven,
    };

    /* Represents hardware-layer breakpoint state.
     */
    struct HwBreakpoint
    {
        /* This field is opaque outside of the hardware layer. The intent is for
         * it to store state to bind an instance of this struct to a hardware
         * breakpoint resource (e.g. a set of debug address + state registers).
         */
        uint8_t bind;

        /* Length of the backup buffer used.
         */
        uint8_t backupLength;

        /* If the breakpoint requires overwriting memory, this buffer is used to
         * save and restore the original contents.
         */
        uint8_t backup[sizeof(uintptr_t)];
    };

    /* Determines the operation(s) to perform on a hardware cache.
     */
    enum class HwCacheOp
    {
        /* Cleans cache lines completely, ensuring cached data is visible to
         * other cpus and devices in the system.
         */
        Clean,

        /* Weaker form of cleaning: only ensures changed data is visible to
         * other cpus in the system, not necessarily devices. On many
         * architectures this is implemented the same way as `Clean`, but some
         * allow this operation to have a lesser performance cost.
         */
        CleanForCpus,

        /* Marks cache lines as invalid, meaning data should be fetched from
         * main memory when next needed. Any changes made to data in the cache
         * are lost.
         */
        Invalidate,
    };

    using HwCacheOps = sl::Flags<HwCacheOp>;

    /* Determines the type(s) of cache to operate on.
     */
    enum class HwCacheType
    {
        /* Instruction cache.
         */
        ICache,

        /* Data cache.
         */
        DCache,
    };

    using HwCacheTypes = sl::Flags<HwCacheType>;

    /* Determines what the current system needs to do in order for code written
     * on one cpu to become visible on another.
     */
    enum class HwICacheCoherency
    {
        /* I-Caches are always coherent, nothing needs to be done by the caller.
         */
        Coherent,

        /* Writer needs to clean its local d-cache then invalidate its i-cache.
         * Remote cpus may need a synchronization event, such as an interrupt
         * entry.
         */
        Broadcast,

        /* Like `Broadcast` but i-cache must be invalidate by each cpu.
         */
        PerCpu,
    };

    enum class HwRegType
    {
        Common = 0,
        General = 1,
        FloatingPoint = 2,
        Vector = 3,
        System = 4,
    };

    constexpr size_t HwRegShift = 16;

    enum class HwReg
    {
        /*
         */
        CommonBase = (size_t)HwRegType::Common << HwRegShift,
        ProgramCounter,
        StackPointer,
        FramePointer,
        Flags,

        /*
         */
        GeneralBase = (size_t)HwRegType::General << HwRegShift,

        /*
         */
        FloatingPointBase = (size_t)HwRegType::FloatingPoint << HwRegShift,

        /*
         */
        VectorBase = (size_t)HwRegType::Vector << HwRegShift,

        /*
         */
        SystemBase = (size_t)HwRegType::System << HwRegShift,
    };

    /* Represents a region of virtual address space that the kernel can use
     * as a direct map. Meaning a page at `paddr` can be accessed as
     * `vaddr = paddr - seg->base + seg->offset`. All field values of a segment
     * must be page-aligned.
     */
    struct HwDirectMapSegment
    {
        /* Virtual base address of the segment: where its translation window
         * can be found from the kernel's perspective. This is bounded by
         * `length.
         */
        uintptr_t virtBase;

        /* Physical base address of the segment: where it begins translating
         * addresses from. This is bounded by `length`.
         */
        Paddr physBase;

        /* Determines the length of the segment.
         */
        size_t length;
    };

    struct HwAddressRange
    {
        uintptr_t base;
        uintptr_t top;
    };

    enum class PageVmFlag
    {
        /* Indicates a page's data is currently being written out or read in
         * and can't be relied upon until this bit is cleared.
         */
        Busy,

        /* Set if a page's contents match it's backing store.
         */
        Clean,

        /* Set during page-in: indicates the page's data was written to,
         * otherwise left clear.
         */
        Filled,

        /* Indicates a write to the page occured while `Busy` was set.
         * If a writeback clears `Busy` and sees this flag clear it is safe to
         * set `Clean`.
         */
        Redirtied,

        ReadAhead,

        /* Set while translations may map this page, also indicates the owner
         * is holding a pin on the page.
         */
        Mapped,

        /* Used to implement `PaddrHasPageInfo()`, indicates associated paddr
         * isn't usable memory.
         */
        Poison = 15,
    };

    constexpr uintptr_t PageVmOwnerTypeMask = 0b11;

    enum class PageVmOwnerType
    {
        Book,
        Cell,
    };

    constexpr uint32_t PfndbNull = 0;
    constexpr uint32_t PfndbIndexLimit = 0xFFFF'FFFF;

    constexpr uint8_t PageAgeNone = 0xFF;
    constexpr uint8_t PageAgeMarked = 0xFE;

    using PageListHook = sl::IndexListHook<uint32_t, PfndbNull>;

    /* Metadata associated with a single page of usable memory. The metadata
     * is also owned by the page's owner.
     */
    struct alignas(32) PageInfo
    {
        PageListHook mmList;

        /* Tagged pointer for tracking the page's owner. DONT USE IT DIRECTLY,
         * see the VmPageOwner** helpers.
         */
        sl::Atomic<uintptr_t> owner;

        /* Flags for this page.
         */
        sl::Atomic<uint16_t> flags;

        /* Unique referees of this page. The owner only counts as one pin, and
         * while non-zero this page wont be reclaimed or relocated.
         */
        uint16_t pins;

        union
        {
            /* Offset in pages of this page in the owners store.
             */
            uint32_t offset;

            /* Count of contiguous pages from this entry, including self. Used
             * to speed up pmm init.
             */
            uint32_t runLength;
        };

        /* Used by VM subsystem, indicates which list the page is currently on.
         */
        uint8_t liveList;

        /* Aging data for this page. It's exact meaning is fluid so it shouldn't
         * be relied upon. May indicate the live list the page is on.
         */
        sl::Atomic<uint8_t> age;

        uint8_t spare[2];

        /* Storage for the swap handle of a resident page.
         */
        uint32_t swapHandle;
    };
    static_assert(sizeof(PageInfo) == 32);
    static_assert(offsetof(PageInfo, flags) % 4 == 0);
    static_assert(offsetof(PageInfo, pins) == offsetof(PageInfo, flags) + 2);

    uint32_t PfndbIndex(const PageInfo* page);
    PageInfo* PfndbEntry(uint32_t index);

    struct PfndbStorage
    {
        using Index = uint32_t;

        constexpr static Index Null = PfndbNull;

        Index IndexOf(const PageInfo* page) const
        {
            if (page == nullptr)
                return Null;

            return PfndbIndex(page);
        }

        PageInfo* At(Index index) const
        {
            if (index == Null)
                return nullptr;

            return PfndbEntry(index);
        }

        PageInfo* Entry(Index index) const
        {
            return PfndbEntry(index);
        }

        bool SameAs(const PfndbStorage& other) const
        {
            (void)other;

            return true;
        }
    };

    using PageList = sl::IndexList<PageInfo, uint32_t, &PageInfo::mmList,
        PfndbStorage>;

    enum class HwExceptionFlag
    {
        /* Any page fault, handled before VMM.
         */
        PageFault = 0,

        /* Page fault rejected by VMM.
         */
        BadPageFault = 1,

        /* Bad io that wouldn't trigger a page fault (port io, msr reads).
         */
        BadIo = 2,

        /* Start of region for isa specific flags.
         */
        ArchBase = 0x8,
    };

    using HwExceptionFlags = sl::Flags<HwExceptionFlag, uintptr_t>;

    constexpr HwExceptionFlags AllBaseExceptions = HwExceptionFlags(0xFF);
    constexpr HwExceptionFlags AllExceptions = HwExceptionFlags((uintptr_t)~0);
    constexpr HwExceptionFlags AllArchExceptions
        = AllExceptions & ~AllBaseExceptions.value;

    using HwJacketFunc = void (*)(void* arg);

    /* Describes what a jacket intercepted. If `status` is a failure code,
     * `fired` contains the exceptions that fired. On a success status, `fired`
     * will be empty.
     * For a `BadPageFault` exception the status is what the page fault handler
     * returned, so the caller can act on the error code.
     */
    struct HwJacketResult
    {
        HwExceptionFlags fired;
        NpkStatus status;
    };

    /* Calls `func` passing `a`/`b`/`c` as params to it, optionally placing
     * the return value of `func` into `*r` if non-null. If a synchronous
     * exception (i.e. one occurring due to an instruction `func` executed)
     * this function aborts further execution of `func` and returns true
     * (an exception occurred), the value of `*r` is left unchanged if non-null. 
     * If `func` returned normally, this function returns false.
     *
     * This function can be nested: an exception will causes only the innermost
     * call to this function to return failure.
     */
    extern "C"
    bool ExceptionAwareCall(void* a, void* b, void* c, void** r, 
        void* (*func)(void* a, void* b, void* c));

    /* Calls `func` with its argument set to `arg`, no mechanism for a return
     * value is provided so that must be handled via the passed pointer.
     * If a synchronous exception fires and the exception type is *set* in the
     * flags passed to the latest call to this function, the call to `func`
     * is intercepted. A recovery routine runs and ultimately this returns to
     * caller. If any intercepting exceptions fired, their corresponding flags
     * are set in the returned value's `fired`, and its `status` says why the
     * exception was not resolved.
     *
     * Can be nested, returns to innermost frame.
     */
    extern "C"
    HwJacketResult HwExceptionJacket(HwJacketFunc func, void* arg,
        HwExceptionFlags flags);

    /* Returns whether an exception jacket is active on the current cpu.
     */
    SL_ALWAYS_INLINE
    bool HwInExceptionJacket();

    /* Sugar function for calling `sl::MemCopy()` via `ExceptionAwareCall()`.
     */
    SL_ALWAYS_INLINE
    bool MemCopyExceptionAware(void* dest, const void* src, size_t len)
    {
        using FuncType = void* (*)(void*, void*, void*);

        void* inA = dest;
        void* inB = const_cast<void*>(src);
        void* inC = reinterpret_cast<void*>(len);

        const auto addr = reinterpret_cast<uintptr_t>(sl::MemCopy);
        auto func = reinterpret_cast<FuncType>(addr);

        return ExceptionAwareCall(inA, inB, inC, nullptr, func);
    }

    /* Returns the (kernel-assigned) unique id of the current cpu core.
     */
    SL_ALWAYS_INLINE
    CpuId MyCoreId();

    /* Returns the base address of the cpu-local storage block for the current
     * cpu core.
     */
    SL_ALWAYS_INLINE
    uintptr_t MyCpuLocals();

    /* Returns the program counter value stored in `frame`.
     */
    uintptr_t GetTrapReturnAddr(const TrapFrame* frame);

    /* Returns the stack pointer value stored in `frame`.
     */
    uintptr_t GetTrapStackPtr(const TrapFrame* frame);

    /* Returns the stack base pointer stored in `frame`.
     */
    uintptr_t GetTrapBasePtr(const TrapFrame* frame);

    /* Returns whether `frame` represents a user context (true), or a kernel
     * context (false).
     */
    bool GetTrapIsUserContext(const TrapFrame* frame);

    /* Represents a valid but empty trap frame struct. This is intended for use
     * with APIs that require a valid trap frame when the caller cannot provide
     * one.
     */
    TrapFrame* IdentityTrapFrame();

    /* Returns the IplWord value for the current cpu.
     */
    SL_ALWAYS_INLINE
    IplWord HwGetIplWord();

    /* Sets only the level field of the current cpu's IplWord, pending bits are
     * left as they are. Most architectures can implement this directly, but
     * if a byte sized store is not available a CAS can be used.
     * Note that this function does not provide a fence or ordering of any kind,
     * that is left to the caller.
     * Also note that while the store needs to be atomic from the perspective
     * of the current cpu, the IplWord is only accessed by this cpu so it doesnt
     * need to be atomic from the perspective of other cpus: only trap handlers
     * on the current cpu. This goes for all IplWord ops.
     */
    SL_ALWAYS_INLINE
    void HwSetIpl(Ipl level);

    /* Arms the pending-work bits in `word` on the current cpu, leaving the
     * level and any bit already armed untouched. Has release semantics, so the
     * work an armer describes is visible before the bit announcing it.
     */
    SL_ALWAYS_INLINE
    void HwSetPending(IplWord word);

    /* Atomically clears pending work bits for the current cpu, leaving the
     * level and flags untouched. Must have acquire semantics.
     */
    SL_ALWAYS_INLINE
    void HwClearPending(IplWord word);

    /* Performs a CAS operation on the current cpu's IplWord value. This is an
     * arch specific hook because the entire operation needs to be atomic,
     * and per-cpu storage can use non-portable addressing modes.
     * Returns whether the CAS succeeded or not, on failure `expected` contains
     * the current value.
     */
    SL_ALWAYS_INLINE
    bool HwCompareExchangeIplWord(IplWord& expected, IplWord desired);

    /* Returns a pointer to the context of the currently executing thread.
     */
    SL_ALWAYS_INLINE
    ThreadContext* GetCurrentThread();

    /* Sets the per-cpu pointer for the current thread to `context`.
     * This is given special treatment compared to other per-cpu variables,
     * as it may be accessed via assembly routines, and may need to be
     * accessed in a specific way.
     */
    SL_ALWAYS_INLINE
    void SetCurrentThread(ThreadContext* context);

    /* Execute a context switch. This function stores hardware-specific state
     * that represents this thread to `*current`, and loads the next thread's
     * context from `next`.
     * `current` may be a nullptr, in which case the current context is not
     * saved, meaning the current thread cannot be resumed in the future.
     *
     * Calling this function *will* relinquish control of the cpu.
     */
    extern "C"
    void HwSwitchThread(HwThreadContext** current, HwThreadContext* next);

    /* Creates and initializes a thread's hardware context. Setting the stack
     * pointer to `stack`, and priming the context to jump to a kernel entry
     * stub at `stub`, which will then call `entry` with `arg` as a parameter.
     *
     * The address of the initialized context is placed at `*store`.
     */
    void HwPrimeThread(HwThreadContext** store, uintptr_t stub, uintptr_t entry,
        uintptr_t arg, uintptr_t stack);

    /* Attempts to create a new user context, on success a pointer to the
     * context is placed in `*context`.
     */
    NpkStatus HwCreateUserContext(HwUserContext** context);

    /* Attempts to destroy a user context, releasing any associated resources.
     * Note that the context must have no activations currently attached to it,
     * and must be active/entered on any cpu.
     */
    NpkStatus HwDestroyUserContext(HwUserContext* context);

    /* This function places the current cpu in an unprivileged (user) mode and
     * transfers control to the top-most activation linked to `context`. This
     * function will eventually return when the unprivileged code causes an exit
     * event that requires action from the kernel, the event details are
     * returned from this function. Some events may not cause this function to
     * directly return, and may route directly to other subsystems first. For 
     * example a page fault is routed to the virtual memory subsystem and only
     * if it is found to be a bad page fault does the user context exit and this
     * function return, otherwise it is handled transparently.
     *
     * Other exit events include system calls and synchronous cpu exceptions.
     * Unrelated system events like device interrupts do not cause exits.
     *
     * The topmost activation synchronizes its fields with the register image
     * used to enter the user context on entry and exit, so that outside of the
     * context the activation's fields can be used to access what portable code
     * would want.
     *
     * Must be called at passive IPL, by the one thread bound to `context`.
     */
    HwUserExitInfo HwEnterUserContext(HwUserContext& context);

    /* Allows for reading, and more importantly - setting, feature flags/values
     * for a user context. Each feature has different semantics, most will be
     * binary flags or limited-range integers. See the comments of each value
     * in the `HwUserFeature` enum for details of each feature.
     * The return value is whether the get/set operation was successful.
     */
    bool HwGetSetUserContextFeature(HwUserContext& context, 
        HwUserFeature feat, size_t* value, bool set);

    /* Hook function called when creating a new activation. This function is
     * called at passive IPL and may block if needed, the value in `*outPrivate`
     * after returning is placed into the activation's `hwPrivate` field.
     * This is intended for storing hardware specific state required by an
     * activation, such as extended or system registers.
     */
    NpkStatus HwCreateUserActivation(void** outPrivate);

    /* Companion function to `HwCreateUserActivation()`, called to clean up
     * resources previously allocated by a call to that function. These
     * functions are always called in matched pairs, there is only one destroy
     * call for one create call.
     * Must be called at passive IPL.
     */
    NpkStatus HwDestroyUserActivation(void* privateData);

    /* Returns a reference to the activations list for the specified context.
     */
    ActivationList& HwGetUserContextActivations(HwUserContext& context);

    /* Any user context state currently live on the cpu is saved to its context
     * struct and activations, to be restored from later. An entered activation
     * is marked preempted and pushed onto the context's stack.
     *
     * Called by the scheduler dispatcher after this thread has finished running
     * it's code but before it can run on another cpu, still in the thread's,
     * context, while at DPC IPL. Also called before running firmware code,
     * which may touch state owned by the the user context.
     */
    void HwReleaseUserState();

    /* Returns an opaque value representing the current cpu as a wake target.
     * This is never acted upon, only used for error reporting and by
     * `HwReportUnwokenAps()`.
     */
    uint64_t HwGetMyWakeId();

    /* Fills `outAps` with valid wake targets, each target identifiers a
     * potential cpu that can be booted. It will write at most `HwGetCpuCount()
     * - 1` entries into `outAps`, the number of written targets is returned.
     */
    size_t HwEnumerateAps(sl::Span<HwWakeTarget> outAps);

    /* Called once during init, allows the arch layer to prepare whatever it
     * needs before waking APs. This includes writing the `hwFlags`/`hwData`
     * fields of the wake table and wake entries, all other fields are populated
     * before passing the table to this function.
     *
     * When this function returns the table must be readable by cpus running
     * in a fresh state, whatever that means for the particular isa + platform
     * + firmware combination. Often though this means the target cpu must be
     * able to read this struct with caching disabled, potentially address 
     * translation. The specifics will depend heavily on the hardware layer
     * implementation but this is the last barrier the hardware layer has to
     * sync on. All the non-atomic fields of the wake table and its entries are
     * considered readonly by the BSP after this function returns.
     */
    NpkStatus HwInitWaking(WakeTable& table, uintptr_t& virtBase);

    /* Attempts to notify the cpu core identified by `target` to wake up and
     * begin executing kernel code. This function may or may not be called by
     * the BSP (if cascade wakeups are being used it may not be) so the wake
     * structures should not be modified here - that should have been done in
     * `HwInitWaking()`.
     *
     * This functions returns whether it was able to deliver the wakeup
     * request: `Success` indicates the request was sent, `NotAvailable`
     * indicates the request failed locally and the target will NOT wakeup.
     * Other values indicate an uncertain failure, the target may or may not
     * wakeup in response to the request.
     */
    NpkStatus HwWakeAp(HwWakeTarget target);

    /* Compares the list of targets and wake entries, emit logs about any
     * wake targets that failed at any stage in the process. This is how early
     * panics on APs are communicated.
     */
    void HwReportUnwokenAps(sl::Span<HwWakeTarget> targets, WakeTable& table);

    /* Halts (or at least stalls) the current cpu core until an interrupt
     * fires. This should ideally put the cpu into a low(er) power state.
     */
    SL_ALWAYS_INLINE
    void WaitForIntr();

    /* Enables interrupts if `on` is set, disables them otherwise.
     * Returns whether interrupts were previously enabled.
     */
    SL_ALWAYS_INLINE
    bool IntrsExchange(bool on);

    /* Disables interrupts, returns whether interrupts were previously enabled.
     */
    SL_ALWAYS_INLINE
    bool IntrsOff()
    {
        return IntrsExchange(false);
    }

    /* Enables interrupts, returns whether interrupts were previously enabled.
     */
    SL_ALWAYS_INLINE
    bool IntrsOn()
    {
        return IntrsExchange(true);
    }

    /* Like IntrsExchange() but for SUMAC (supervisor-user memory access
     * control). On by default and prevents kernel accesses to user context
     * memory. Can be bypassed (set to `off`) to temporarily allow kenrel code
     * to read and write user memory.
     * This is only intended for use by `SumacExchange()` in the core subsystem,
     * to use this functionality properly that family of functions should be
     * used not the hardware-layer ones, as there is additional software state
     * to manage with SUMAC.
     *
     * Returns the previous state. On hardware without this feature it returns
     * `on`.
     */
    bool HwSumacExchange(bool on);

    /* If `HwHasUserAccessOverride` is clear this function is never called.
     * If set, this function should read `length` bytes from `source` in user
     * memory, to a kernel buffer at `dest` that is at least `length` bytes.
     *
     * All user buffers are already checked against the defined user address
     * range and are known-valid. These calls are called at passive IPL, and may
     * be fault tolerant. This function should behave as if it has sequential
     * consistency semantics, and all buffers must be naturally aligned.
     */
    NpkStatus HwReadUserMemory(void* dest, UserReadAddr source,
        size_t length);

    /* Like `HwReadUserMemory()`, except it writes data from a kernel buffer at
     * `source` to the user address `dest` in the current user context.
     */
    NpkStatus HwWriteUserMemory(UserWriteAddr dest, const void* source,
        size_t length);

    /* Same conditions as `HwReadUserMemory()` but performs a `MemSet()` on the
     * current user context, filling `dest` to `dest + length` bytes with
     * `value`.
     */
    NpkStatus HwFillUserMemory(UserWriteAddr dest, uint8_t value,
        size_t length);

    /* Same conditions as `HwReadUserMemory()` but performs an atomic load of
     * `target` from the current user context address space, placing the result
     * into `out`. The `width` argument must be 1, 2, 4 or optionally 8 if
     * the target supports it.
     */
    NpkStatus HwLoadUserWord(void* out, UserReadAddr target, size_t width);

    /* Like `HwLoadUserWord()` but performs an atomic store to `target` from
     * `value`, sized as `width` bytes. The `width` must be 1, 2, 4 or
     * optionally 8 if supported by the target.
     */
    NpkStatus HwStoreUserWord(UserWriteAddr target, const void* value,
        size_t width);

    /* Same conditions as `HwReadUserMemory()` but performs an atomic exchange
     * operation between a user buffer at `target` and the kernel buffer at
     * `value`. The `width` argument must be 1, 2, 4 or 8 (optionally) if the
     * target supports it.
     */
    NpkStatus HwExchangeUserWord(UserRwAddr target, void* value,
        size_t width);

    /* Like `HwExchangeUserWord()` but performs a compare-exchange. On a
     * mismatch (returns `ValueMismatch`) `*expected` contains what was found
     * in `target`. If successful the previous value of `target` is stored in
     * `*value`.
     */
    NpkStatus HwCompareExchangeUserWord(UserRwAddr target, void* expected,
        const void* value, size_t width);

    /* Returns `addr` if it is below `top` and otherwise an invalid user address
     * that should fault immediately (non-canonical is fine for this).
     * This function is implemently branchlessly to avoid a speculative mis-
     * predict of a user address range check fetching data it should not have
     * access to.
     */
    SL_ALWAYS_INLINE
    uintptr_t HwMaskUserAddress(uintptr_t addr, uintptr_t top);

    /* Returns the system page size, as a power of 2.
     */
    SL_ALWAYS_INLINE
    constexpr size_t PfnShift();

    /* Returns the current system page size, in bytes.
     */
    SL_ALWAYS_INLINE
    constexpr size_t PageSize()
    {
        return static_cast<size_t>(1) << PfnShift();
    }

    /* Returns a bitmask that extracts the page-offset from an address.
     */
    SL_ALWAYS_INLINE
    constexpr size_t PageMask()
    {
        return PageSize() - 1;
    }

    /* Returns the count of pages covered by `bytes` offset by `offset` bytes
     * into the first page.
     */
    template<typename T>
    SL_ALWAYS_INLINE
    constexpr T PageCountFor(T bytes, T offset = 0)
    {
        const T whole = bytes >> PfnShift();
        const T rest = (bytes & PageMask()) + (offset & PageMask());

        return whole + ((rest + PageMask()) >> PfnShift());
    }
    
    /* Returns the size of kernel stacks, in pages.
     */
    SL_ALWAYS_INLINE
    constexpr size_t KernelStackPages()
    {
        return 4;
    }

    /* Returns the size of kernel stacks, in bytes.
     */
    SL_ALWAYS_INLINE
    constexpr size_t KernelStackSize()
    {
        return KernelStackPages() << PfnShift();
    }

    /* Align `value` up to the next page boundary.
     */
    template<typename T>
    SL_ALWAYS_INLINE
    T AlignUpPage(T value)
    {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(value);
        return reinterpret_cast<T>((addr + PageMask()) & ~PageMask());
    }

    /* Align `value` down to the next page boundary.
     */
    template<typename T>
    SL_ALWAYS_INLINE
    T AlignDownPage(T value)
    {
        const uintptr_t addr = reinterpret_cast<uintptr_t>(value);
        return reinterpret_cast<T>(addr & ~PageMask());
    }

    /* Calls into the debugger core, notifying it of an event or request.
     * `type` defines the event/request type, and `data` is a pointer to an
     * event args struct (or nullptr, if the event defines none).
     * Event arg structs are named after their associated event: an event
     * of type `Breakpoint` would pass the address of a `BreakpointEventArg`
     * struct as `data`.
     */
    SL_ALWAYS_INLINE
    NpkStatus HwCallDebugger(DebugEventType type, void* data);

    /* Set the physical address mapped by a temporary map slot at `index`.
     * Returns nullptr on error, or the virtual address `paddr` can be found at.
     */
    void* HwSetTempMapSlot(size_t index, Paddr paddr);

    /* Returns the valid range of userspace addresses based on platform limits.
     * Note this does not check with the VM subsystem to determine if the
     * address is valid, just that it makes sense.
     */
    HwAddressRange HwGetUserAddressRange();

    /* Returns any valid address ranges that might be used by the kernel, based
     * on platform limitations. This is similar to the userspace counterpart
     * (`HwGetUserAddressRange()`) in that it does not check with the VM 
     * subsystem.
     */
    sl::Span<HwAddressRange> HwGetKernelAddressRanges();

    /* Returns the available direct map segments. Note that these values are
     * not allowed to change after the first call of this function: the 
     * direct map segments are immutable once setup.
     */
    sl::Span<const HwDirectMapSegment> HwGetDirectMapSegments();

    /* Records that the translations in `base` -> `base + length` changed and
     * owe an invalidation. Provided by the VM, for the map backend.
     *
     * A range adjacent to the most recently recorded one is merged into it,
     * so a backend should record in ascending address order. When the
     * batch's storage is full this sets `coarse`.
     */
    void MapBatchAddRange(MapBatch& batch, uintptr_t base, size_t length);

    /* Parks a page to be freed once every cpu has acknowledged the batch's
     * invalidations. Provided by the VM, for the map backend (page tables a
     * removal emptied) and for callers freeing pages they just unmapped.
     */
    void MapBatchFreePage(MapBatch& batch, PageInfo* page);

    /*
     */
    NpkStatus HwMapCreate(HwMap** map);

    /*
     */
    void HwMapDestroy(HwMap* map);

    /*
     */
    HwMap* HwKernelMap();

    /*
     */
    void HwMapActivate(HwMap* map);

    /* Adds a new translation to `batch.map`, from `vaddr` to `paddr` with the
     * specified permissions and cache mode. The `wired` flag indicates to lossy
     * pmaps that this mapping cannot be lost, on lossless targets the flag is
     * ignored.
     * The batch may contain an invalidation range of targets that cache invalid
     * translations, so callers must complete the batch.
     */
    NpkStatus HwMapAdd(MapBatch& batch, uintptr_t vaddr, Paddr paddr,
        MmuPermissions perms, MmuCacheMode cacheMode, bool wired);

    /* Removes a number of translations for `batch.map` from `vaddr` ->
     * `vaddr + (count * PageSize())`. Absent translations in the range are
     * stepped over, extending to the whole range (meaning success can remove
     * nothing if nothing was mapped).
     */
    NpkStatus HwMapRemove(MapBatch& batch, uintptr_t vaddr, size_t count);

    /* Modifies a series of translations for `batch.map` from `vaddr` ->
     * `vaddr + (count * PageSize())`. Absent translations are skipped, which
     * may include the entire range (meaning Success can be returned when nothing
     * was mapped).
     * Modified translations will have their permissions updated to `perms`,
     * but their caching modes will remain as set by `HwMapAdd()`.
     */
    NpkStatus HwMapProtect(MapBatch& batch, uintptr_t vaddr, size_t count,
        MmuPermissions perms);

    /* Similar to `HwMapProtect()` but operates on a single translation, which
     * must map `paddr`. If the matching translation is found it's accessed
     * and dirty state are sampled and returned. The new permissions (`perms`)
     * must be a superset of the translation's current permissions.
     * This function is almost always cheaper than a remove followed by an add
     * operation.
     */
    HwHarvestResult HwMapUpgrade(MapBatch& batch, uintptr_t vaddr,
        Paddr paddr, MmuPermissions perms);

    /*
     */
    NpkStatus HwMapExtract(Paddr* outPaddr, MmuPermissions* outFlags, 
        MmuCacheMode* outMode, HwMap* map, uintptr_t vaddr);

    /* Harvests lifetime state about the translation of `vaddr` to `paddr` in
     * `batch.map`. Note that if `vaddr` does not resolve to `paddr` nothing
     * happens and this function returns a result with `matched = false`.
     * If the translation matches, `action` decides what happens: see the
     * descriptions of `HwHarvestAction` for the specifics. Any flags set in
     * `clear` will cause the associated state to be reset on a match.
     */
    HwHarvestResult HwMapHarvest(MapBatch& batch, uintptr_t vaddr,
        Paddr paddr, HwHarvestAction action, MmuPageStates clear);

    /* Harvests up to `count` consecutive mappings from `vaddr` in one walk,
     * writing one entry to `out` per valid leaf and returning how many. Stops
     * early at the end of the leaf table holding `vaddr`, at `out`'s size, or
     * at `count`.
     *
     * **Only `Accessed` may be cleared**, and that is the contract that makes
     * an unconditional range safe: the caller has no frame to name for a
     * neighbour, and clearing the accessed bit of a stranger's entry loses
     * nothing but a reference. `Dirty` is never cleared here, because its
     * fold needs the neighbour's owner lock, which the caller does not hold.
     *
     * Owes the batch an invalidation for every bit cleared, as
     * `HwMapHarvest()` does.
     */
    size_t HwMapHarvestRange(MapBatch& batch, uintptr_t vaddr, size_t count,
        MmuPageStates clear, sl::Span<MmuRangeHarvest> out);

    /* Returns what clearing an accessed bit costs on this machine. Fixed for
     * the life of the boot once the tlb sync backend is chosen.
     */
    MmuAgingCost HwGetMmuAgingCost();

    /*
     */
    bool HwHandleMinorFaultOnMap(HwMap* map, uintptr_t vaddr, bool write);

    /* Changes to a `HwMap` may not take effect immediately, and on remote cpus
     * these changes may take even longer to take effect. If an existing mapping
     * has been modified there may be stale caches of it on some cpus.
     *
     * This function is a synchronization point for a `HwMap`: it causes all
     * cpus in the same domain to ensure they see the latest version (when this
     * function was called) of what the map contains.
     *
     * The `sync` argument determines if this function should wait until all
     * relevant cpus have actioned and acknowledged the update. If clear this
     * function returns after only synchronizing the local cpu's view of the
     * map. Any pages the batch holds are freed after all cpus have
     * acknowledged the map update.
     *
     * The batch is empty and reusable on return, including when it held
     * nothing - calling this on an empty batch costs a test and starts no
     * epoch, so a caller that issues on a loop boundary need not check first.
     *
     * This function must be called at passive IPL if `sync` is set, otherwise
     * it may be called at DPC IPL.
     */
    void HwMapUpdate(MapBatch& batch, bool sync);

    /* Returns if the current system has hardware support for invalidating 
     * remote TLBs. If true, `HwInvalidateTlbs()` and `HwSyncTlbs()` will be
     * used. If false, a software based tlb sync mechanism will be used and 
     * those functions won't be called.
     */
    bool HwHasBroadcastInvalidate();

    /* Asks every cpu to action `request` against its own tlb. The request has
     * the same meaning it has for `HwFlushTlb()` below; the only difference is
     * reach.
     * This function returns after starting the operation but does not wait for
     * it to finish on remote cpus, meaning the system still has an inconsistent
     * view of memory. See `HwSyncTlbs()` below for that behaviour.
     * Only called when `HwHasBroadcastInvalidate()` returns true.
     */
    void HwInvalidateTlbs(const TlbFlushRequest& request);

    /* Holds the current cpu (not waiting or otherwise blocking) until all
     * prior calls to `HwInvalidateTlbs()` on this cpu have been confirmed
     * actioned by all targetted cpus.
     * Only called when `HwHasBroadcastInvalidate()` returns true.
     */
    void HwSyncTlbs();

    /* Returns the count of pages where it's cheaper to flush a whole tag than
     * to flush individual entries.
     */
    size_t HwGetTlbFlushThreshold();

    /* Flush the local TLB for virtual addresses in `base` -> `base + length`,
     * for entries tagged with `asid`.
     */
    void HwFlushTlb(Asid asid, uintptr_t base, size_t length);

    /* Flushes local TLB entries described by the request.
     */
    void HwFlushTlb(const TlbFlushRequest& request);

    /* Flush caches relevant to the local cpu for addresses in the range
     * indicated by `base` and `length`. The `types` field determines which
     * caches get flushed, and `ops` determines what happens with each selected
     * cache.
     */
    void HwFlushCache(uintptr_t base, size_t length, HwCacheOps ops, 
        HwCacheTypes types);

    /* Similar to `HwFlushCache()` but operates on entire caches, regardless of
     * associated addresses.
     */
    void HwFlushCacheAll(HwCacheOps ops, HwCacheTypes types);

    /* Gets the instruction cache coherency level for the current system, fixed
     * for the life of a boot.
     */
    HwICacheCoherency HwGetICacheCoherency();

    /* Returns the largest cache line in bytes of any cpu core usable by the
     * current kernel.
     */
    size_t HwGetCacheLineSize();

    /* Returns the worst (largest) cache line size expected on a the target
     * system. This must be known at compile time so it can be used for aligning
     * and padding structs.
     */
    constexpr size_t HwGetStaticCacheLineSize();

    /* Returns the size (in bytes) of per-page metadata used by hardware.
     * Metadata can be associated with the page itself or as part of the page's
     * contents.
     * Zero is returned for systems with no metadata requirements. This value
     * is fixed for the current life of the system.
     */
    size_t HwPageMetadataSize();

    /* Copies metadata associated with `page` into `buffer`, which MUST be at
     * least as large as `HwPageMetadataSize()`.
     */
    void HwPageMetadataSave(void* buffer, Paddr page);

    /* Copies (and performs any actions to make active) the metadata associated
     * with `page`. The data bytes of the page must be emplaced but are not
     * allowed to be accessed until this function returns.
     */
    void HwPageMetadataRestore(Paddr page, const void* buffer);

    /* Acts as if saving and restoring metadata from `src` page to `dest` page,
     * but without the intermediate step. The bytes of `dest` must already be in
     * place before calling this function, but are not allowed to be accessed
     * until this function returns.
     */
    void HwCopyPageMetadata(Paddr dest, Paddr src);

    /* Places the stack of return addresses into `store`.
     * `start` is the frame base pointer to begin at, or `0` if wanting to use
     * the current frame base pointer. `offset` allows a number of frames to
     * omitted before writing to `store`, useful for calling this function
     * multiple times in succession to get the full call chain (if store is
     * small).
     * 
     * Returns the number of return addresses placed in `store`. If equal to
     * store.Size(), it can be assumed the callstack continues further.
     */
    size_t GetCallstack(sl::Span<uintptr_t> store, uintptr_t start, 
        size_t offset = 0);

    /* Allows the hardware layer to output relevant info during a kernel panic,
     * like crucial system specifications. `maxWidth` references the max
     * line length output by `Print()`. `Print()` returns the length of the
     * formatted string, not including the null terminator.
     */
    void HwDumpPanicInfo(size_t maxWidth, 
        size_t (*Print)(const char* format, ...));

    /* Initializes any hardware state related to hardware debugging. This
     * runs on every cpu from within the debug event handler.
     * This function returns if debugging hardware initialized successfully.
     */
    bool HwInitDebugState();

    /* Returns the smallest number of hardware breakpoints supported by any
     * cpu core in the system. Hardware breakpoints are mirrored between cpus,
     * so only the smallest common value is usable by the debugger.
     * This function will only run after all cores have run `HwInitDebugState()`
     * successfully.
     */
    size_t HwGetBreakpointCount();

    /* Attempts to enable a breakpoint at `addr`. The meaning of `kind` depends
     * on the type of breakpoint: for read or write breakpoints, its the length
     * in bytes to watch for (from `addr`). For exec breakpoints, its meaning
     * is implementation specific.
     * The `read`, `write`, `exec` and `hardware` arguments describe how the
     * breakpoint should be implemented. Both `read` and `write` can be
     * requested together, or individually. `exec` will never be set with 
     * `read` or `write`, and `hardware` can only be clear when `exec` is set.
     * As it would make no sense to have software breakpoints for read or write
     * operations.
     *
     * Returns whether the breakpoint was armed successfully.
     */
    bool HwEnableBreakpoint(HwBreakpoint& bp, uintptr_t addr, size_t kind,
        bool read, bool write, bool exec, bool hardware);

    /* Disarms a breakpoint at `addr`, `kind` should be the same value as
     * passed to `HwEnableBreakpoint()` for this address.
     * The breakpoint struct my be deallocated after this call, and should no
     * longer by referenced by hardware-layer code.
     * Returns whether disarming was successful. If it failed, the breakpoint
     * is still considered active.
     */
    bool HwDisableBreakpoint(HwBreakpoint& bp, uintptr_t addr, size_t kind);

    /* Allows generic code to access hardware register values from a trap frame
     * or their active values (if not represented by a trap frame, which only
     * backs up enough state for the kernel to run).
     * The `write` flag indicates the type of operation: if set, the function
     * attempts to write the contents of `buffer` to the register. If cleared,
     * register contents are written to `buffer`, space permitting. If `buffer`
     * is not large enough to write into, the register value is truncated. If 
     * `buffer` does not contain enough data to fill the register the unfilled
     * parts of the register have undefined contents - the exact value depends
     * on what hardware allows for. In most cases these bits should contain
     * their original value but this shouldn't be relied upon.
     * If `usedLen` is non-null, the function writes the number of bytes read/
     * written to `*usedLen`.
     */
    NpkStatus HwAccessRegister(TrapFrame& frame, HwReg reg, size_t* usedLen,
        sl::Span<uint8_t> buffer, bool write);

    /* Returns the number of **bytes** required to hold the value of the
     * specified register.
     */
    size_t HwGetRegisterWidth(HwReg reg);

    /* Returns the count of available registers of a particular class.
     */
    size_t HwGetRegisterCount(HwRegType type);

    /* Enables/Disables single stepping for the instruction stream represented
     * by `frame`.
     */
    void HwSetSingleStep(TrapFrame& frame, bool on);

    /* Returns whether single stepping is enabled for the instruction stream
     * represented by `frame`.
     */
    bool HwGetSingleStep(TrapFrame& frame);

    /* Arms the local per-cpu hardware timer and sets the local deadline for 
     * `expiry`. The expiry time is relative to the same point as
     * `HwReadTimestamp()` (often system uptime). The implementation must handle
     * `expiry` being set to a current or past time and should fire the alarm
     * as soon as possible. The alarm is allowed to fire early as it is only
     * advisory.
     * Once the timer is armed it is expected to generate exactly one timer
     * interrupt (resulting in a call to `DispatchAlarm()`) unless 
     * `HwClearAlarm()` is successfully called before expiry. Further calls to
     * this function while the timer is armed update it's expiry time but leave
     * it logically armed.
     */
    void HwSetAlarm(sl::TimePoint expiry);

    /* Cancels the pending alarm for the per-cpu timer.
     */
    void HwClearAlarm();

    /* Returns the counter of a system-wide (or observed as such) monotonic
     * counter. The zero reference of the timer is assumed to be the (rough)
     * start time of the system.
     */
    sl::TimePoint HwReadTimestamp();

    /* Wastes time on the current cpu, at least as much as `duration`, but it
     * may be slightly more depending on the limits of `HwReadTimestamp()`.
     */
    SL_ALWAYS_INLINE
    void StallFor(sl::TimeCount duration)
    {
        auto start = HwReadTimestamp();
        auto end = duration.Rebase(start.Frequency).ticks + start.epoch;
        
        while (HwReadTimestamp().epoch < end)
            asm volatile("");
    }

    /* Causes an interrupt to be received on the cpu with software assigned id
     * `who`. This will appear to portable kernel code as a call to
     * `DispatchIpi()` on the target cpu.
     */
    void HwSendIpi(CpuId who);
}

#ifdef __x86_64__
    #include <hardware/x86_64/Arch.hpp>
#else
#error "Compiling for unknown architecture."
#endif
