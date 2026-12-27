#include <hardware/x86_64/Private.hpp>
#include <hardware/x86_64/Cpuid.hpp>
#include <hardware/x86_64/Msr.hpp>
#include <Core.hpp>
#include <Vm.hpp>
#include <lib/Maths.hpp>
#include <lib/PlacementNew.hpp>

namespace Npk
{
    constexpr HeapTag UserHeapTag = NPK_MAKE_HEAP_TAG("User");
    constexpr uint64_t NoExitPending = ~0;
    constexpr uint64_t DefaultUserFlags = 0x202;
    constexpr uint64_t UserFlagsMask = 0x24'0DD5;//CF PF AF ZF SF TF DF OF AC ID
    constexpr uint64_t CarryFlag = 1 << 0;
    constexpr uint16_t DefaultFpuControl = 0x37F;
    constexpr uint32_t DefaultMxcsr = 0x1F80;
    constexpr size_t FxSaveSize = 512;
    constexpr size_t ExtendedAlign = 64;
    constexpr uint64_t Xcr0X87 = 1 << 0;
    constexpr uint64_t Xcr0Sse = 1 << 1;
    constexpr uint64_t Xcr0Avx = 1 << 2;
    constexpr uint64_t Xcr0Avx512 = 0b111 << 5;

    //Stored in wired memory, stored in `Activation::hwPrivate`.
    struct ActivationInnerState
    {
        uint64_t rax;
        uint64_t rbx;
        uint64_t rcx;
        uint64_t rdx;
        uint64_t rsi;
        uint64_t rdi;
        uint64_t rbp;
        uint64_t r8;
        uint64_t r9;
        uint64_t r10;
        uint64_t r11;
        uint64_t r12;
        uint64_t r13;
        uint64_t r14;
        uint64_t r15;
        uint64_t rip;
        uint64_t rsp;
        uint64_t rflags;
        uint64_t fsBase;
        uint64_t gsBase;
        uint64_t exitType;
        uint64_t exitSubtype;
        uint64_t exitFaultAddr;
        NpkStatus exitFaultStatus;
        uint16_t ss;
        uint16_t ds;
        uint16_t es;
        uint16_t fs;
        uint16_t gs;
        uint8_t* extended;
        CpuId extendedCpu; //last cpu its extended state was live on
    };
    SL_ASSERT_OFFSET(ActivationInnerState, rax, 0);
    SL_ASSERT_OFFSET(ActivationInnerState, rbx, 8);
    SL_ASSERT_OFFSET(ActivationInnerState, rcx, 16);
    SL_ASSERT_OFFSET(ActivationInnerState, rdi, 40);
    SL_ASSERT_OFFSET(ActivationInnerState, rbp, 48);
    SL_ASSERT_OFFSET(ActivationInnerState, r8, 56);
    SL_ASSERT_OFFSET(ActivationInnerState, r15, 112);
    SL_ASSERT_OFFSET(ActivationInnerState, rip, 120);
    SL_ASSERT_OFFSET(ActivationInnerState, rsp, 128);
    SL_ASSERT_OFFSET(ActivationInnerState, rflags, 136);
    SL_ASSERT_OFFSET(ActivationInnerState, exitType, 160);
    SL_ASSERT_OFFSET(ActivationInnerState, exitSubtype, 168);
    SL_ASSERT_OFFSET(ActivationInnerState, ss, 188);
    SL_ASSERT_OFFSET(ActivationInnerState, ds, 190);
    SL_ASSERT_OFFSET(ActivationInnerState, es, 192);
    static_assert(static_cast<uint64_t>(HwUserExitType::Syscall) == 1);

    struct KernelResumeFrame
    {
        ActivationInnerState* state;
        uintptr_t savedRsp;
    };
    static_assert(sizeof(TrapFrame) % 16 == 0);

    struct HwUserContext
    {
        ActivationList activations;
        bool entered;

        struct
        {
            bool logExit;
            uint8_t logSyscallLevel;
        } feats;
    };

    static size_t extendedSize;
    static bool useXsave;

