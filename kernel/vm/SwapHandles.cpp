#include <private/Vm.hpp>

namespace Npk::Private
{
    constexpr size_t StateBits = 3;
    constexpr size_t StoreShift = StateBits;
    constexpr size_t GenerationShift = StoreShift + SwapStoreBits;
    constexpr size_t GenerationBits = 32 - GenerationShift;
    constexpr uint32_t StateMask = (uint32_t(1) << StateBits) - 1;
    constexpr uint32_t StoreFieldMask = (uint32_t(1) << SwapStoreBits) - 1;
    constexpr uint32_t StoreMask = StoreFieldMask << StoreShift;
    constexpr uint32_t GenerationStep = uint32_t(1) << GenerationShift;

    constexpr size_t HandleTrieBudget = 256;
    constexpr size_t SummaryFanout = HandleTrieBudget / sizeof(void*);
    constexpr HeapTag HandleTrieTag = NPK_MAKE_HEAP_TAG("SwpH");

    constexpr size_t RunClassCount = 3;
    constexpr size_t RunClasses[RunClassCount] = { 1, 8, SwapHandleRunLimit };

    static_assert(GenerationBits == 23);
    static_assert(SwapStoreLimit == StoreFieldMask);
    static_assert(sizeof(SwapLocation::offset) * 8 <= SwapOffsetBits);
    static_assert(SwapOffsetBits <= sizeof(SwapHandleSlot::offset) * 8);
    static_assert(static_cast<uint32_t>(SwapHandleState::Discarded)
        <= StateMask);
    static_assert(RunClasses[RunClassCount - 1] == SwapHandleRunLimit);

    using SummaryWord = uint64_t;

    constexpr size_t SummaryWordBits = sizeof(SummaryWord) * 8;
    static_assert(SummaryFanout <= SummaryWordBits);

    constexpr SummaryWord FullSummary = ~SummaryWord(0)
        >> (SummaryWordBits - SummaryFanout);

    //stored in trie interior node's extra data space. Each summary word has
    //a bit per child node that is set if the child contains a run of the size
    //class the summary word is for. The `complete` field tracks full leaves.
    struct HandleSummary
    {
        SummaryWord runs[RunClassCount];
        SummaryWord complete;
    };

    struct SwapHandleTrieTraits
    {
        static bool Vacant(const SwapHandleSlot& slot)
        {
            const uint32_t word = slot.state.Load(sl::Relaxed);

            return (word & StateMask) == 0;
        }
    };

    using HandleTrie = Private::Trie<SwapHandleSlot, SwapHandleTrieTraits,
        HandleTrieBudget, HandleTrieTag, HandleSummary>;
    using HandleLeaf = HandleTrie::LeafNode;
    using HandleInterior = HandleTrie::InteriorNode;
    static_assert(HandleTrie::LeafFanout > SwapHandleRunLimit);
    static_assert(HandleTrie::InteriorFanout == SummaryFanout);

    struct HandleChildState
    {
        bool runs[RunClassCount];
        bool complete;
    };

    struct SwapHandleTable
    {
        Mutex lock;

        sl::Atomic<uintptr_t> root;
    };

    static SwapHandleTable handleTable;

    static SwapHandleState HandleStateOf(uint32_t word)
    {
        return static_cast<SwapHandleState>(word & StateMask);
    }

    static uint32_t WithHandleState(uint32_t word, SwapHandleState state)
    {
        return (word & ~StateMask) | static_cast<uint32_t>(state);
    }

    static uint32_t WithStoreField(uint32_t word, uint32_t store)
    {
        const uint32_t field = (store + 1) << StoreShift;

        return (word & ~StoreMask) | field;
    }

    static bool GetHandleStore(uint32_t& store, uint32_t word)
    {
        const uint32_t field = (word & StoreMask) >> StoreShift;
        if (field == 0)
            return false;

        store = field - 1;

        return true;
    }

    static size_t GetHandleGeneration(uint32_t word)
    {
        return static_cast<size_t>(word >> GenerationShift);
    }

    //NOTE: must be in an rcu read section or holding the table lock
    static SwapHandleSlot& GetSlot(SwapHandle handle)
    {
        auto* slot = HandleTrie::Lookup(handleTable.root, handle);
        NPK_ASSERT(slot != nullptr);

        return *slot;
    }

    static void ResetHandle(SwapHandleSlot& slot, SwapHandleState to)
    {
        uint32_t word = slot.state.Load(sl::Relaxed);

        while (true)
        {
            const uint32_t bumped = (word + GenerationStep) & ~StoreMask;
            const uint32_t desired = WithHandleState(bumped, to);

            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
                break;
        }

        slot.offset.Store(0, sl::Relaxed);
    }

