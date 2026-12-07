#include <private/Vm.hpp>

namespace Npk::Private
{
    constexpr size_t StateBits = 3;
    constexpr size_t StateMask = (1 << StateBits) - 1;
    constexpr size_t GenerationStep = 1 << StateBits;
    constexpr uint32_t WhereSegmentMask = (1u << SwapHandleLocBits) - 1;
    constexpr size_t HandleTrieBudget = 512;

    struct SwapHandleTrieTraits
    {
        static bool Vacant(const SwapHandleSlot& slot)
        {
            const size_t state = slot.state.Load(sl::Relaxed);

            return (state & StateMask) == 0;
        }
    };

    using HandleTrie = Private::Trie<SwapHandleSlot, SwapHandleTrieTraits,
        HandleTrieBudget, TrieNodeTag>;
    static_assert(HandleTrie::LeafFanout > SwapHandleRunLimit);

    struct SwapHandleTable
    {
        Mutex lock;

        sl::Atomic<uintptr_t> root;
        size_t cursor;
    };

    static SwapHandleTable handleTable;

    static SwapHandleState StateOf(size_t word)
    {
        return static_cast<SwapHandleState>(word & StateMask);
    }

    static size_t WithState(size_t word, SwapHandleState state)
    {
        return (word & ~StateMask) | static_cast<size_t>(state);
    }

    //NOTE: must be in an rcu read section or holding the table lock
    static SwapHandleSlot& SlotOf(SwapHandle handle)
    {
        auto* slot = HandleTrie::Lookup(handleTable.root, handle);
        NPK_ASSERT(slot != nullptr);

        return *slot;
    }

    static void BumpGeneration(SwapHandleSlot& slot, bool set,
        SwapHandleState to)
    {
        size_t word = slot.state.Load(sl::Relaxed);

        while (true)
        {
            size_t desired = word + GenerationStep;
            if (set)
                desired = WithState(desired, to);

            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
                return;
        }
    }

    static void ClearWhere(SwapHandleSlot& slot)
    {
        slot.where.Store(0, sl::Relaxed);
        slot.index.Store(0, sl::Relaxed);
    }

    //NOTE: must hold the table lock.
    static bool FindRunInLeaf(SwapHandle& first, size_t base, size_t count)
    {
        size_t run = 0;
        auto* slot = HandleTrie::Lookup(handleTable.root, base, &run);

        size_t start = base;
        if (start == 0)
            start = 1;
        if (slot == nullptr)
        {
            first = static_cast<SwapHandle>(start);

            return true;
        }

        size_t found = 0;
        for (size_t i = start; i < base + HandleTrie::LeafFanout; i++)
        {
            //TODO: surely we can allocate smarter than this
            const auto& entry = slot[i - base];
            const size_t word = entry.state.Load(sl::Relaxed);

            if (StateOf(word) != SwapHandleState::Free)
            {
                found = 0;
                continue;
            }
            found++;

            if (found == count)
            {
                first = static_cast<SwapHandle>(i + 1 - count);

                return true;
            }
        }

        return false;
    }

    void InitSwapHandles()
    {
        RegisterExactPoolZone(TrieNodeTag, HandleTrie::NodeSize,
            ZoneSharing::Packed);

        const auto result = ResetMutex(&handleTable.lock, 1);
        NPK_ASSERT(result == NpkStatus::Success);

        handleTable.root.Store(0, sl::Relaxed);
        handleTable.cursor = 0;
    }

    NpkStatus AllocSwapHandles(SwapHandle& first, size_t count)
    {
        if (count == 0 || count > SwapHandleRunLimit)
            return NpkStatus::InvalidArg;

        constexpr size_t LeafMask = HandleTrie::LeafFanout - 1;
        constexpr size_t LeafCount =
            (SwapHandleLimit >> HandleTrie::LeafBits) + 1;

        Private::TrieSpares spares {};
        NpkStatus status = NpkStatus::NotAvailable;
        while (true)
        {
            auto result = AcquireMutex(&handleTable.lock, sl::NoTimeout,
                NPK_WAIT_LOCATION);
            if (result != NpkStatus::Success)
            {
                status = NpkStatus::LockAcquireFailed;
                break;
            }

            SwapHandle found = NoSwapHandle;
            bool have = false;
            size_t base = handleTable.cursor & ~LeafMask;

            for (size_t scanned = 0; scanned < LeafCount; scanned++)
            {
                have = FindRunInLeaf(found, base, count);

                if (have && found + count - 1 > SwapHandleLimit)
                    have = false;
                if (have)
                    break;

                base += HandleTrie::LeafFanout;
                if (base > SwapHandleLimit)
                    base = 0;
            }

            if (!have)
            {
                ReleaseMutex(&handleTable.lock);
                status = NpkStatus::NotAvailable;
                break;
            }

            const size_t needed = HandleTrie::NodesNeeded(handleTable.root,
                found);
            if (needed > spares.count)
            {
                ReleaseMutex(&handleTable.lock);
                status = HandleTrie::FillSpares(spares, needed);
                if (status != NpkStatus::Success)
                    break;

                continue;
            }

            auto* slot = HandleTrie::Ensure(handleTable.root, found, spares);
            NPK_ASSERT(slot != nullptr);

            for (size_t i = 0; i < count; i++)
            {
                NPK_ASSERT(StateOf(slot[i].state.Load(sl::Relaxed))
                    == SwapHandleState::Free);
                BumpGeneration(slot[i], true, SwapHandleState::Writing);
                ClearWhere(slot[i]);
            }

            handleTable.cursor = found + count;
            first = found;
            ReleaseMutex(&handleTable.lock);

            status = NpkStatus::Success;
            break;
        }

        HandleTrie::DrainSpares(spares);

        return status;
    }

