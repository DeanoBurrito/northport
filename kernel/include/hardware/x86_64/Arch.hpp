#pragma once

#include <Hardware.hpp>

#define NPK_MAKE_HW_REG(name, type, index) \
    constexpr HwReg HwReg_##name = \
        (HwReg)(index + ((size_t)HwRegType::type << HwRegShift))

namespace Npk
{
    NPK_MAKE_HW_REG(rax, General, 0);
    NPK_MAKE_HW_REG(rbx, General, 1);
    NPK_MAKE_HW_REG(rcx, General, 2);
    NPK_MAKE_HW_REG(rdx, General, 3);
    NPK_MAKE_HW_REG(rdi, General, 4);
    NPK_MAKE_HW_REG(rsi, General, 5);
    NPK_MAKE_HW_REG(rbp, General, 6);
    NPK_MAKE_HW_REG(rsp, General, 7);
    NPK_MAKE_HW_REG(r8 , General, 8);
    NPK_MAKE_HW_REG(r9 , General, 9);
    NPK_MAKE_HW_REG(r10, General, 10);
    NPK_MAKE_HW_REG(r11, General, 11);
    NPK_MAKE_HW_REG(r12, General, 12);
    NPK_MAKE_HW_REG(r13, General, 13);
    NPK_MAKE_HW_REG(r14, General, 14);
    NPK_MAKE_HW_REG(r15, General, 15);
    NPK_MAKE_HW_REG(st0, FloatingPoint, 0);
    NPK_MAKE_HW_REG(st1, FloatingPoint, 1);
    NPK_MAKE_HW_REG(st2, FloatingPoint, 2);
    NPK_MAKE_HW_REG(st3, FloatingPoint, 3);
    NPK_MAKE_HW_REG(st4, FloatingPoint, 4);
    NPK_MAKE_HW_REG(st5, FloatingPoint, 5);
    NPK_MAKE_HW_REG(st6, FloatingPoint, 6);
    NPK_MAKE_HW_REG(st7, FloatingPoint, 7);
    NPK_MAKE_HW_REG(fctrl, FloatingPoint, 8);
    NPK_MAKE_HW_REG(fstat, FloatingPoint, 9);
    NPK_MAKE_HW_REG(ftag, FloatingPoint, 10);
    NPK_MAKE_HW_REG(fiseg, FloatingPoint, 11);
    NPK_MAKE_HW_REG(fioff, FloatingPoint, 12);
    NPK_MAKE_HW_REG(foseg, FloatingPoint, 13);
    NPK_MAKE_HW_REG(fooff, FloatingPoint, 14);
    NPK_MAKE_HW_REG(fop, FloatingPoint, 15);
    NPK_MAKE_HW_REG(xmm0, Vector, 0);
    NPK_MAKE_HW_REG(xmm1, Vector, 1);
    NPK_MAKE_HW_REG(xmm2, Vector, 2);
    NPK_MAKE_HW_REG(xmm3, Vector, 3);
    NPK_MAKE_HW_REG(xmm4, Vector, 4);
    NPK_MAKE_HW_REG(xmm5, Vector, 5);
    NPK_MAKE_HW_REG(xmm6, Vector, 6);
    NPK_MAKE_HW_REG(xmm7, Vector, 7);
    NPK_MAKE_HW_REG(xmm8, Vector, 8);
    NPK_MAKE_HW_REG(xmm9, Vector, 9);
    NPK_MAKE_HW_REG(xmm10, Vector, 10);
    NPK_MAKE_HW_REG(xmm11, Vector, 11);
    NPK_MAKE_HW_REG(xmm12, Vector, 12);
    NPK_MAKE_HW_REG(xmm13, Vector, 13);
    NPK_MAKE_HW_REG(xmm14, Vector, 14);
    NPK_MAKE_HW_REG(xmm15, Vector, 15);
    NPK_MAKE_HW_REG(mxcsr, Vector, 16);
    NPK_MAKE_HW_REG(cs, System, 0);
    NPK_MAKE_HW_REG(ss, System, 1);
    NPK_MAKE_HW_REG(ds, System, 2);
    NPK_MAKE_HW_REG(es, System, 3);
    NPK_MAKE_HW_REG(fs, System, 4);
    NPK_MAKE_HW_REG(gs, System, 5);

    void CommonCpuSetup();

    struct HwWakeTarget
    {
        uint32_t lapicId;
    };

    SL_ALWAYS_INLINE
    constexpr size_t PfnShift()
    {
        return 12;
    }

    struct UserActivationState;
    struct Tss;