    static size_t SpanAt(size_t level)
    {
        return static_cast<size_t>(1) << HandleTrie::BitsAt(level);
    }

    static size_t RunClassFor(size_t count)
    {
        size_t cls = 0;
        while (RunClasses[cls] < count)
            cls++;

        return cls;
    }

    static void SetSummaryBit(SummaryWord& word, size_t bit, bool set)
    {
        const SummaryWord mask = SummaryWord(1) << bit;

        if (set)
            word |= mask;
        else
            word &= ~mask;
    }

    //NOTE: must hold the table lock
    static bool IsHandleFreeAt(const HandleLeaf* leaf, size_t base, size_t i)
    {
        if (base + i == NoSwapHandle)
            return false;

        const uint32_t word = leaf->slots[i].state.Load(sl::Relaxed);

        return HandleStateOf(word) == SwapHandleState::Free;
    }

    //NOTE: must hold the table lock.
    static size_t GetLongestFreeRun(const HandleLeaf* leaf, size_t base)
    {
        size_t longest = 0;
        size_t run = 0;

        for (size_t i = 0; i < HandleTrie::LeafFanout; i++)
        {
            if (!IsHandleFreeAt(leaf, base, i))
            {
                run = 0;
                continue;
            }

            run++;
            if (run > longest)
                longest = run;
        }

        return longest;
    }

    //NOTE: must hold the table lock.
    static bool FindRunInLeaf(SwapHandle& first, const HandleLeaf* leaf,
        size_t base, size_t count)
    {
        size_t run = 0;

        for (size_t i = 0; i < HandleTrie::LeafFanout; i++)
        {
            if (!IsHandleFreeAt(leaf, base, i))
            {
                run = 0;
                continue;
            }

            run++;
            if (run == count)
            {
                first = static_cast<SwapHandle>(base + i + 1 - count);

                return true;
            }
        }

        return false;
    }

    //NOTE: must hold the table lock
    static HandleChildState GetChildState(void* node, size_t level, size_t base)
    {
        HandleChildState state {};
        if (node == nullptr)
            return state;

        if (level == 1)
        {
            const auto* leaf = static_cast<HandleLeaf*>(node);
            const size_t longest = GetLongestFreeRun(leaf, base);

            for (size_t i = 0; i < RunClassCount; i++)
                state.runs[i] = longest >= RunClasses[i];
            state.complete = true;

            return state;
        }

        const auto* interior = static_cast<HandleInterior*>(node);
        for (size_t i = 0; i < RunClassCount; i++)
            state.runs[i] = interior->extra.runs[i] != 0;

        state.complete = interior->extra.complete == FullSummary;

        return state;
    }

    //NOTE: must hold the table lock
    static void RefreshSummary(size_t index)
    {
        const uintptr_t word = handleTable.root.Load(sl::Relaxed);
        const size_t height = HandleTrie::HeightOf(word);
        if (height < 2)
            return;

        HandleInterior* path[HandleTrie::MaxHeight] {};
        void* node = HandleTrie::NodeOf(word);
        size_t level = height;

        while (level > 1)
        {
            auto* interior = static_cast<HandleInterior*>(node);
            path[level - 1] = interior;

            const size_t child = HandleTrie::ChildIndex(index, level);
            node = interior->children[child].Load(sl::Relaxed);
            if (node == nullptr)
                break;

            level--;
        }

        size_t lowest = level;
        if (lowest < 2)
            lowest = 2;

        for (size_t at = lowest; at <= height; at++)
        {
            auto* interior = path[at - 1];
            const size_t child = HandleTrie::ChildIndex(index, at);

            void* below = interior->children[child].Load(sl::Relaxed);
            const size_t base = index & ~(SpanAt(at - 1) - 1);
            const auto state = GetChildState(below, at - 1, base);

            auto& summary = interior->extra;
            for (size_t i = 0; i < RunClassCount; i++)
                SetSummaryBit(summary.runs[i], child, state.runs[i]);
            SetSummaryBit(summary.complete, child, state.complete);
        }
    }

