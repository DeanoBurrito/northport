#pragma once

#include <lib/Types.hpp>

namespace Npk
{
    enum class NpkStatus
    {
        Success,
        InternalError,
        Shortage,
        InvalidArg,
        BadObject,
        BadVaddr,
        InUse,
        ObjRefFailed,
        LockAcquireFailed,
        Unsupported,
        AlreadyMapped,
        NotAvailable,
        Busy,
        NotWritable,
        BadConfig,
        NotFound,
        Pending,
        Aborted,
        Timeout,
        Reset,
        TooLate,
        NotHandled,
        Retry,
        Corrupted,
        NotADirectory,
        TooManySymlinks,
        NameTooLong,
        Exists,
        IsADirectory,
        NotEmpty,
        CrossDevice,
        WrongType,
        PermissionDenied,
        HandleLimit,
        BadHandle,
        InsufficientRights,
        ValueMismatch,
        TooLarge,
        Continue,
    };

    const char* StatusStr(NpkStatus what);
}
