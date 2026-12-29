#include <private/Core.hpp>

namespace Npk
{
    constexpr HwExceptionFlags UserAccessJacket = HwExceptionFlag::BadPageFault;

    static bool IsInRange(const HwAddressRange& range, uintptr_t base,
        size_t length)
    {
        if (base < range.base || base > range.top)
            return false;

        return length <= range.top - base;
    }

    static NpkStatus CheckUserAccess(uintptr_t* masked, uintptr_t base,
        size_t length)
    {
        if (CurrentIpl() != Ipl::Passive)
            return NpkStatus::NotAvailable;

        const auto range = HwGetUserAddressRange();
        if (!IsInRange(range, base, length))
            return NpkStatus::BadVaddr;

        *masked = HwMaskUserAddress(base, range.top);

        return NpkStatus::Success;
    }

    static NpkStatus CheckUserWord(uintptr_t* masked, uintptr_t base,
        size_t width)
    {
        if (width == 0 || (width & (width - 1)) != 0 || width > 8)
            return NpkStatus::InvalidArg;
        if ((base & (width - 1)) != 0)
            return NpkStatus::InvalidArg;

        if constexpr (!SL_ATOMIC_ALWAYS_LOCK_FREE(8))
        {
            if (width == 8)
                return NpkStatus::Unsupported;
        }

        return CheckUserAccess(masked, base, width);
    }

    template<typename Op>
    static NpkStatus RunInWindow(Op op)
    {
        HwExceptionFlags flags = UserAccessJacket;

        const bool prev = SumacOff();
        const auto result = op(flags);
        SumacExchange(prev);

        if (!flags.Any())
            return result;
        if (result == NpkStatus::Shortage || result == NpkStatus::Retry)
            return result;

        return NpkStatus::BadVaddr;
    }

    static void* UserPointer(uintptr_t addr)
    {
        return reinterpret_cast<void*>(addr);
    }

    NpkStatus ReadUserMemory(void* dest, UserReadAddr source, size_t length)
    {
        uintptr_t addr = 0;
        auto result = CheckUserAccess(&addr, source.value, length);
        if (result != NpkStatus::Success)
            return result;
        if (length == 0)
            return NpkStatus::Success;
        if (dest == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
            return HwReadUserMemory(dest, UserReadAddr { addr }, length);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedMemCopy(flags, dest, UserPointer(addr),
                    length);
            });
        }
    }

    NpkStatus WriteUserMemory(UserWriteAddr dest, const void* source,
        size_t length)
    {
        uintptr_t addr = 0;
        auto result = CheckUserAccess(&addr, dest.value, length);
        if (result != NpkStatus::Success)
            return result;
        if (length == 0)
            return NpkStatus::Success;
        if (source == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
            return HwWriteUserMemory(UserWriteAddr { addr }, source, length);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedMemCopy(flags, UserPointer(addr), source,
                    length);
            });
        }
    }

    NpkStatus FillUserMemory(UserWriteAddr dest, uint8_t value, size_t length)
    {
        uintptr_t addr = 0;
        auto result = CheckUserAccess(&addr, dest.value, length);
        if (result != NpkStatus::Success)
            return result;
        if (length == 0)
            return NpkStatus::Success;

        if constexpr (HwHasUserAccessOverride)
            return HwFillUserMemory(UserWriteAddr { addr }, value, length);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedMemSet(flags, UserPointer(addr), value,
                    length);
            });
        }
    }

    NpkStatus LoadUserWord(void* out, UserReadAddr target, size_t width)
    {
        uintptr_t addr = 0;
        auto result = CheckUserWord(&addr, target.value, width);
        if (result != NpkStatus::Success)
            return result;
        if (out == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
            return HwLoadUserWord(out, UserReadAddr { addr }, width);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedAtomicLoad(flags, out, UserPointer(addr),
                    width);
            });
        }
    }

    NpkStatus StoreUserWord(UserWriteAddr target, const void* value,
        size_t width)
    {
        uintptr_t addr = 0;
        auto result = CheckUserWord(&addr, target.value, width);
        if (result != NpkStatus::Success)
            return result;
        if (value == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
            return HwStoreUserWord(UserWriteAddr { addr }, value, width);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedAtomicStore(flags, UserPointer(addr), value,
                    width);
            });
        }
    }

    NpkStatus ExchangeUserWord(UserRwAddr target, void* value, size_t width)
    {
        uintptr_t addr = 0;
        auto result = CheckUserWord(&addr, target.value, width);
        if (result != NpkStatus::Success)
            return result;
        if (value == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
            return HwExchangeUserWord(UserRwAddr { addr }, value, width);
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedAtomicExchange(flags, UserPointer(addr),
                    value, width);
            });
        }
    }

    NpkStatus CompareExchangeUserWord(UserRwAddr target, void* expected,
        const void* value, size_t width)
    {
        uintptr_t addr = 0;
        auto result = CheckUserWord(&addr, target.value, width);
        if (result != NpkStatus::Success)
            return result;
        if (expected == nullptr || value == nullptr)
            return NpkStatus::InvalidArg;

        if constexpr (HwHasUserAccessOverride)
        {
            const UserRwAddr masked { addr };
            return HwCompareExchangeUserWord(masked, expected, value, width);
        }
        else
        {
            return RunInWindow([=](HwExceptionFlags& flags)
            {
                return JacketedAtomicCompareExchange(flags,
                    UserPointer(addr), expected, value, width);
            });
        }
    }
}
