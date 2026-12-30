#include <hardware/x86_64/Private.hpp>
#include <hardware/x86_64/Cpuid.hpp>
#include <hardware/x86_64/Msr.hpp>
#include <hardware/x86_64/LocalApic.hpp>
#include <hardware/x86_64/PvClock.hpp>
#include <hardware/x86_64/Tsc.hpp>
#include <Core.hpp>
#include <Vm.hpp>
#include <private/Entry.hpp>
#include <lib/Memory.hpp>
#include <lib/Maths.hpp>

extern "C" char SysCallEntry[];
extern "C" char BadSysCallEntry[];
extern "C" char InterruptStubsBegin[];
extern "C" char DebugEventEntry[];

namespace Npk
{
    constexpr size_t GdtEntries = 9;
    constexpr size_t TssGdtIndex = TssSelector / 8;
    constexpr size_t ClacLength = 3;
    constexpr uint64_t SyscallFlagsMask = 0x4'7700; //TF, IF, DF, IOPL, NT, AC

    static const uint64_t gdtTemplate[GdtEntries] =
    {
        0,                     //0x00 - null entry, required by spec
        0x00AF'9B00'0000'FFFF, //0x08 - kernel code
        0x00AF'9300'0000'FFFF, //0x10 - kernel data
        0,                     //0x18 - user code 32 (unused)
        0x00AF'F300'0000'FFFF, //0x20 - user data (for sysret)
        0x00AF'FB00'0000'FFFF, //0x28 - user code 64
        0x00AF'F300'0000'FFFF, //0x30 - user data (for sysexit)
        0, 0                   //0x38 - TSS, filled per cpu
    };
    static_assert(TssGdtIndex + 1 < GdtEntries);
    static_assert(UserDataSelector == (0x20 | 3));
    static_assert(UserCodeSelector == (0x28 | 3));

    struct CpuDescriptors
    {
        uint64_t gdt[GdtEntries];
        Tss tss;
    };

    CPU_LOCAL(CpuDescriptors, cpuDescriptors);
    CPU_LOCAL(bool, sumacPresent);

    bool HwSumacExchange(bool on)
    {
        if (!*sumacPresent)
            return on;

        uint64_t flags;
        asm volatile("pushf; pop %0" : "=r"(flags) :: "memory");

        if (on)
            asm volatile("clac" ::: "memory");
        else
            asm volatile("stac" ::: "memory");

        return (flags & (1 << 18)) == 0;
    }

    struct SL_PACKED(DescriptorTableRegister
    {
        uint16_t limit;
        uint64_t base;
    });

    constexpr size_t IdtSize = 0x100;

    struct IdtEntry
    {
        uint64_t data[2];
    } idt[IdtSize];

    static const struct SL_PACKED(
    {
        uint16_t limit = sizeof(idt) - 1;
        uint64_t base = reinterpret_cast<uint64_t>(&idt[0]);
    }) idtr;