    //implemented in Entry.S
    extern "C" void* UserEnterAsm(ActivationInnerState* state);

    SL_ALWAYS_INLINE
    static ActivationInnerState* GetEnteredState()
    {
        ActivationInnerState* state;
        asm volatile("mov %%gs:64, %0" : "=r"(state) :: "memory");

        return state;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, enteredState, 64);

    SL_ALWAYS_INLINE
    static void SetEnteredState(ActivationInnerState* state)
    {
        asm volatile("mov %0, %%gs:64" :: "r"(state) : "memory");
    }

    static sl::Atomic<void*>& MyOwnerSlot()
    {
        sl::Atomic<void*>* slot;
        asm volatile("mov %%gs:88, %0" : "=r"(slot) :: "memory");
        if (slot != nullptr)
            return *slot;

        slot = &RemoteStatus(MyCoreId())->extendedOwner;
        asm volatile("mov %0, %%gs:88" :: "r"(slot) : "memory");

        return *slot;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, extendedOwner, 88);

    static ActivationInnerState* GetFpOwner()
    {
        return static_cast<ActivationInnerState*>(
            MyOwnerSlot().Load(sl::Acquire));
    }

    static void SetFpOwner(ActivationInnerState* state)
    {
        if (state != nullptr && state->extendedCpu != MyCoreId())
        {
            NPK_ASSERT(RemoteStatus(state->extendedCpu)->extendedOwner
                .Load(sl::Acquire) != state);
            state->extendedCpu = MyCoreId();
        }

        MyOwnerSlot().Store(state, sl::Release);
    }

    static size_t ActivationStateLength()
    {
        return sizeof(ActivationInnerState) + ExtendedAlign + extendedSize;
    }

    static void SaveExtended(ActivationInnerState& state)
    {
        if (useXsave)
        {
            asm volatile("xsave (%0)" :: "r"(state.extended), "a"(~0u),
                "d"(~0u) : "memory");
        }
        else
            asm volatile("fxsave (%0)" :: "r"(state.extended) : "memory");
    }

    static void RestoreExtended(ActivationInnerState& state)
    {
        if (useXsave)
        {
            asm volatile("xrstor (%0)" :: "r"(state.extended), "a"(~0u),
                "d"(~0u) : "memory");
        }
        else
            asm volatile("fxrstor (%0)" :: "r"(state.extended) : "memory");
    }

    static void SaveUserSegments(ActivationInnerState& state)
    {
        asm volatile("mov %%fs, %0" : "=r"(state.fs));
        asm volatile("mov %%gs, %0" : "=r"(state.gs));

        state.fsBase = ReadMsr(Msr::FsBase);
        state.gsBase = ReadMsr(Msr::KernelGsBase);
    }

    //NOTE: interrupts must be disabled when calling, otherwise bad things will
    //happen!
    static void LoadUserSegments(const ActivationInnerState& state)
    {
        uint16_t live;

        asm volatile("mov %%fs, %0" : "=r"(live));
        if (live != state.fs)
            asm volatile("mov %0, %%fs" :: "r"(state.fs) : "memory");

        asm volatile("mov %%gs, %0" : "=r"(live));
        if (live != state.gs)
        {
            asm volatile("swapgs; mov %0, %%gs; swapgs" :: "r"(state.gs)
                : "memory");
        }

        WriteMsr(Msr::FsBase, state.fsBase);
        WriteMsr(Msr::KernelGsBase, state.gsBase);
    }

    static KernelResumeFrame* GetResumeFrameFor(TrapFrame* frame)
    {
        return reinterpret_cast<KernelResumeFrame*>(
            reinterpret_cast<uintptr_t>(frame) + sizeof(TrapFrame));
    }

    static void ApplyOverrides(const Activation& act,
        ActivationInnerState& state)
    {
        static_assert(MaxActivationArgs == 5);

        state.rip = act.entry;
        state.rsp = act.stack;
        state.rdi = act.args[0];
        state.rsi = act.args[1];
        state.rdx = act.args[2];
        state.rcx = act.args[3];
        state.r8 = act.args[4];
        state.rax = act.result;

        if (act.resultIsError)
            state.rflags |= CarryFlag;
        else
            state.rflags &= ~CarryFlag;
    }