    struct CoreLocalHeader
    {
        CpuId swId;
        uintptr_t selfAddr;
        ThreadContext* currThread;
        void* kernelResumeSp;
        void (*ExceptRecoveryPc)(void* stack);
        void* exceptRecoveryStack;
        IplWord ipl;
        HwExceptionFlags exceptFlags;
        UserActivationState* enteredState;
        uintptr_t userRspScratch;
        Tss* tss;
        sl::Atomic<void*>* extendedOwner;
    };
    SL_ASSERT_OFFSET(CoreLocalHeader, kernelResumeSp, 24);
    SL_ASSERT_OFFSET(CoreLocalHeader, ExceptRecoveryPc, 32);
    SL_ASSERT_OFFSET(CoreLocalHeader, exceptRecoveryStack, 40);
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);
    SL_ASSERT_OFFSET(CoreLocalHeader, exceptFlags, 56);
    SL_ASSERT_OFFSET(CoreLocalHeader, enteredState, 64);
    SL_ASSERT_OFFSET(CoreLocalHeader, userRspScratch, 72);
    SL_ASSERT_OFFSET(CoreLocalHeader, tss, 80);
    SL_ASSERT_OFFSET(CoreLocalHeader, extendedOwner, 88);

    SL_ALWAYS_INLINE
    CpuId MyCoreId()
    {
        CpuId id;
        asm("mov %%gs:0, %0" : "=r"(id));
        return id;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, swId, 0);

    SL_ALWAYS_INLINE
    uintptr_t MyCpuLocals()
    {
        uintptr_t addr;
        asm("mov %%gs:8, %0" : "=r"(addr));
        return addr;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, selfAddr, 8);

    SL_ALWAYS_INLINE
    IplWord HwGetIplWord()
    {
        IplWord word;
        asm volatile("movl %%gs:48, %0" : "=r"(word));

        return word;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);

    SL_ALWAYS_INLINE
    bool HwInExceptionJacket()
    {
        uintptr_t flags;
        asm volatile("mov %%gs:56, %0" : "=r"(flags));

        return flags != 0;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, exceptFlags, 56);

    SL_ALWAYS_INLINE
    void HwSetIpl(Ipl level)
    {
        asm volatile("movb %0, %%gs:48" :: "ri"(static_cast<uint8_t>(level)));
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);

    SL_ALWAYS_INLINE
    void HwSetPending(IplWord word)
    {
        asm volatile("orl %0, %%gs:48" :: "ri"(word) : "memory");
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);

    SL_ALWAYS_INLINE
    void HwClearPending(IplWord word)
    {
        asm volatile("andl %0, %%gs:48" :: "ri"(~word) : "memory");
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);

    SL_ALWAYS_INLINE
    bool HwCompareExchangeIplWord(IplWord& expected, IplWord desired)
    {
        bool success;
        asm volatile("cmpxchgl %2, %%gs:48"
            : "=@ccz"(success), "+a"(expected)
            : "r"(desired)
            : "memory");

        return success;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, ipl, 48);

    SL_ALWAYS_INLINE
    ThreadContext* GetCurrentThread()
    {
        ThreadContext* ptr;
        asm("mov %%gs:16, %0" : "=r"(ptr));
        return ptr;
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, currThread, 16);

    SL_ALWAYS_INLINE
    void SetCurrentThread(ThreadContext* thread)
    {
        asm("mov %0, %%gs:16" :: "r"(thread));
    }
    SL_ASSERT_OFFSET(CoreLocalHeader, currThread, 16);

    SL_ALWAYS_INLINE
    void WaitForIntr()
    {
        asm("hlt");
    }

    SL_ALWAYS_INLINE
    bool IntrsExchange(bool on)
    {
        uint64_t flags;
        asm("pushf; pop %0" : "=r"(flags) :: "memory");

        if (on)
            asm("sti");
        else
            asm("cli");

        return flags & (1 << 9);
    }

    //x86 doesnt need special handling for user access, a sumac window with
    //normal memory ops are fine.
    constexpr bool HwHasUserAccessOverride = false;

    SL_ALWAYS_INLINE
    uintptr_t HwMaskUserAddress(uintptr_t addr, uintptr_t top)
    {
        const uintptr_t refused = 0x8000'0000'0000'0000;

        asm("cmp %[top], %[addr]; cmovae %[refused], %[addr]"
            : [addr] "+r"(addr)
            : [top] "r"(top), [refused] "r"(refused)
            : "cc");

        return addr;
    }

    constexpr uint8_t DebugEventVector = 0xFB;

    SL_ALWAYS_INLINE
    NpkStatus HwCallDebugger(DebugEventType type, void* data)
    {
        NpkStatus ret;
        asm("int $0xFB; mov %%eax, %0" : "=r"(ret) : "D"(type), "S"(data) : "memory", "rax");
        return ret;
    }
    static_assert(DebugEventVector == 0xFB);

    constexpr size_t HwGetStaticCacheLineSize()
    {
        return 64;
    }

    SL_ALWAYS_INLINE
    size_t HwPageMetadataSize()
    {
        return 0;
    }

    SL_ALWAYS_INLINE
    void HwPageMetadataSave(void* buffer, Paddr page)
    {
        (void)buffer;
        (void)page;
    }

    SL_ALWAYS_INLINE
    void HwPageMetadataRestore(Paddr page, const void* buffer)
    {
        (void)page;
        (void)buffer;
    }

    SL_ALWAYS_INLINE
    void HwCopyPageMetadata(Paddr dest, Paddr src)
    {
        (void)dest;
        (void)src;
    }
}

#define READ_CR(num) ({ uint64_t val; asm("mov %%cr" #num ", %0" : "=r"(val)); val; })
#define WRITE_CR(num, val) do { asm("mov %0, %%cr" #num :: "r"(val) : "memory"); } while (false)
#define READ_DR(num) ({ uint64_t val; asm("mov %%dr" #num", %0" : "=r"(val)); val; })
#define WRITE_DR(num, val) do { asm("mov %0, %%dr" #num :: "r"(val) : "memory"); } while (false)
#define READ_SR(id) ({ uint16_t val; asm("mov %%" #id ", %0" : "=r"(val)); val; })
#define WRITE_SR(id, val) do { asm("mov %0, %%" #id :: "r"(val) : "memory"); } while (false)