    void FreeSwapHandle(SwapHandle handle)
    {
        NPK_ASSERT(handle != NoSwapHandle);

        auto result = AcquireMutex(&handleTable.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(result == NpkStatus::Success);

        auto& slot = SlotOf(handle);
        const size_t word = slot.state.Load(sl::Relaxed);
        NPK_ASSERT(StateOf(word) != SwapHandleState::Free);

        ClearWhere(slot);
        BumpGeneration(slot, true, SwapHandleState::Free);

        HandleTrie::Prune(handleTable.root, handle);

        ReleaseMutex(&handleTable.lock);
    }

    bool TransitionSwapHandle(SwapHandle handle, SwapHandleState from,
        SwapHandleState to)
    {
        NPK_ASSERT(from != SwapHandleState::Free);
        NPK_ASSERT(to != SwapHandleState::Free);

        const auto prevIpl = EnsureIpl(Ipl::Dpc);
        const auto token = RcuReadLock();

        auto& slot = SlotOf(handle);
        size_t word = slot.state.Load(sl::Relaxed);

        bool moved = false;
        while (StateOf(word) == from)
        {
            const size_t desired = WithState(word, to);

            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
            {
                moved = true;
                break;
            }
        }

        RcuReadUnlock(token);
        RestoreIpl(prevIpl);

        return moved;
    }

    SwapHandleState SnapshotHandleState(size_t* generation, SwapHandle handle)
    {
        const auto prevIpl = EnsureIpl(Ipl::Dpc);
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        size_t word = 0;
        if (slot != nullptr)
            word = slot->state.Load(sl::Acquire);

        RcuReadUnlock(token);
        RestoreIpl(prevIpl);

        if (generation != nullptr)
            *generation = word >> StateBits;

        return StateOf(word);
    }

    bool TryGetSwapLocationHint(uint32_t& store, SwapHandle handle)
    {
        const auto prevIpl = EnsureIpl(Ipl::Dpc);
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t where = 0;
        if (slot != nullptr)
            where = slot->where.Load(sl::Relaxed);

        RcuReadUnlock(token);
        RestoreIpl(prevIpl);

        if (where == 0)
            return false;
        store = (where >> SwapHandleLocBits) - 1;

        return true;
    }

    bool TryGetSwapLocation(SwapLocation& out, size_t& generation,
        SwapHandle handle, uint32_t store)
    {
        const auto prevIpl = EnsureIpl(Ipl::Dpc);
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t where = 0;
        if (slot != nullptr)
        {
            where = slot->where.Load(sl::Relaxed);

            out.segment = where & WhereSegmentMask;
            out.index = slot->index.Load(sl::Relaxed);
            generation = slot->state.Load(sl::Acquire) >> StateBits;
        }
        out.store = (where >> SwapHandleLocBits) - 1;

        RcuReadUnlock(token);
        RestoreIpl(prevIpl);

        return where != 0 && out.store == store;
    }

    void BindSwapLocation(SwapHandle handle, const SwapLocation& where)
    {
        NPK_ASSERT(where.store < SwapLocationStoreLimit);
        NPK_ASSERT(where.segment < SwapLocationSegmentLimit);
        NPK_ASSERT(where.index < SwapLocationIndexLimit);

        const auto prevIpl = EnsureIpl(Ipl::Dpc);
        const auto token = RcuReadLock();

        auto& slot = SlotOf(handle);
        const uint32_t packed = ((where.store + 1) << SwapHandleLocBits)
            | where.segment;

        slot.where.Store(packed, sl::Relaxed);
        slot.index.Store(where.index, sl::Relaxed);
        BumpGeneration(slot, false, SwapHandleState::Free);

        RcuReadUnlock(token);
        RestoreIpl(prevIpl);
    }
}