    static void RefreshFields(Activation& act, const ActivationInnerState& state,
        HwUserExitType type)
    {
        act.entry = state.rip;
        act.stack = state.rsp;
        act.args[0] = state.rdi;
        act.args[1] = state.rsi;
        act.args[2] = state.rdx;
        //syscall clobbers rcx, so its fourth argument is in r10.
        act.args[3] = type == HwUserExitType::Syscall ? state.r10 : state.rcx;
        act.args[4] = state.r8;
        act.result = state.rax;

        act.resultIsError = (state.rflags & CarryFlag);
    }

    static void LogExit(HwUserContext& context,
        const ActivationInnerState& state, HwUserExitInfo info)
    {
        if (info.type != HwUserExitType::Syscall)
        {
            if (context.feats.logExit)
            {
                Log("User context %p (kernel=%p) exit: type=%u, subtype=%zu,"
                    " rip=0x%tx", LogLevel::Trace, &context, GetCurrentThread(),
                    static_cast<unsigned>(info.type), info.subtype, state.rip);
            }
            return;
        }

        if (context.feats.logSyscallLevel == 1)
        {
            Log("Syscall from %p (kernel=%p), number=%zu", LogLevel::Trace,
                &context, GetCurrentThread(), info.subtype);
        }
        else if (context.feats.logSyscallLevel > 1)
        {
            Log("Syscall from %p (kernel=%p), number=%zu, args=0x%tx 0x%tx"
                " 0x%tx 0x%tx 0x%tx 0x%tx", LogLevel::Trace, &context,
                GetCurrentThread(), info.subtype, state.rdi, state.rsi,
                state.rdx, state.r10, state.r8, state.r9);
        }
    }

    void InitLocalExtendedState()
    {
        asm volatile("fninit");

        size_t size = FxSaveSize;
        useXsave = CpuHasFeature(CpuFeature::XSave);

        if (useXsave)
        {
            Log("XSAVE is supported.", LogLevel::Trace);

            CpuidLeaf leaf {};
            DoCpuid(0xD, 0, leaf);
            const uint64_t supported = leaf.a
                | (static_cast<uint64_t>(leaf.d) << 32);

            uint64_t xcr0 = Xcr0X87 | Xcr0Sse;
            if (supported & Xcr0Avx)
            {
                xcr0 |= Xcr0Avx;
                Log("AVX extended state is enabled.", LogLevel::Trace);
            }

            if ((supported & Xcr0Avx512) == Xcr0Avx512 && (xcr0 & Xcr0Avx))
            {
                xcr0 |= Xcr0Avx512;
                Log("AVX512 extended state is enabled.", LogLevel::Trace);
            }

            asm volatile("xsetbv" :: "c"(0), "a"(static_cast<uint32_t>(xcr0)),
                "d"(static_cast<uint32_t>(xcr0 >> 32)));

            DoCpuid(0xD, 0, leaf);
            size = leaf.b;
            Log("Extended state: xcr0=0x%" PRIx64", area=%zu bytes",
                LogLevel::Info, xcr0, size);
        }
        else
        {
            Log("XSAVE not supported, falling back to FXSAVE and no AVX state.",
                LogLevel::Trace);
        }

        //cpus are expected to be uniform.
        NPK_ASSERT(extendedSize == 0 || extendedSize == size);
        extendedSize = size;
    }

    void SetUserExceptionExit(TrapFrame* frame, uintptr_t faultAddr,
        NpkStatus faultStatus)
    {
        auto* state = GetResumeFrameFor(frame)->state;

        state->exitType = static_cast<uint64_t>(HwUserExitType::Exception);
        state->exitSubtype = frame->vector;
        state->exitFaultAddr = faultAddr;
        state->exitFaultStatus = faultStatus;
    }

