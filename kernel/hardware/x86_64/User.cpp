#include <hardware/x86_64/Private.hpp>
#include <hardware/x86_64/Cpuid.hpp>
#include <Hardware.hpp>
#include <Vm.hpp>
#include <lib/Maths.hpp>

namespace Npk
{
    constexpr HeapTag UserHeapTag = NPK_MAKE_HEAP_TAG("User");
    constexpr size_t FxSaveSize = 512;
    constexpr uint64_t Xcr0X87 = 1 << 0;
    constexpr uint64_t Xcr0Sse = 1 << 1;
    constexpr uint64_t Xcr0Avx = 1 << 2;
    constexpr uint64_t Xcr0Avx512 = 0b111 << 5;

    struct UserFrame
    {
        uint64_t type;

        struct
        {
            uint64_t errorCode;
        } invalidState;

        struct
        {
            uint64_t code;
        } exit;

        struct
        {
            uint64_t function;
            uint64_t arg0;
            uint64_t arg1;
            uint64_t arg2;
            uint64_t arg3;
            uint64_t arg4;
            uint64_t arg5;
            uint64_t userPc;
            uint64_t userSp;
        } syscall;
    };

    static size_t extendedSize;
    static bool useXsave;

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

    void HwPrimeUserContext(HwUserContext* context, uintptr_t entry, 
        uintptr_t arg, uintptr_t stack)
    {
        NPK_CHECK(context != nullptr, );

        context->resumePc = entry;
        context->resumeSp = stack;

        void* framePtr = PoolAllocPaged(sizeof(UserFrame), UserHeapTag);
        NPK_CHECK(framePtr != nullptr, );

        context->frame = static_cast<UserFrame*>(framePtr);
        //TODO: rig up argument passing
    }

    void HwCleanupUserContext(HwUserContext* context)
    {
        NPK_CHECK(context != nullptr, );
        NPK_CHECK(context->frame != nullptr, );

        auto result = PoolFreePaged(context->frame, sizeof(UserFrame), 
            UserHeapTag);
        NPK_ASSERT(result == NpkStatus::Success);

        context->frame = nullptr;
        context->resumePc = 0;
        context->resumeSp = 0;
    }

    HwUserExitInfo HwEnterUserContext(HwUserContext* context)
    {
        HwUserExitInfo exitInfo {};
        exitInfo.type = HwUserExitType::InvalidEntryState;

        if (context == nullptr)
        {
            exitInfo.subtype = 0;
            return exitInfo;
        }

        if (context->frame == nullptr)
        {
            exitInfo.subtype = 1;
            return exitInfo;
        }

        if (!HwIsCanonicalUserAddress(context->resumePc))
        {
            exitInfo.subtype = 2;
            return exitInfo;
        }

        if (!HwIsCanonicalUserAddress(context->resumeSp))
        {
            exitInfo.subtype = 3;
            return exitInfo;
        }

        //TODO: also populate tss->rsp0
        const uint64_t targetPc = context->resumePc;
        const uint64_t targetSp = context->resumeSp;
        const uint64_t frameAddr = reinterpret_cast<uint64_t>(context->frame);

        const bool prevIntrs = IntrsOff();
        asm volatile(R"(
            pushf
            push %%rbx
            push %%rcx;
            push %%rdx;
            push %%rsi;
            push %%rdi;
            push %%rbp;
            push %%r8;
            push %%r9;
            push %%r10;
            push %%r11;
            push %%r12;
            push %%r13;
            push %%r14;
            push %%r15;

            push %0;
            lea 1f(%%rip), %%rax;
            push %%rax;
            mov %%rsp, %%gs:24;

            swapgs;
            mov $(0x30 | 3), %%eax;
            mov %%ax, %%ds;
            mov %%ax, %%es;
            mov %%ax, %%fs;
            mov %%ax, %%gs;

            push $(0x30 | 3);
            push %2;
            push $0x202;
            push $(0x28 | 3);
            push %1;

            xor %%rax, %%rax;
            xor %%rbx, %%rbx;
            xor %%rcx, %%rcx;
            xor %%rdx, %%rdx;
            xor %%rsi, %%rsi;
            xor %%rdi, %%rdi;
            xor %%rbp, %%rbp
            xor %%r8, %%r8;
            xor %%r9, %%r9;
            xor %%r10, %%r10;
            xor %%r11, %%r11;
            xor %%r12, %%r12;
            xor %%r13, %%r13;
            xor %%r14, %%r14;
            xor %%r15, %%r15;
            iretq;

        1:
            xor %%eax, %%eax;
            mov %%rax, %%gs:24;

            pop %%rax
            pop %%r15;
            pop %%r14;
            pop %%r13;
            pop %%r12;
            pop %%r11;
            pop %%r10;
            pop %%r9;
            pop %%r8;
            pop %%rbp;
            pop %%rdi;
            pop %%rsi;
            pop %%rdx;
            pop %%rcx;
            pop %%rbx
            popf
        )" 
            :
            : "m"(frameAddr), "m"(targetPc), "m"(targetSp)
            :);
        if (prevIntrs)
            IntrsOn();

        exitInfo.type = static_cast<HwUserExitType>(context->frame->type);

        switch (exitInfo.type)
        {
        case HwUserExitType::InvalidEntryState:
            exitInfo.subtype = context->frame->invalidState.errorCode;
            break;

        case HwUserExitType::Exit:
            exitInfo.subtype = context->frame->exit.code;

            if (context->feats.logExit)
            {
                Log("User thread %p (kernel=%p) exited with code %zu",
                    LogLevel::Trace, context, GetCurrentThread(),
                    exitInfo.subtype);
            }
            break;

        case HwUserExitType::Syscall:
            exitInfo.subtype = context->frame->syscall.function;

            if (context->feats.logSyscallLevel > 0)
            {
                Log("Syscall from %p (kernel=%p), number=%zu", 
                    LogLevel::Trace, context, GetCurrentThread(), 
                    exitInfo.subtype);
            }
            if (context->feats.logSyscallLevel > 1)
            {
                Log("LogSyscallLevel == 2: TODO: dump arguments", 
                    LogLevel::Error);
            }
            break;
        }

        return exitInfo;
    }

    bool HwGetSetUserContextFeature(HwUserContext* context, HwUserFeature feat,
        size_t* value, bool set)
    {
        NPK_CHECK(context != nullptr, false);
        NPK_CHECK(value != nullptr, false);

        switch (feat)
        {
        case HwUserFeature::LogExit:
            if (set)
                context->feats.logExit = *value;
            else
                *value = context->feats.logExit;
            return true;

        case HwUserFeature::LogSyscall:
            if (set)
                context->feats.logSyscallLevel = sl::Clamp(*value, 0ul, 2ul);
            else
                *value = context->feats.logSyscallLevel;
            return true;
        }

        return false;
    }
}
