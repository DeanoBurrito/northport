#include <Status.hpp>

namespace Npk
{
    const char* StatusStr(NpkStatus what)
    {
        switch (what)
        {
        case NpkStatus::Success:
            return "success";
        case NpkStatus::InternalError:
            return "internal error";
        case NpkStatus::Shortage:
            return "shortage";
        case NpkStatus::InvalidArg:
            return "invalid argument";
        case NpkStatus::BadObject:
            return "bad object";
        case NpkStatus::BadVaddr:
            return "bad vaddr";
        case NpkStatus::InUse:
            return "in use";
        case NpkStatus::ObjRefFailed:
            return "object reference failed";
        case NpkStatus::LockAcquireFailed:
            return "lock acquire failed";
        case NpkStatus::Unsupported:
            return "unsupported";
        case NpkStatus::AlreadyMapped:
            return "already mapped";
        case NpkStatus::NotAvailable:
            return "not available";
        case NpkStatus::Busy:
            return "busy";
        case NpkStatus::NotWritable:
            return "not writable";
        case NpkStatus::BadConfig:
            return "bad config";
        case NpkStatus::NotFound:
            return "not found";
        case NpkStatus::Pending:
            return "pending";
        case NpkStatus::Aborted:
            return "aborted";
        case NpkStatus::Timeout:
            return "timeout";
        case NpkStatus::Reset:
            return "reset";
        case NpkStatus::TooLate:
            return "too late";
        case NpkStatus::Retry:
            return "retry";
        case NpkStatus::Corrupted:
            return "corrupted";
        case NpkStatus::NotHandled:
            return "not handled";
        case NpkStatus::NotADirectory:
            return "not a directory";
        case NpkStatus::TooManySymlinks:
            return "too many symlinks";
        case NpkStatus::NameTooLong:
            return "name too long";
        case NpkStatus::Exists:
            return "already exists";
        case NpkStatus::IsADirectory:
            return "is a directory";
        case NpkStatus::NotEmpty:
            return "directory not empty";
        case NpkStatus::CrossDevice:
            return "cross-device link";
        case NpkStatus::WrongType:
            return "wrong object type";
        case NpkStatus::PermissionDenied:
            return "permission denied";
        case NpkStatus::HandleLimit:
            return "handle limit reached";
        case NpkStatus::BadHandle:
            return "bad handle";
        case NpkStatus::InsufficientRights:
            return "insufficient handle rights";
        case NpkStatus::ValueMismatch:
            return "value mismatch";
        case NpkStatus::TooLarge:
            return "too large";
        case NpkStatus::Continue:
            return "continue";
        default:
            return "<>";
        }
    }
}