    void SetUserRetryExit(TrapFrame* frame)
    {
        auto* state = GetResumeFrameFor(frame)->state;

        if (GetEnteredState() != state)
            return;

        SaveUserSegments(*state);
        SetEnteredState(nullptr);
    }

    extern "C" void* UserInterruptReturn(TrapFrame* frame)
    {
        IntrsOff();

        auto* resume = GetResumeFrameFor(frame);
        auto* state = resume->state;

        if (state->exitType == NoExitPending && GetEnteredState() == state)
        {
            EnterNoEpochState(MySystemDomain().rcu, MyRelativeCoreId());
            return nullptr;
        }

        state->rax = frame->rax;
        state->rbx = frame->rbx;
        state->rcx = frame->rcx;
        state->rdx = frame->rdx;
        state->rsi = frame->rsi;
        state->rdi = frame->rdi;
        state->rbp = frame->rbp;
        state->r8 = frame->r8;
        state->r9 = frame->r9;
        state->r10 = frame->r10;
        state->r11 = frame->r11;
        state->r12 = frame->r12;
        state->r13 = frame->r13;
        state->r14 = frame->r14;
        state->r15 = frame->r15;
        state->rip = frame->iret.rip;
        state->rsp = frame->iret.rsp;
        state->rflags = frame->iret.flags;
        state->ss = frame->iret.ss;
        state->ds = frame->ds;
        state->es = frame->es;

        if (state->exitType == NoExitPending)
        {
            state->exitType = static_cast<uint64_t>(HwUserExitType::Preempted);
            state->exitSubtype = 0;
        }

        return resume;
    }

    void HwReleaseUserState()
    {
        auto* live = GetEnteredState();

        if (live != nullptr)
        {
            SaveUserSegments(*live);
            SetEnteredState(nullptr);
        }

        auto* owner = GetFpOwner();
        if (owner == nullptr)
            return;

        SaveExtended(*owner);
        SetFpOwner(nullptr);
    }

    NpkStatus HwCreateUserContext(HwUserContext** context)
    {
        if (context == nullptr)
            return NpkStatus::InvalidArg;

        void* ptr = PoolAllocPaged(sizeof(HwUserContext), UserHeapTag);
        if (ptr == nullptr)
            return NpkStatus::Shortage;

        *context = new(ptr) HwUserContext {};

        return NpkStatus::Success;
    }

    NpkStatus HwDestroyUserContext(HwUserContext* context)
    {
        if (context == nullptr)
            return NpkStatus::InvalidArg;
        if (context->entered || !context->activations.Empty())
            return NpkStatus::Busy;

        context->~HwUserContext();

        return PoolFreePaged(context, sizeof(HwUserContext), UserHeapTag);
    }

    HwUserExitInfo HwEnterUserContext(HwUserContext& context)
    {
        AssertIpl(Ipl::Passive);

        HwUserExitInfo info {};
        info.type = HwUserExitType::InvalidEntryState;

        if (context.entered)
        {
            info.subtype = 0;
            return info;
        }
        if (context.activations.Empty())
        {
            info.subtype = 1;
            return info;
        }

        auto& act = context.activations.Front();
        auto* state = static_cast<ActivationInnerState*>(act.hwPrivate);
        if (state == nullptr)
        {
            info.subtype = 2;
            act.exitInfo = info;
            return info;
        }

        ApplyOverrides(act, *state);

        const auto userRange = HwGetUserAddressRange();
        if (state->rip < userRange.base || state->rip >= userRange.top)
            info.subtype = 3;
        else if (state->rsp < userRange.base || state->rsp > userRange.top)
            info.subtype = 4;
        if (info.subtype != 0)
        {
            act.exitInfo = info;
            return info;
        }

        state->rflags = (state->rflags & UserFlagsMask) | DefaultUserFlags;
        state->exitType = NoExitPending;
        context.entered = true;

        while (true)
        {
            IntrsOff();
            if (!HasPendingIplWork())
                break;

            IntrsOn();
            RaiseIpl(Ipl::Dpc);
            LowerIpl(Ipl::Passive);
        }
        //at this point interrupts are off and nothing can cause a context
        //switch.

        auto* owner = GetFpOwner();
        if (owner != state)
        {
            if (owner != nullptr)
                SaveExtended(*owner);
            RestoreExtended(*state);
            SetFpOwner(state);
        }

        EnterNoEpochState(MySystemDomain().rcu, MyRelativeCoreId());
        LoadUserSegments(*state);

        UserEnterAsm(state);

        info.type = static_cast<HwUserExitType>(state->exitType);
        info.subtype = state->exitSubtype;
        if (info.type == HwUserExitType::Exception)
        {
            info.faultAddr = state->exitFaultAddr;
            info.faultStatus = state->exitFaultStatus;
        }

        //preemption exits also follow a call to release the user context,
        //which already saves the segments.
        if (info.type != HwUserExitType::Preempted)
            SaveUserSegments(*state);

        //other exits left the no-epoch state on their interrupt entry.
        if (info.type == HwUserExitType::Syscall)
            ExitNoEpochState(MySystemDomain().rcu, MyRelativeCoreId());
        SetEnteredState(nullptr);
        IntrsOn();

        context.entered = false;
        RefreshFields(act, *state, info.type);
        act.exitInfo = info;
        LogExit(context, *state, info);

        return info;
    }

