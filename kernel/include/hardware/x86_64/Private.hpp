#pragma once

#include <private/Hardware.hpp>
#include <Core.hpp>

extern "C"
{
    extern char ApSpinupBlob[];
    extern char ApSpinupBlobData[];
    extern char _EndOfApSpinupBlob[];
}

namespace Npk
{
    constexpr uint8_t Int3Opcode = 0xCC;

    struct TrapFrame
    {
        HwExceptionFlags jacketFlags;
        void* jacketStack;
        void (*jacketPc)(void* stack);
        uint16_t ds;
        uint16_t es;
        ExecStatus savedStatus;

        uint64_t r15;
        uint64_t r14;
        uint64_t r13;
        uint64_t r12;
        uint64_t r11;
        uint64_t r10;
        uint64_t r9;
        uint64_t r8;
        uint64_t rbp;
        uint64_t rdi;
        uint64_t rsi;
        uint64_t rdx;
        uint64_t rcx;
        uint64_t rbx;
        uint64_t rax;
        uint64_t vector;
        uint64_t ec;

        struct
        {
            uint64_t rip;
            uint64_t cs;
            uint64_t flags;
            uint64_t rsp;
            uint64_t ss;
        } iret;
    };
    SL_ASSERT_OFFSET(TrapFrame, jacketStack, 8);
    SL_ASSERT_OFFSET(TrapFrame, jacketPc, 16);
    SL_ASSERT_OFFSET(TrapFrame, ds, 24);
    SL_ASSERT_OFFSET(TrapFrame, es, 26);
    SL_ASSERT_OFFSET(TrapFrame, r15, 32);

    struct SwitchFrame
    {
        uint64_t rdi;
        uint64_t rsi;
        uint64_t rbx;
        uint64_t rbp;
        uint64_t r12;
        uint64_t r13;
        uint64_t r14;
        uint64_t r15;
        uint64_t flags;
    };

    struct SL_PACKED(Tss
    {
        uint32_t reserved0;
        uint64_t rsp[3];
        uint64_t reserved1;
        uint64_t ist[7];
        uint64_t reserved2;
        uint16_t reserved3;
        uint16_t iopbOffset;
    });
    static_assert(sizeof(Tss) == 104);
    SL_ASSERT_OFFSET(Tss, rsp, 4);

    constexpr uint16_t UserDataSelector = 0x20 | 3;
    constexpr uint16_t UserCodeSelector = 0x28 | 3;
    constexpr uint16_t TssSelector = 0x38;

    extern Paddr apBootPage;
    extern Paddr kernelRoot;
    extern sl::Span<uint32_t> apicIds; //indexed by software cpuid.

    void InitUarts();
    void InitMachineChecking();
    void InitLocalAlarm();

    void HandleAlarmInterrupt();
    void HandleDebugException(TrapFrame* frame, bool int3);
    void HandleMachineCheckException(TrapFrame* frame);

    void InitLocalExtendedState();

    void SetUserExceptionExit(TrapFrame* frame, uintptr_t faultAddr = 0,
        NpkStatus faultStatus = NpkStatus::Success);
    void SetUserRetryExit(TrapFrame* frame);
    extern "C" void* UserInterruptReturn(TrapFrame* frame);
}