    //NOTE: must hold the table lock
    static bool FindInUsed(SwapHandle& first, void* node, size_t level,
        size_t base, size_t count, size_t cls)
    {
        if (level == 1)
        {
            const auto* leaf = static_cast<HandleLeaf*>(node);

            return FindRunInLeaf(first, leaf, base, count);
        }

        auto* interior = static_cast<HandleInterior*>(node);
        const size_t span = SpanAt(level - 1);
        SummaryWord mask = interior->extra.runs[cls];

        while (mask != 0)
        {
            const size_t child = SL_TRAILING_ZEROS_64(mask);
            mask &= mask - 1;

            void* below = interior->children[child].Load(sl::Relaxed);
            if (below == nullptr)
                continue;

            const size_t childBase = base + child * span;
            if (FindInUsed(first, below, level - 1, childBase, count, cls))
                return true;
        }

        return false;
    }

    //NOTE: must hold the table lock
    static bool FindFreeLeaf(size_t& index, void* node, size_t level,
        size_t base)
    {
        auto* interior = static_cast<HandleInterior*>(node);
        const size_t span = SpanAt(level - 1);
        SummaryWord mask = ~interior->extra.complete & FullSummary;

        while (mask != 0)
        {
            const size_t child = SL_TRAILING_ZEROS_64(mask);
            mask &= mask - 1;

            const size_t childBase = base + child * span;
            void* below = interior->children[child].Load(sl::Relaxed);
            if (below == nullptr)
            {
                index = childBase;

                return true;
            }

            if (level - 1 < 2)
                continue;
            if (FindFreeLeaf(index, below, level - 1, childBase))
                return true;
        }

        return false;
    }

    //NOTE: must hold the table lock
    static bool AllocRunForHandles(SwapHandle& first, size_t count)
    {
        const uintptr_t word = handleTable.root.Load(sl::Relaxed);
        const size_t height = HandleTrie::HeightOf(word);
        void* top = HandleTrie::NodeOf(word);

        if (height != 0)
        {
            const size_t cls = RunClassFor(count);
            if (FindInUsed(first, top, height, 0, count, cls))
                return true;
        }

        size_t index = 0;
        if (height == 1)
            index = SpanAt(1);
        else if (height > 1 && !FindFreeLeaf(index, top, height, 0))
        {
            if (HandleTrie::BitsAt(height) >= TrieIndexBits)
                return false;
            index = SpanAt(height);
        }

        if (index == NoSwapHandle)
            index = NoSwapHandle + 1;
        if (index + count - 1 > SwapHandleLimit)
            return false;

        first = static_cast<SwapHandle>(index);

        return true;
    }

    void InitSwapHandles()
    {
        RegisterExactPoolZone(HandleTrieTag, HandleTrie::NodeSize,
            ZoneSharing::Packed);

        const auto result = ResetMutex(&handleTable.lock, 1);
        NPK_ASSERT(result == NpkStatus::Success);

        handleTable.root.Store(0, sl::Relaxed);
    }

    NpkStatus AllocSwapHandles(SwapHandle& first, size_t count)
    {
        if (count == 0 || count > SwapHandleRunLimit)
            return NpkStatus::InvalidArg;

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
            if (!AllocRunForHandles(found, count))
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

            const uintptr_t before = handleTable.root.Load(sl::Relaxed);
            auto* slot = HandleTrie::Ensure(handleTable.root, found, spares);
            NPK_ASSERT(slot != nullptr);

            for (size_t i = 0; i < count; i++)
            {
                const uint32_t word = slot[i].state.Load(sl::Relaxed);
                NPK_ASSERT(HandleStateOf(word) == SwapHandleState::Free);

                ResetHandle(slot[i], SwapHandleState::Writing);
            }

            const uintptr_t after = handleTable.root.Load(sl::Relaxed);
            RefreshSummary(found);
            if (HandleTrie::HeightOf(after) != HandleTrie::HeightOf(before))
                RefreshSummary(0);

            first = found;
            ReleaseMutex(&handleTable.lock);

            status = NpkStatus::Success;
            break;
        }

        HandleTrie::DrainSpares(spares);