    bool HwGetSetUserContextFeature(HwUserContext& context, HwUserFeature feat,
        size_t* value, bool set)
    {
        NPK_CHECK(value != nullptr, false);

        switch (feat)
        {
        case HwUserFeature::LogExit:
            if (set)
                context.feats.logExit = *value;
            else
                *value = context.feats.logExit;
            return true;

        case HwUserFeature::LogSyscall:
            if (set)
                context.feats.logSyscallLevel = sl::Clamp(*value, 0ul, 2ul);
            else
                *value = context.feats.logSyscallLevel;
            return true;
        }

        return false;
    }

    NpkStatus HwCreateUserActivation(void** outPrivate)
    {
        if (outPrivate == nullptr)
            return NpkStatus::InvalidArg;
        NPK_ASSERT(extendedSize != 0);

        void* ptr = PoolAllocWired(ActivationStateLength(), UserHeapTag);
        if (ptr == nullptr)
            return NpkStatus::Shortage;

        auto* state = new(ptr) ActivationInnerState {};
        state->rflags = DefaultUserFlags;
        state->ss = UserDataSelector;
        state->exitType = NoExitPending;
        state->extended = reinterpret_cast<uint8_t*>(sl::AlignUp(
            reinterpret_cast<uintptr_t>(state + 1), ExtendedAlign));

        //fxsave legacy region; a zero xsave header makes xrstor load the init
        //state for every other component.
        auto* fpuControl = reinterpret_cast<uint16_t*>(state->extended);
        auto* mxcsr = reinterpret_cast<uint32_t*>(state->extended + 24);
        *fpuControl = DefaultFpuControl;
        *mxcsr = DefaultMxcsr;

        *outPrivate = state;

        return NpkStatus::Success;
    }

    NpkStatus HwDestroyUserActivation(void* privateData)
    {
        if (privateData == nullptr)
            return NpkStatus::InvalidArg;

        AssertIpl(Ipl::Passive);
        auto* state = static_cast<ActivationInnerState*>(privateData);
        NPK_ASSERT(GetEnteredState() != state);

        const auto prevIpl = RaiseIpl(Ipl::Dpc);
        const CpuId owner = state->extendedCpu;
        void* expected = state;
        const bool cleared = RemoteStatus(owner)->extendedOwner
            .CompareExchange(expected, nullptr, sl::AcqRel);

        //If the exchange failed the target cpu has already replace this
        //activation as the extended state owner, so nothing to do here.
        const bool remote = cleared && owner != MyCoreId();
        LowerIpl(prevIpl);

        if (remote)
            RcuSync(); //TODO: we can do better than this surely.

        return PoolFreeWired(state, ActivationStateLength(), UserHeapTag);
    }

    ActivationList& HwGetUserContextActivations(HwUserContext& context)
    {
        return context.activations;
    }
}
