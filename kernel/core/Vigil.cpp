#include <private/Core.hpp>

namespace Npk
{
    constexpr uint64_t VigilNever = ~uint64_t { 0 };

    struct VigilState
    {
        ClockEvent event;
        sl::Atomic<uint64_t> armedFor;
        sl::Atomic<Vigil*> list;
    };

    CPU_LOCAL(VigilState, localVigils);

    static uint64_t GetDeadlineNs(const Vigil& vigil)
    {
        const auto began = vigil.began.epoch;
        if (vigil.budgetNs > VigilNever - began)
            return VigilNever;

        return began + vigil.budgetNs;
    }

    static uint64_t GetNextDeadline(Vigil* chain)
    {
        uint64_t earliest = 0;
        for (auto* scan = chain; scan != nullptr; scan = scan->outer)
        {
            if (scan->reported)
                continue;

            const auto deadline = GetDeadlineNs(*scan);
            if (earliest == 0 || deadline < earliest)
                earliest = deadline;
        }

        return earliest;
    }

    static void ArmForVigilDeadline(uint64_t deadline)
    {
        if (deadline == 0)
            return;

        const auto seen = localVigils->armedFor.Load(sl::Relaxed);
        if (seen != 0 && seen <= deadline)
            return;

        const auto prevIpl = EnsureIpl(Ipl::Alarm);
        auto& cpu = *localVigils;

        const auto armed = cpu.armedFor.Load(sl::Relaxed);
        if (armed == 0 || deadline < armed)
        {
            CancelClockEvent(&cpu.event);

            auto result = ResetClockEvent(&cpu.event, deadline, {}, {});
            if (result == NpkStatus::Success)
            {
                AddClockEvent(&cpu.event);
                cpu.armedFor.Store(deadline, sl::Relaxed);
            }
        }

        RestoreIpl(prevIpl);
    }

    static void ResetVigil(Vigil& vigil, Vigil* outer, uint64_t budgetNs,
        VigilOverrun overrun)
    {
        NPK_ASSERT(overrun != nullptr);

        vigil.outer = outer;
        vigil.overrun = overrun;
        vigil.budgetNs = budgetNs;
        vigil.entryIpl = CurrentIpl();
        vigil.reported = false;
        vigil.began = GetMonotonicTime();
    }

    //returns the deadline of the next non-expired vigil.
    static uint64_t ReportOverruns(Vigil* chain, uint64_t now,
        uint64_t earliest)
    {
        for (auto* scan = chain; scan != nullptr; scan = scan->outer)
        {
            if (scan->reported)
                continue;

            //allow for a little slack in the timestamps, cpus may not be
            //perfectly in sync.
            uint64_t elapsed = 0;
            if (now > scan->began.epoch)
                elapsed = now - scan->began.epoch;

            if (elapsed < scan->budgetNs)
            {
                const auto deadline = GetDeadlineNs(*scan);
                if (earliest == 0 || deadline < earliest)
                    earliest = deadline;

                continue;
            }

            scan->reported = true;
            scan->overrun(scan, elapsed);
        }

        return earliest;
    }

    void Private::BeginCpuVigil(Vigil& vigil, uint64_t budgetNs,
        VigilOverrun overrun)
    {
        NPK_ASSERT(CurrentIpl() >= Ipl::Dpc);
        NPK_ASSERT(CurrentIpl() < Ipl::Alarm);

        auto& cpu = *localVigils;

        ResetVigil(vigil, cpu.list.Load(sl::Relaxed), budgetNs, overrun);
        cpu.list.Store(&vigil, sl::Release);

        ArmForVigilDeadline(GetDeadlineNs(vigil));
    }

    void Private::EndCpuVigil(Vigil& vigil)
    {
        auto& cpu = *localVigils;

        NPK_ASSERT(cpu.list.Load(sl::Relaxed) == &vigil);
        NPK_ASSERT(CurrentIpl() == vigil.entryIpl);

        cpu.list.Store(vigil.outer, sl::Release);
    }

    bool Private::CpuVigilsActive()
    {
        return localVigils->list.Load(sl::Relaxed) != nullptr;
    }

    void Private::CheckVigils()
    {
        auto& cpu = *localVigils;
        const auto now = GetMonotonicTime().epoch;

        const auto armed = cpu.armedFor.Load(sl::Relaxed);
        if (armed != 0 && armed <= now)
            cpu.armedFor.Store(0, sl::Relaxed);

        auto next = ReportOverruns(cpu.list.Load(sl::Acquire), now, 0);
        auto* thread = GetCurrentThread();
        if (thread != nullptr)
            next = ReportOverruns(thread->vigils.Load(sl::Acquire), now, next);

        ArmForVigilDeadline(next);
    }

    void Private::ArmThreadVigils(ThreadContext* thread)
    {
        ArmForVigilDeadline(GetNextDeadline(thread->vigils.Load(sl::Acquire)));
    }

    uint64_t Private::CheckThreadVigils()
    {
        NPK_ASSERT(CurrentIpl() <= Ipl::Dpc);

        auto* chain = GetCurrentThread()->vigils.Load(sl::Relaxed);
        if (chain == nullptr)
            return 0;

        const auto prevIpl = RaiseIpl(Ipl::Alarm);
        const auto next = ReportOverruns(chain, GetMonotonicTime().epoch, 0);
        LowerIpl(prevIpl);

        return next;
    }

    NpkStatus BeginVigil(Vigil& vigil, sl::TimeCount budget,
        VigilOverrun overrun)
    {
        NPK_ASSERT(CurrentIpl() <= Ipl::Dpc);

        if (budget.frequency == 0 || overrun == nullptr)
            return NpkStatus::InvalidArg;

        constexpr auto MaxBudget = static_cast<decltype(budget.ticks)>(~0);
        if (budget.ticks / budget.frequency >= MaxBudget / sl::Nanos)
            return NpkStatus::TooLarge;
        const auto budgetNs = budget.Rebase(sl::Nanos).ticks;

        auto* thread = GetCurrentThread();
        NPK_ASSERT(thread != nullptr);

        ResetVigil(vigil, thread->vigils.Load(sl::Relaxed), budgetNs, overrun);
        thread->vigils.Store(&vigil, sl::Release);

        ArmForVigilDeadline(GetDeadlineNs(vigil));

        return NpkStatus::Success;
    }

    void EndVigil(Vigil& vigil)
    {
        auto* thread = GetCurrentThread();
        NPK_ASSERT(thread->vigils.Load(sl::Relaxed) == &vigil);
        NPK_ASSERT(CurrentIpl() == vigil.entryIpl);

        thread->vigils.Store(vigil.outer, sl::Release);
    }

    VigilAction ReadVigilActionConfig(sl::StringSpan key,
        sl::Opt<VigilAction> defaultValue)
    {
        const auto value = ReadConfigString(key, {});
        if (value == "log"_span)
            return VigilAction::Log;
        if (value == "cancel"_span)
            return VigilAction::Cancel;
        if (value == "panic"_span)
            return VigilAction::Panic;

        if (value.Size() != 0)
        {
            Log("Unknown action \"%.*s\" for %.*s, using the default",
                LogLevel::Warning, (int)value.Size(), value.Begin(),
                (int)key.Size(), key.Begin());
        }

        if (defaultValue.HasValue())
            return *defaultValue;
        if (ReadConfigUint("npk.debugger.enable"_span, 0) != 0)
            return VigilAction::Log;

        return VigilAction::Panic;
    }
}
