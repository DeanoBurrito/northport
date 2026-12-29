#include <hardware/x86_64/Private.hpp>
#include <hardware/x86_64/LocalApic.hpp>
#include <Core.hpp>

namespace Npk
{
    constexpr uint32_t UserExitVectors = 0x2B387B;
    constexpr uint64_t Dr6SafeAfterUser = 0xFFFF'0FF0;

    constexpr const char ReservedVectorStr[] = "reserved vector";
    constexpr const char* ExceptionNames[0x20] =
    {
        "divide error",
        "debug exception",
        "nmi",
        "breakpoint",
        "overflow",
        "bound range exceeded",
        "invalid opcode",
        "device not available",
        "double fault",
        "coprocessor segment overrun",
        "invalid tss",
        "segment not present",
        "stack-segment fault",
        "general protection fault",
        "page fault",
        ReservedVectorStr,
        "x87 floating-point error",
        "alignment check",
        "machine check",
        "simd floating-point exception",
        "virtualization exception",
        "control protection exception",
        ReservedVectorStr,
        ReservedVectorStr,
        ReservedVectorStr,
        ReservedVectorStr,
        ReservedVectorStr,
        ReservedVectorStr,
        "hypervisor injection exception",
        "vmm communication exception",
        "security exception",
        ReservedVectorStr,
    };

    SL_TAGGED(cpubase, CoreLocalHeader localHeader);

    static void SetFrameForJacket(TrapFrame* frame, HwExceptionFlag which,
        NpkStatus status)
    {
        NPK_ASSERT(frame->jacketPc != nullptr);
        NPK_ASSERT(frame->jacketStack != nullptr);

        frame->iret.rip = (uint64_t)frame->jacketPc;
        frame->rdi = (uint64_t)frame->jacketStack;
        frame->rsi = static_cast<uint64_t>(status);
        frame->jacketFlags = which;
    }

    static void HandleRefusedPageFault(TrapFrame* frame, uintptr_t addr,
        const PageFaultResult& verdict, bool user)
    {
        const bool transient = verdict.status == NpkStatus::Shortage
            || verdict.status == NpkStatus::Retry;

        if (user && transient)
            SetUserRetryExit(frame);
        else if (user)
            SetUserExceptionExit(frame, addr, verdict.status);
        else if (frame->jacketFlags.Has(HwExceptionFlag::BadPageFault))
        {
            SetFrameForJacket(frame, HwExceptionFlag::BadPageFault,
                verdict.status);
        }
        else
        {
            Panic("Bad kernel page fault: addr=0x%tx, ec=0x%tx, status=%u (%s)",
                frame, addr, frame->ec, (unsigned)verdict.status,
                StatusStr(verdict.status));
        }
    }

    static bool IsSumacViolation(TrapFrame* frame)
    {
        if ((frame->ec & 0b100) != 0)
            return false;

        const uintptr_t addr = READ_CR(2);
        const auto userRange = HwGetUserAddressRange();
        if (addr < userRange.base || addr >= userRange.top)
            return false;

        const bool fetch = frame->ec & 0b10000;
        const bool sumacBypassed = 
            frame->savedStatus.Has(ExecStatusFlag::UserAccess);

        return fetch || !sumacBypassed;
    }

    static void DispatchTrap(TrapFrame* frame)
    {
        RemoteStatus(MyCoreId())->lastIntrFrame = frame;

        if ((frame->iret.cs & 3) != 0)
        {
            ExitNoEpochState(MySystemDomain().rcu, MyRelativeCoreId());

            const bool validFromUser = UserExitVectors & (1u << frame->vector);
            if (frame->vector < 0x20 && validFromUser)
            {
                //make sure user status bits dont leak into a kernel debugger
                //trap.
                if (frame->vector == 0x1)
                    WRITE_DR(6, Dr6SafeAfterUser);

                SetUserExceptionExit(frame);
                RemoteStatus(MyCoreId())->lastIntrFrame = nullptr;

                return;
            }
        }

        if (frame->vector == 0x1 || frame->vector == 0x3)
            return HandleDebugException(frame, frame->vector == 3);

        auto prevIpl = RaiseIpl(Ipl::Interrupt);

        bool suppressEoi = false;
        switch (frame->vector)
        {
        case 0x2: //NMI, we dont currently use these
            NPK_UNREACHABLE();

        case 0x8: //double fault :(
            Panic("Double fault occured", frame);

        case 0xD: //general protection fault
            if (frame->jacketFlags.Has(HwExceptionFlag::BadIo))
            {
                SetFrameForJacket(frame, HwExceptionFlag::BadIo,
                    NpkStatus::InternalError);
            }
            else
            {
                Panic("Unhandled vector %u (%s), ec=%tu", frame, frame->vector,
                    ExceptionNames[frame->vector], frame->ec);
            }
            suppressEoi = true;
            break;

        case 0xE: //page fault
            if (frame->jacketFlags.Has(HwExceptionFlag::PageFault))
            {
                SetFrameForJacket(frame, HwExceptionFlag::PageFault,
                    NpkStatus::NotAvailable);
            }
            else if (prevIpl != Ipl::Passive)
            {
                Panic("Page fault at non-passive IPL, addr=0x%tx, ec=0x%tx", 
                    frame, READ_CR(2), frame->ec);
            }
            else if (IsSumacViolation(frame))
            {
                if (frame->jacketFlags.Has(HwExceptionFlag::BadPageFault))
                {
                    SetFrameForJacket(frame, HwExceptionFlag::BadPageFault,
                        NpkStatus::PermissionDenied);
                }
                else
                {
                    Panic("Kernel user memory access outside of sumac window:"
                        " addr=0x%tx, ec=0x%tx", frame, READ_CR(2), frame->ec);
                }
            }
            else
            {
                const bool write = frame->ec & 0b10;
                const bool user = frame->ec & 0b100;
                const bool fetch = frame->ec & 0b10000;

                const uintptr_t addr = READ_CR(2);
                const auto verdict = DispatchPageFault(addr, write, fetch,
                    user);

                if (verdict.status != NpkStatus::Success)
                    HandleRefusedPageFault(frame, addr, verdict, user);
            }
            suppressEoi = true;
            break;

        case 0x12: //machine check exception
            HandleMachineCheckException(frame);
            suppressEoi = true;
            break;

        case LapicSpuriousVector:
            suppressEoi = true;
            break;

        case LapicErrorVector:
            HandleLapicErrorInterrupt();
            break;

        case LapicTimerVector:
            HandleAlarmInterrupt();
            break;

        case LapicIpiVector:
            DispatchIpi();
            break;

        default:
            if (frame->vector < 0x20)
            {
                Panic("Unhandled vector %u (%s), ec=%tu", frame, frame->vector,
                    ExceptionNames[frame->vector], frame->ec);
            }

            DispatchInterrupt(frame->vector - 0x20);
            break;
        }
        
        RemoteStatus(MyCoreId())->lastIntrFrame = nullptr;
        if (!suppressEoi)
            SignalEoi();
        LowerIpl(prevIpl);
    }

    extern "C" void InterruptDispatch(TrapFrame* frame)
    {
        //backup the current thread's exec status word, then reset it for the
        //duration of the handler.
        auto* thread = GetCurrentThread();

        frame->savedStatus.Reset();
        if (thread != nullptr)
        {
            frame->savedStatus = thread->exec.status;
            thread->exec.status.Reset();
        }

        DispatchTrap(frame);

        if (thread != nullptr)
            thread->exec.status = frame->savedStatus;
    }
}
