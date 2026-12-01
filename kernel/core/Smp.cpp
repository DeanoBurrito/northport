#include <private/Core.hpp>
#include <Debugger.hpp>
#include <Vm.hpp>
#include <lib/PlacementNew.hpp>

namespace Npk
{
    constexpr sl::TimeCount FreezePingTime = 10_ms;
    constexpr CpuId FreezeTargetAll = static_cast<CpuId>(-1);
    constexpr auto SmpHeapTag = NPK_MAKE_HEAP_TAG("Smp ");

    struct ICacheSyncOp
    {
        sl::Atomic<size_t> pending;
        bool invalidate;
    };

    static sl::Atomic<CpuId> freezeControl = 0;
    static sl::Atomic<CpuId> freezeCmdControl = 0;
    static CpuId freezeTarget;
    static void* freezeArg;
    static void (*freezeCommand)(void* arg);

    static inline SmpControl* GetControl(CpuId who)
    {
        auto& dom = MySystemDomain();
        who -= dom.smpBase;

        if (who >= dom.smpControls.Size())
            return nullptr;

        return &dom.smpControls[who];
    }

    static void HandleFreezing()
    {
        if (freezeControl.Load() == 0)
            return;

        //acknowledge that this cpu has been frozen
        freezeControl.Sub(1);

        //wait for the freeze-master to set the control to 0 (meaning thaw all
        //cpus). In the meantime check for any commands it wants us to run.
        bool commandRun = false;
        while (freezeControl.Load() != 0)
        {
            if (freezeCmdControl.Load(sl::Acquire) == 0)
            {
                commandRun = false;
                continue;
            }
            if (commandRun)
                continue;
            if (freezeTarget != MyCoreId() && freezeTarget != FreezeTargetAll)
                continue;

            freezeCommand(freezeArg);
            freezeCmdControl.Sub(1, sl::Release);
            commandRun = true;
        }
    }

    static CpuId TotalCpuCount()
    {
        //TODO: multi-domain support
        return MySystemDomain().smpControls.Size();
    }

    static void ICacheSyncMail(void* arg)
    {
        auto& sync = *static_cast<ICacheSyncOp*>(arg);

        if (sync.invalidate)
            HwFlushCacheAll(HwCacheOp::Invalidate, HwCacheType::ICache);

        sync.pending.FetchSub(1, sl::Release);
    }

    void DispatchIpi()
    {
        HandleFreezing();

        auto control = GetControl(MyCoreId());
        NPK_ASSERT(control != nullptr);

        SmpMail* mail = nullptr;
        while ((mail = control->mail.Pop()) != nullptr)
        {
            auto target = mail->completion.Get();

            if (mail->function != nullptr)
                mail->function(mail->arg);

            NotifyCompletion(target);
        }

        HwSetPending(IplWordRcuBit | IplWordSwitchBit);
    }

    RemoteCpuStatus* RemoteStatus(CpuId who)
    {
        auto control = GetControl(who);
        NPK_CHECK(control != nullptr, nullptr);

        return &control->status;
    }

    NpkStatus ResetMail(SmpMail* mail, MailFunction func, void* arg,
        const Completion& onComplete)
    {
        if (mail == nullptr)
            return NpkStatus::InvalidArg;

        const auto target = onComplete.Get();
        mail->arg = arg;
        mail->function = func;
        mail->completion.Set(target.data, target.type);

        return NpkStatus::Success;
    }

    NpkStatus SendMail(CpuId who, SmpMail* mail)
    {
        NPK_CHECK(mail != nullptr, NpkStatus::InvalidArg);

        auto control = GetControl(who);
        NPK_CHECK(control != nullptr, NpkStatus::NotFound);

        control->mail.Push(mail);
        HwSendIpi(who);

        return NpkStatus::Success;
    }