    static void LoadDescriptors()
    {
        auto* desc = &cpuDescriptors;
        for (size_t i = 0; i < GdtEntries; i++)
            desc->gdt[i] = gdtTemplate[i];

        desc->tss = {};
        desc->tss.iopbOffset = sizeof(Tss); //no io permission bitmap

        const uint64_t base = reinterpret_cast<uint64_t>(&desc->tss);
        const uint64_t limit = sizeof(Tss) - 1;
        desc->gdt[TssGdtIndex] =
            (limit & 0xFFFF)
            | ((base & 0xFF'FFFF) << 16)
            | (0b1001ull << 40)
            | (1ull << 47)
            | ((limit & 0xF'0000) << 32)
            | ((base & 0xFF00'0000) << 32);
        desc->gdt[TssGdtIndex + 1] = base >> 32;

        auto* header = reinterpret_cast<CoreLocalHeader*>(MyCpuLocals());
        header->tss = &desc->tss;

        const DescriptorTableRegister gdtr
        {
            .limit = sizeof(desc->gdt) - 1,
            .base = reinterpret_cast<uint64_t>(desc->gdt),
        };

        asm volatile(R"(
            lgdt (%0)

            xor %%eax, %%eax
            mov %%ax, %%ds
            mov %%ax, %%ss
            mov %%ax, %%es
            mov %%ax, %%fs

            lea 1f(%%rip), %%rax
            push $0x08
            push %%rax
            lretq
        1:
            ltr %w1
            )" 
            :
            : "r"(&gdtr), "r"(TssSelector)
            : "rax", "memory");
    }

    void CommonCpuSetup()
    {
        LoadDescriptors();

        //each stub starts with a `clac`, which we skip if SMAP isn't available.
        size_t stubOffset = 0;
        if (!CpuHasFeature(CpuFeature::Smap))
            stubOffset = ClacLength;

        for (size_t i = 0; i < IdtSize; i++)
        {
            uint64_t addr = (uintptr_t)InterruptStubsBegin + i * 16;
            if (i == DebugEventVector)
                addr = (uintptr_t)DebugEventEntry;

            addr += stubOffset;
            idt[i].data[0] = (addr & 0xFFFF) | ((addr & 0xFFFF'0000) << 32);
            idt[i].data[0] |= 0x08 << 16; //kernel code selector
            idt[i].data[0] |= ((0b1110ull << 8) | (1ull << 15)) << 32; //type

            //int3 and into are allowed from ring 3.
            if (i == 0x3 || i == 0x4)
                idt[i].data[0] |= (3ull << 13) << 32;
            idt[i].data[1] = addr >> 32;
        }
        asm("lidt %0" :: "m"(idtr));

        uint64_t cr0 = READ_CR(0);
        cr0 &= ~(1 << 30); //clear CD
        cr0 &= ~(1 << 29); //clear NW
        cr0 |= 1 << 16; //set WP
        cr0 |= 1 << 5; //set NE
        cr0 &= ~(1 << 3); //clear TS, extended state is never switched lazily
        cr0 &= ~(1 << 2); //clear EM
        cr0 |= 1 << 1; //set MP
        WRITE_CR(0, cr0);

        uint64_t cr4 = READ_CR(4);
        cr4 &= ~(1 << 2); //clear TSD
        if (CpuHasFeature(CpuFeature::DebugExtensions))
            cr4 |= 1 << 3; //set DE
        cr4 &= ~(1 << 6); //clear MCE
        if (CpuHasFeature(CpuFeature::GlobalPages))
            cr4 |= 1 << 7;
        if (CpuHasFeature(CpuFeature::SSE))
        {
            cr4 |= 1 << 9; //set OXFXSR
            cr4 |= 1 << 10; //set OSXMMEXCPT
        }
        if (CpuHasFeature(CpuFeature::Umip))
            cr4 |= 1 << 11;
        cr4 &= ~(1 << 16); //clear FSGSBASE
        if (CpuHasFeature(CpuFeature::XSave))
            cr4 |= 1 << 18; //enable xsave
        if (CpuHasFeature(CpuFeature::Smep))
            cr4 |= 1 << 20; //enable smep
        if (CpuHasFeature(CpuFeature::Smap))
            cr4 |= 1 << 21;
        WRITE_CR(4, cr4);

        uint64_t efer = ReadMsr(Msr::Efer);
        if (CpuHasFeature(CpuFeature::SysCall))
            efer |= 1 << 0; //enable syscall/sysret
        if (CpuHasFeature(CpuFeature::NoExecute))
            efer |= 1 << 11;
        WriteMsr(Msr::Efer, efer);

        if (CpuHasFeature(CpuFeature::Rdtscp)
            || CpuHasFeature(CpuFeature::Rdpid))
            WriteMsr(Msr::TscAux, 0);

        Log("Control registers set: cr0=0x%tx, cr4=0x%tx, efer=0x%tx", 
                LogLevel::Verbose, cr0, cr4, efer);

        sumacPresent = CpuHasFeature(CpuFeature::Smap);
        if (*sumacPresent)
            asm("clac" ::: "memory");

        if (CpuHasFeature(CpuFeature::SysCall))
        {
            WriteMsr(Msr::Star, ((0x18ull | 3) << 48) | (0x8ull << 32));
            WriteMsr(Msr::LStar, reinterpret_cast<uint64_t>(SysCallEntry));
            WriteMsr(Msr::CStar, reinterpret_cast<uint64_t>(BadSysCallEntry));
            WriteMsr(Msr::SFMask, SyscallFlagsMask);

            Log("Setup for syscall/sysret: star=0x%tx, lstar=0x%tx, "
                "cstar=0x%tx, sfmask=0x%tx",
                LogLevel::Verbose, ReadMsr(Msr::Star), ReadMsr(Msr::LStar), 
                ReadMsr(Msr::CStar), ReadMsr(Msr::SFMask));
        }

        //TODO: PAT setup
        InitLocalExtendedState();
        InitMachineChecking();
    }

    void HwSetMyLocals(uintptr_t where, CpuId softwareId)
    {
        auto tls = reinterpret_cast<CoreLocalHeader*>(where);
        tls->swId = softwareId;
        tls->selfAddr = where;
        tls->currThread = nullptr;
        tls->ExceptRecoveryPc = nullptr;
        tls->ipl = static_cast<IplWord>(Ipl::Passive);
        tls->enteredState = nullptr;
        tls->extendedOwner = nullptr;

        WriteMsr(Msr::GsBase, where);
        Log("Cpu %zu locals at %p", LogLevel::Info, softwareId, tls);
    }

    void HwPrimeThread(HwThreadContext** store, uintptr_t stub, uintptr_t entry,
        uintptr_t arg, uintptr_t stack)
    {
        constexpr size_t StackAlignment = 16;
        constexpr size_t NullLength = 24;

        SwitchFrame frame {};
        sl::MemSet(&frame, 0, sizeof(frame));
        frame.flags = 0x202;
        frame.rdi = reinterpret_cast<uint64_t>(arg);
        frame.rsi = reinterpret_cast<uint64_t>(entry);

        stack = sl::AlignDown(stack, StackAlignment);
        sl::MemSet(reinterpret_cast<void*>(stack - NullLength), 0, NullLength);
        stack -= NullLength;
        sl::MemCopy(reinterpret_cast<void*>(stack - sizeof(stub)), 
            &stub, sizeof(stub));
        stack -= sizeof(stub);

        stack = sl::AlignDown(stack, alignof(SwitchFrame));
        auto* dest = reinterpret_cast<SwitchFrame*>(stack);
        dest--;
        sl::MemCopy(dest, &frame, sizeof(frame));

        *store = reinterpret_cast<HwThreadContext*>(dest);
    }

    void HwInitEarly()
    {
        const uint64_t dummyLocals = 
            reinterpret_cast<uint64_t>(KERNEL_CPULOCALS_BEGIN);
        HwSetMyLocals(dummyLocals, 0);

        InitUarts();
        CommonCpuSetup();
    }

    void HwInitFull(uintptr_t& virtBase)
    {
        const size_t cpuCount = MySystemDomain().smpControls.Size();
        const size_t lapicIdsPages = AlignUpPage(sizeof(uint32_t) * cpuCount) 
            >> PfnShift();

        auto page = AllocPage(false);
        NPK_ASSERT(page != nullptr);
        auto result = SetKernelMap(virtBase, LookupPagePaddr(page), VmFlag::Write);
        NPK_ASSERT(result == NpkStatus::Success);
        apicIds = { reinterpret_cast<uint32_t*>(virtBase), cpuCount };

        Log("Software ID to LAPIC IDs map allocated, at 0x%tx", LogLevel::Info,
            virtBase);
        virtBase += lapicIdsPages << PfnShift();

        const auto success = InitBspLapic(virtBase);
        NPK_ASSERT(success);
        InitRefTimers(virtBase);
        TryInitPvClocks(virtBase);
        LocalPvClockInit();
        InitTsc();
        InitLocalAlarm();
    }

    void HwLateInit()
    {}

    //NOTE: this function relies on rbp being used for the frame base
    //pointer, i.e. being compiled with `-fno-omit-frame-pointer`.
    size_t GetCallstack(sl::Span<uintptr_t> store, uintptr_t start, 
        size_t offset)
    {
        struct Frame
        {
            Frame* next;
            uintptr_t returnAddress;
        };

        Frame* current = reinterpret_cast<Frame*>(start);
        if (start == 0)
            current = static_cast<Frame*>(__builtin_frame_address(0));

        for (size_t i = 0; i < offset; i++)
        {
            if (current == nullptr)
                return 0;
            current = current->next;
        }

        for (size_t i = 0; store.Size(); i++)
        {
            if (current == nullptr)
                return i;

            store[i] = current->returnAddress;
            current = current->next;
        }

        return store.Size();
    }

    void HwDumpPanicInfo(size_t maxWidth, 
        size_t (*Print)(const char* format, ...))
    {
        (void)maxWidth;

        char brandBuffer[48]; //4 bytes per reg, 4 regs per bank, 3 banks
        size_t brandLen = GetBrandString(brandBuffer);

        if (brandLen != 0)
            Print("Brand: %.*s\r\n", (int)brandLen, brandBuffer);

        Print("LAPIC Id: 0x%" PRIu32 "\r\n", MyLapicId());
    }

    void HwSendIpi(CpuId who)
    {
        NPK_ASSERT(who < apicIds.Size());
            
        const auto target = apicIds[who];
        SendIpi(target, IpiType::Fixed, LapicIpiVector);
    }
}
