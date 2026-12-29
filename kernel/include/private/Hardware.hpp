#pragma once

#include <Hardware.hpp>

namespace Npk
{
    struct PageFaultResult
    {
        NpkStatus status;
    };

    /* Upcall into generic part of kernel, happens at interrupt IPL and with
     * interrupts disabled. Informs the kernel that the alarm expired based
     * on the last call to `ArmAlarm()`.
     */
    void DispatchAlarm();

    /* Upcall into generic part of kernel, happens at interrupt IPL and with
     * interrupts disabled. Notifies the kernel that another cpu wants
     * the attention of this one.
     */
    void DispatchIpi();

    /* Upcall into generic part of kernel, happens at interrupt IPL and with
     * interrupts disabled. Called when a device interrupt is fired,
     * `handle` contains the opaque handle the kernel provided when
     * the interrupt was allocated.
     */
    void DispatchInterrupt(size_t handle);

    /* Upcall into generic part of kernel, happens at interrupt IPL and with
     * interrupts disabled. Informs the kernel that a page fault occurred at
     * passive IPL.
     * A success indicates the fault was resolved and mappings updated to
     * satisfy the request. A failure code means nothing changed and describes
     * why. A failure code will be passed to whoever needs to know about it
     * (an exception jacket, user context exit, kernel panic).
     *
     * User faults are resolved against the active user map, if any. A user
     * fault outside of a user access window (`ExecStatusFlag::UserAccess` being
     * set) will not be reported as a page fault here.
     * Fetch faults are only reported if that is a useful distinction for the
     * MMU: if the mmu has no fetch permission, fetch faults dont happen because
     * readable implies executable.
     */
    PageFaultResult DispatchPageFault(uintptr_t addr, bool write, bool fetch,
        bool user);
}