    NpkStatus SyncInstructionCaches(uintptr_t base, size_t length)
    {
        if (length == 0)
            length = 1;

        const auto& dom = MySystemDomain();
        const size_t others = dom.smpControls.Size() - 1;

        const auto mode = HwGetICacheCoherency();
        if (mode == HwICacheCoherency::Coherent)
            return NpkStatus::Success;

        HwFlushCache(base, length, HwCacheOp::Clean, HwCacheType::DCache);
        if (mode == HwICacheCoherency::Broadcast)
        {
            HwFlushCache(base, length, HwCacheOp::Invalidate,
                HwCacheType::ICache);
        }

        if (others == 0)
            return NpkStatus::Success;

        const size_t mailSize = others * sizeof(SmpMail);
        void* mailPtr = PoolAllocWired(mailSize, SmpHeapTag);
        if (mailPtr == nullptr)
            return NpkStatus::Shortage;
        auto mails = static_cast<SmpMail*>(mailPtr);

        ICacheSyncOp sync {};
        sync.invalidate = (mode == HwICacheCoherency::PerCpu);
        sync.pending.Store(others, sl::Relaxed);

        const auto prevIpl = EnsureIpl(Ipl::Dpc);

        const CpuId self = MyCoreId();
        if (mode == HwICacheCoherency::PerCpu)
            HwFlushCacheAll(HwCacheOp::Invalidate, HwCacheType::ICache);

        size_t sent = 0;
        size_t failedSends = 0;
        for (size_t i = 0; i < dom.smpControls.Size(); i++)
        {
            const CpuId who = dom.smpBase + i;
            if (who == self)
                continue;

            auto* mail = new(&mails[sent++]) SmpMail {};
            ResetMail(mail, ICacheSyncMail, &sync, {});

            if (SendMail(who, mail) != NpkStatus::Success)
            {
                sync.pending.FetchSub(1, sl::Relaxed);
                failedSends++;
            }
        }
        RestoreIpl(prevIpl);

        while (sync.pending.Load(sl::Acquire) != 0)
            sl::HintSpinloop();
        PoolFreeWired(mails, mailSize, SmpHeapTag);

        if (failedSends != 0)
            return NpkStatus::InternalError;

        return NpkStatus::Success;
    }

    size_t FreezeAllCpus(bool allowDefer)
    {
        const CpuId cpuCount = TotalCpuCount();

        CpuId expected = 0;
        CpuId desired = cpuCount;

        //try to become the freeze-master B)
        while (!freezeControl.CompareExchange(expected, desired))
        {
            //`freezeControl` was non-zero meaning another cpu has already
            //started a freeze. If `allowDefer` is set, we voluntarily freeze
            //the current cpu and allow the other cpu to continue its operation.
            //If `allowDefer` is cleared, we return 0 to the caller and it
            //handles the conflict.
            if (!allowDefer)
                return 0;

            HandleFreezing();
            expected = 0;
        }

        auto startTime = GetMonotonicTime();
        auto endTime = startTime.epoch;
        do
        {
            if (GetMonotonicTime().epoch >= endTime)
            {
                for (size_t i = 0; i < cpuCount; i++)
                    HwSendIpi(i);

                startTime = GetMonotonicTime();
                endTime = startTime.epoch;
                endTime += FreezePingTime.Rebase(startTime.Frequency).ticks;
            }
            
            sl::HintSpinloop();
        }
        while (freezeControl.Load() != 1);

        return cpuCount;
    }

    void ThawAllCpus()
    {
        CpuId expected = 1;
        CpuId desired = 0;

        //an atomic store would suffice, but the cmpexchg is a nice sanity
        //check.
        NPK_ASSERT(freezeControl.CompareExchange(expected, desired));
    }

    void RunOnFrozenCpus(void (*What)(void* arg), void* arg, bool includeSelf)
    {
        NPK_ASSERT(freezeControl.Load(sl::Acquire) == 1);
        NPK_ASSERT(freezeCmdControl.Load(sl::Acquire) == 0);

        freezeArg = arg;
        freezeCommand = What;
        freezeTarget = FreezeTargetAll;
        freezeCmdControl.Store(TotalCpuCount(), sl::Release);

        while (freezeCmdControl.Load(sl::Acquire) != 1)
            sl::HintSpinloop();

        if (includeSelf)
            What(arg);

        freezeCmdControl.Store(0, sl::Release);
    }

    void RunOnFrozenCpu(CpuId who, void (*What)(void* arg), void* arg)
    {
        NPK_ASSERT(freezeControl.Load(sl::Acquire) == 1);
        NPK_ASSERT(freezeCmdControl.Load(sl::Acquire) == 0);
        NPK_ASSERT(who < TotalCpuCount());

        freezeArg = arg;
        freezeCommand = What;
        freezeTarget = who;
        freezeCmdControl.Store(2, sl::Release);

        while (freezeCmdControl.Load(sl::Acquire) != 1)
            sl::HintSpinloop();

        freezeCmdControl.Store(0, sl::Release);
    }

    void SetCpuPerformanceData(CpuId who, uint8_t performance,
        uint8_t efficiency)
    {
        auto* status = RemoteStatus(who);
        if (status == nullptr)
            return;

        auto p = status->performanceCapacity.Exchange(performance, sl::AcqRel);
        auto e = status->efficiencyClass.Exchange(efficiency, sl::AcqRel);

        Log("Performance/efficiency update for cpu %zu: perf %u -> %u, "
            "eff %u -> %u", LogLevel::Verbose, who, p, performance,
            e, efficiency);
    }
}

namespace Npk::Private
{
    CPU_LOCAL(uintptr_t, static myNodeLocals);

    void SetMyNodePointer(uintptr_t addr)
    {
        myNodeLocals = addr;
    }

    uintptr_t MyNodeLocals()
    {
        return *myNodeLocals;
    }
}
