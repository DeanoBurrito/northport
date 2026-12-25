#pragma once

#include "../Core.hpp"

/* This file (and the ::Private namespace) contains declarations only intended
 * for use by other components of the kernel core. No promises are made about
 * the effects of anything here remaining stable.
 */
namespace Npk::Private
{
    void ReclaimLoaderMemory(PageList& list, size_t pageCount);
    void ResetCycleAccounts(CycleAccount first);
    void SetMyNodePointer(uintptr_t addr);
    void InitLocalScheduler(ThreadContext* idle);
    void InitLocalWorker(void* stack = nullptr);
    void InitPageAccessCache(uintptr_t slotsBase, size_t slotsCount);

    void ClearIplPending(IplWord bits);
    void SignalPendingWaitables();
    void OnAlarmIpl();

    void BeginCpuVigil(Vigil& vigil, uint64_t budgetNs, VigilOverrun overrun);
    void EndCpuVigil(Vigil& vigil);
    bool CpuVigilsActive();

    //called per alarm pass, at alarm IPL.
    void CheckVigils();

    //called when `thread` has just been switched to, at Dpc IPL.
    void ArmThreadVigils(ThreadContext* thread);

    //called at or below DPC IPL, reports outstanding overruns for the current
    //thread and returns the earliest deadling still pending (or 0 for none).
    uint64_t CheckThreadVigils();

    //returns whether scheduler accepted beginning a wait. If false means
    //the caller (wait subsystem) should re-check its state.
    bool BeginWait(sl::Span<WaitEntry> waitingOn);
    void EndWait();
    void WakeThread(ThreadContext* thread);

    void WorkItemThreadEntry(void* arg);

    bool MemSwapStoreEnabled();
    NpkStatus InitMemorySwapStore(Paddr base, size_t pages);

    void CheckPendingRcuQuiesce();

    void AcquirePanicOutputs(LogSinkList& sinks);
}