        return status;
    }

    NpkStatus FreeSwapHandle(SwapHandle handle)
    {
        NPK_ASSERT(handle != NoSwapHandle);

        auto result = AcquireMutex(&handleTable.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (result != NpkStatus::Success)
            return result;

        auto& slot = GetSlot(handle);
        const uint32_t word = slot.state.Load(sl::Relaxed);
        NPK_ASSERT(HandleStateOf(word) != SwapHandleState::Free);

        ResetHandle(slot, SwapHandleState::Free);

        HandleTrie::Prune(handleTable.root, handle);
        RefreshSummary(handle);

        ReleaseMutex(&handleTable.lock);

        return NpkStatus::Success;
    }

    bool TransitionSwapHandle(SwapHandle handle, SwapHandleState from,
        SwapHandleState to)
    {
        NPK_ASSERT(from != SwapHandleState::Free);
        NPK_ASSERT(to != SwapHandleState::Free);

        const auto token = RcuReadLock();

        auto& slot = GetSlot(handle);
        uint32_t word = slot.state.Load(sl::Relaxed);

        bool moved = false;
        while (HandleStateOf(word) == from)
        {
            const uint32_t desired = WithHandleState(word, to);

            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
            {
                moved = true;
                break;
            }
        }

        RcuReadUnlock(token);

        return moved;
    }

    SwapHandleState SnapshotHandleState(size_t* generation, SwapHandle handle)
    {
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t word = 0;
        if (slot != nullptr)
            word = slot->state.Load(sl::Acquire);

        RcuReadUnlock(token);

        if (generation != nullptr)
            *generation = GetHandleGeneration(word);

        return HandleStateOf(word);
    }

    bool TryGetSwapLocationHint(uint32_t& store, SwapHandle handle)
    {
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t word = 0;
        if (slot != nullptr)
            word = slot->state.Load(sl::Relaxed);

        RcuReadUnlock(token);

        return GetHandleStore(store, word);
    }

    bool TryGetSwapLocation(SwapLocation& out, size_t& generation,
        SwapHandle handle, uint32_t store)
    {
        const auto token = RcuReadLock();

        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t word = 0;
        uint32_t offset = 0;
        if (slot != nullptr)
        {
            word = slot->state.Load(sl::Acquire);
            offset = slot->offset.Load(sl::Relaxed);
        }

        RcuReadUnlock(token);

        out = {};
        generation = GetHandleGeneration(word);
        if (!GetHandleStore(out.store, word))
            return false;

        out.offset = offset;

        return out.store == store;
    }

    void BindSwapLocation(SwapHandle handle, const SwapLocation& where)
    {
        NPK_ASSERT(where.store < SwapStoreLimit);

        const auto token = RcuReadLock();

        auto& slot = GetSlot(handle);
        slot.offset.Store(where.offset, sl::Relaxed);

        uint32_t word = slot.state.Load(sl::Relaxed);
        while (true)
        {
            const uint32_t bumped = word + GenerationStep;
            const uint32_t desired = WithStoreField(bumped, where.store);

            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
                break;
        }

        RcuReadUnlock(token);
    }

    SwapRelocateVerdict ScanHandleForRelocation(SwapHandle handle)
    {
        const auto token = RcuReadLock();

        auto& slot = GetSlot(handle);
        auto verdict = SwapRelocateVerdict::Skip;
        uint32_t word = slot.state.Load(sl::Relaxed);

        while (true)
        {
            const auto state = HandleStateOf(word);
            if (state == SwapHandleState::Writing)
                break;
            if (state == SwapHandleState::Backed)
            {
                verdict = SwapRelocateVerdict::Move;
                break;
            }

            NPK_ASSERT(state == SwapHandleState::Resident);

            const uint32_t bumped = (word + GenerationStep) & ~StoreMask;
            const uint32_t desired = WithHandleState(bumped,
                SwapHandleState::Discarded);
            if (slot.state.CompareExchange(word, desired, sl::AcqRel))
            {
                slot.offset.Store(0, sl::Relaxed);
                verdict = SwapRelocateVerdict::Discarded;
                break;
            }
        }

        RcuReadUnlock(token);

        return verdict;
    }

    bool PublishRelocatedHandle(SwapHandle handle, const SwapLocation& from,
        const SwapLocation& to)
    {
        NPK_ASSERT(to.store < SwapStoreLimit);

        const auto token = RcuReadLock();
        auto* slot = HandleTrie::Lookup(handleTable.root, handle);

        uint32_t word = 0;
        uint32_t offset = 0;
        if (slot != nullptr)
        {
            word = slot->state.Load(sl::Acquire);
            offset = slot->offset.Load(sl::Relaxed);
        }

        bool published = false;
        uint32_t store = 0;
        const bool located = slot != nullptr && GetHandleStore(store, word);
        if (located && store == from.store && offset == from.offset)
        {
            slot->offset.Store(to.offset, sl::Relaxed);

            while (true)
            {
                const uint32_t bumped = word + GenerationStep;
                const uint32_t desired = WithStoreField(bumped, to.store);

                if (slot->state.CompareExchange(word, desired, sl::AcqRel))
                    break;
            }
            published = true;
        }

        RcuReadUnlock(token);

        return published;
    }
}
