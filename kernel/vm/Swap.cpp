#include <private/Vm.hpp>
#include <Io.hpp>
#include <lib/Bitmap.hpp>
#include <lib/Maths.hpp>
#include <lib/Memory.hpp>
#include <lib/Units.hpp>

/* Lock ordering: store lock -> handle table lock. Neither acquired inside an
 * rcu read section.
 */
namespace Npk::Private
{
    constexpr auto SwapTag = NPK_MAKE_HEAP_TAG("Swap");

    namespace Bits
    {
        /* Controls for how a SwapSlot is partitioned, a slot is the expanded
         * form of a SwapHandle and is a uint64_t.
         * - bits 23:0 is the index of the page within the segment.
         * - bits 47:24 is the segment index.
         * - bits 55:48 is the epoch of the segment
         * - bits 61:56 is the index of the SwapStore.
         * - bit 63 is a valid bit.
         */

        constexpr size_t IndexBits = SwapIndexBits;
        constexpr size_t SegmentBits = SwapSegmentBits;
        constexpr size_t EpochBits = 8;
        constexpr size_t StoreBits = SwapStoreBits;

        constexpr size_t IndexShift = 0;
        constexpr size_t SegmentShift = IndexShift + IndexBits;
        constexpr size_t EpochShift = SegmentShift + SegmentBits;
        constexpr size_t StoreShift = EpochShift + EpochBits;
        constexpr size_t ValidShift = 63;
        constexpr SwapSlot IndexMask = (SwapSlot(1) << IndexBits) - 1;
        constexpr SwapSlot SegmentMask = (SwapSlot(1) << SegmentBits) - 1;
        constexpr SwapSlot EpochMask = (SwapSlot(1) << EpochBits) - 1;
        constexpr SwapSlot StoreMask = (SwapSlot(1) << StoreBits) - 1;
        constexpr SwapSlot Valid = SwapSlot(1) << ValidShift;

        static_assert(StoreShift + StoreBits <= ValidShift,
            "The slot fields overlap the valid bit.");
        static_assert(IndexBits < 32 && SegmentBits < 32 && EpochBits < 32,
            "Every slot field must decode into a 32-bit size_t.");
    }

    constexpr size_t MaxSwapReserveSlots = sizeof(size_t) * 8;
    constexpr size_t MaxSwapSegments = size_t(1) << Bits::SegmentBits;
    constexpr size_t MaxSwapSegmentPages = size_t(1) << Bits::IndexBits;
    constexpr size_t NoSwapReserveSlot = ~size_t(0);
    constexpr size_t NoSwapSegment = ~size_t(0);
    constexpr uint32_t NoFreeSegment = ~uint32_t(0);
    static_assert(MaxSwapSegments <= NoFreeSegment);

    enum class SwapBand : uint8_t
    {
        Hot,
        Warm,
        Cold,

        Count
    };

    struct ExpandedSlot
    {
        size_t store;
        size_t epoch;
        size_t segment;
        size_t index;
        bool valid;
    };

    struct SwapSegment
    {
        uintptr_t* allocBitmap;
        SwapHandle* handles;

        union
        {
            size_t cursor; //if `present`
            uint32_t nextFree; //if `!present`
        };
        size_t liveCount;
        size_t epoch; //bumped at open, brands slots to that open.

        size_t closedAt; //owning store's `closeEpoch` when segment closed.
        SwapBand band;
        bool open;
        bool present;
        bool relocating;
        bool relocateStuck;
    };

    struct SwapReserve
    {
        size_t slots;
        size_t packetSize;
        void* packets;
        uint8_t* metadata;

        sl::Atomic<size_t> freeMask;
        uintptr_t* spareBitmap;
        SwapHandle* spareHandles;
    };
    static_assert(MaxSwapReserveSlots <= sizeof(size_t) * 8);

    struct SwapStore
    {
        IoInterface* io;

        Mutex lock;
        sl::StringSpan name;
        size_t priority;
        size_t index;
        size_t segmentPages;
        size_t segmentCount;

        SwapSegment* segments;
        size_t openSegments[static_cast<size_t>(SwapBand::Count)];

        size_t liveSegments;
        size_t livePages;
        uint32_t freeHead;
        uint32_t freeTail;
        uint32_t nextFresh; //segments from here on have never been opened.

        size_t reservedSegments; //reserved segments for a relocation pass.
        size_t relocateLowCount;
        size_t relocateHighCount;
        size_t closeEpoch;

        SwapReserve reserve;
        bool relocateScarce;
    };

    struct RelocationRun
    {
        size_t count;

        SwapSlot slots[MaxSwapClusterPages];
        PageInfo* carrierPages[MaxSwapClusterPages];
        SwapHandle handles[MaxSwapClusterPages];
    };

    struct SwapConfig
    {
        size_t reserveSlots;
        size_t relocateReserve;
        size_t relocateLowPercent;
        size_t relocateHighPercent;
        size_t relocateThreshold;
        size_t relocateMinSegments;
        bool enabled;
    };

    static SwapStore* swapStores[SwapStoreLimit];
    static sl::Atomic<size_t> swapStoreCount;
    static sl::SpinLock swapRegistryLock;
    static SwapConfig swapConfig;

    static SwapSlot MakeSwapSlot(size_t store, size_t epoch, size_t segment,
        size_t index)
    {
        const SwapSlot storeField = static_cast<SwapSlot>(store)
            & Bits::StoreMask;
        const SwapSlot epochField = static_cast<SwapSlot>(epoch)
            & Bits::EpochMask;
        const SwapSlot segmentField = static_cast<SwapSlot>(segment)
            & Bits::SegmentMask;
        const SwapSlot indexField = static_cast<SwapSlot>(index)
            & Bits::IndexMask;

        return Bits::Valid
            | (storeField << Bits::StoreShift)
            | (epochField << Bits::EpochShift)
            | (segmentField << Bits::SegmentShift)
            | (indexField << Bits::IndexShift);
    }

    static ExpandedSlot ExpandSlot(SwapSlot slot)
    {
        ExpandedSlot fields {};

        fields.store = static_cast<size_t>((slot >> Bits::StoreShift)
            & Bits::StoreMask);
        fields.epoch = static_cast<size_t>((slot >> Bits::EpochShift)
            & Bits::EpochMask);
        fields.segment = static_cast<size_t>(
            (slot >> Bits::SegmentShift) & Bits::SegmentMask);
        fields.index = static_cast<size_t>((slot >> Bits::IndexShift)
            & Bits::IndexMask);
        fields.valid = (slot & Bits::Valid) != 0;

        return fields;
    }

    static SwapBand GetSwapBand(SwapWeight weight)
    {
        if (weight < SwapWeightNormal)
            return SwapBand::Hot;
        if (weight < SwapWeightLater)
            return SwapBand::Warm;

        return SwapBand::Cold;
    }

    static size_t SegmentBitmapBytes(const SwapStore& store)
    {
        return sl::BitmapWordCount(store.segmentPages) * sizeof(uintptr_t);
    }

    static SwapStore* StoreOfSlot(SwapSlot slot)
    {
        const auto fields = ExpandSlot(slot);
        if (!fields.valid)
            return nullptr;
        if (fields.store >= swapStoreCount.Load(sl::Acquire))
            return nullptr;

        return swapStores[fields.store];
    }

    static SwapSlot SlotAt(const SwapStore& store, size_t which, size_t index)
    {
        const auto& seg = store.segments[which];

        return MakeSwapSlot(store.index, seg.epoch, which, index);
    }

    //NOTE: assumes `store.lock` is held.
    static bool SlotIsLive(const SwapStore& store, SwapSlot slot)
    {
        const auto fields = ExpandSlot(slot);

        if (fields.segment >= store.segmentCount)
            return false;
        if (fields.index >= store.segmentPages)
            return false;

        const auto& seg = store.segments[fields.segment];
        if (!seg.present)
            return false;
        if ((seg.epoch & Bits::EpochMask) != fields.epoch)
            return false;

        return sl::BitmapTest(seg.allocBitmap, fields.index);
    }

    static size_t StoreOffsetOf(const SwapStore& store, SwapSlot slot)
    {
        const auto fields = ExpandSlot(slot);

        return (fields.segment * store.segmentPages) + fields.index;
    }

    static SwapLocation GetLocation(const SwapStore& store, size_t segment,
        size_t index)
    {
        const size_t offset = (segment * store.segmentPages) + index;

        SwapLocation where {};
        where.store = static_cast<uint32_t>(store.index);
        where.offset = static_cast<uint32_t>(offset);

        return where;
    }

    static size_t LocationSegment(const SwapStore& store,
        const SwapLocation& where)
    {
        return where.offset / store.segmentPages;
    }

    static size_t LocationIndex(const SwapStore& store,
        const SwapLocation& where)
    {
        return where.offset % store.segmentPages;
    }

    static SwapSlot GetSlotForLocation(const SwapStore& store,
        const SwapLocation& where)
    {
        const size_t which = LocationSegment(store, where);
        const size_t index = LocationIndex(store, where);

        return SlotAt(store, which, index);
    }

    static size_t ClaimReserveSlot(SwapReserve& reserve)
    {
        size_t mask = reserve.freeMask.Load(sl::Acquire);

        while (mask != 0)
        {
            const size_t slot = SL_TRAILING_ZEROS(mask);
            const size_t without = mask & ~(size_t(1) << slot);

            if (reserve.freeMask.CompareExchange(mask, without, sl::AcqRel))
                return slot;

            //retry with the `mask` someone else left.
        }

        return NoSwapReserveSlot;
    }

    static void ReleaseReserveSlot(SwapReserve& reserve, size_t slot)
    {
        if (slot == NoSwapReserveSlot)
            return;

        NPK_ASSERT(slot < reserve.slots);
        reserve.freeMask.Or(size_t(1) << slot, sl::AcqRel);
    }

    static void* GetReservePacket(SwapReserve& reserve, size_t slot)
    {
        auto* base = static_cast<uint8_t*>(reserve.packets);

        return base + (slot * reserve.packetSize);
    }

    static void* GetReserveMetadata(SwapReserve& reserve, size_t slot)
    {
        if (reserve.metadata == nullptr)
            return nullptr;

        const size_t stride = HwPageMetadataSize() * MaxSwapClusterPages;

        return reserve.metadata + (slot * stride);
    }

    static size_t ReserveMetadataBytes(const SwapReserve& reserve)
    {
        return reserve.slots * MaxSwapClusterPages * HwPageMetadataSize();
    }

    static void FreeReserve(SwapStore& store)
    {
        auto& res = store.reserve;

        if (res.packets != nullptr)
            PoolFreeWired(res.packets, res.slots * res.packetSize, SwapTag);

        if (res.metadata != nullptr)
            PoolFreeWired(res.metadata, ReserveMetadataBytes(res), SwapTag);

        if (res.spareBitmap != nullptr)
            PoolFreeWired(res.spareBitmap, SegmentBitmapBytes(store), SwapTag);

        if (res.spareHandles != nullptr)
        {
            PoolFreeWired(res.spareHandles,
                store.segmentPages * sizeof(SwapHandle), SwapTag);
        }

        res.packets = nullptr;
        res.metadata = nullptr;
        res.spareBitmap = nullptr;
        res.spareHandles = nullptr;
    }

    static NpkStatus AllocReserve(SwapStore& store)
    {
        auto& res = store.reserve;

        res.slots = swapConfig.reserveSlots;
        res.packetSize = sl::AlignUp(IopStorageSize(store.io),
            alignof(IopParams));
        if (res.packetSize == 0)
            return NpkStatus::InvalidArg;

        res.packets = PoolAllocWired(res.slots * res.packetSize, SwapTag);
        if (res.packets == nullptr)
            return NpkStatus::Shortage;

        const size_t metadataBytes = ReserveMetadataBytes(res);
        if (metadataBytes != 0)
        {
            res.metadata = static_cast<uint8_t*>(
                PoolAllocWired(metadataBytes, SwapTag));
            if (res.metadata == nullptr)
            {
                FreeReserve(store);

                return NpkStatus::Shortage;
            }
        }

        res.spareBitmap = static_cast<uintptr_t*>(PoolAllocWired(
            SegmentBitmapBytes(store), SwapTag));
        res.spareHandles = static_cast<SwapHandle*>(PoolAllocWired(
            store.segmentPages * sizeof(SwapHandle), SwapTag));

        if (res.spareBitmap == nullptr || res.spareHandles == nullptr)
        {
            FreeReserve(store);

            return NpkStatus::Shortage;
        }

        size_t freeMask = ~size_t(0);
        if (res.slots < MaxSwapReserveSlots)
            freeMask = (size_t(1) << res.slots) - 1;
        res.freeMask.Store(freeMask, sl::Release);

        return NpkStatus::Success;
    }

    //NOTE: assumes `store.lock` is held.
    static bool TakeSpareSegment(SwapStore& store, SwapSegment& seg)
    {
        auto& reserve = store.reserve;

        if (reserve.spareBitmap == nullptr || reserve.spareHandles == nullptr)
            return false;

        seg.allocBitmap = reserve.spareBitmap;
        seg.handles = reserve.spareHandles;

        reserve.spareBitmap = nullptr;
        reserve.spareHandles = nullptr;

        return true;
    }

    //NOTE: assumes `store.lock` is held.
    static bool ReturnSpareSegment(SwapStore& store, SwapSegment& seg)
    {
        auto& reserve = store.reserve;

        if (reserve.spareBitmap != nullptr || reserve.spareHandles != nullptr)
            return false;
        if (seg.allocBitmap == nullptr || seg.handles == nullptr)
            return false;

        reserve.spareBitmap = seg.allocBitmap;
        reserve.spareHandles = seg.handles;

        seg.allocBitmap = nullptr;
        seg.handles = nullptr;

        return true;
    }

    static void FreeStore(SwapStore* store)
    {
        const auto len = store->segmentCount * sizeof(SwapSegment);
        if (store->segments != nullptr)
            PoolFreeWired(store->segments, len, SwapTag);

        PoolFreeWired(store, sizeof(SwapStore), SwapTag);
    }

    //NOTE: assumes `store.lock` is held.
    static void PushFreeSegment(SwapStore& store, size_t which)
    {
        const auto index = static_cast<uint32_t>(which);
        store.segments[which].nextFree = NoFreeSegment;

        if (store.freeTail == NoFreeSegment)
            store.freeHead = index;
        else
            store.segments[store.freeTail].nextFree = index;
        store.freeTail = index;
    }

    //NOTE: assumes `store.lock` is held and the list is not empty.
    static void PopFreeSegment(SwapStore& store)
    {
        const uint32_t head = store.freeHead;
        NPK_ASSERT(head != NoFreeSegment);

        store.freeHead = store.segments[head].nextFree;
        if (store.freeHead == NoFreeSegment)
            store.freeTail = NoFreeSegment;
    }

    //NOTE: assumes `store.lock` is held.
    static size_t OpenSegment(SwapStore& store, SwapBand band,
        bool forRelocation)
    {
        const size_t freeSegments = store.segmentCount - store.liveSegments;
        const size_t bitmapBytes = SegmentBitmapBytes(store);
        const size_t handleBytes = store.segmentPages * sizeof(SwapHandle);

        if (freeSegments == 0)
            return NoSwapSegment;
        if (!forRelocation && freeSegments <= store.reservedSegments)
            return NoSwapSegment;

        size_t found = store.nextFresh;
        const bool fresh = found < store.segmentCount;
        if (!fresh)
        {
            found = store.freeHead;
            NPK_ASSERT(found != NoFreeSegment);
        }

        auto& seg = store.segments[found];

        seg.allocBitmap = (uintptr_t*)PoolAllocWired(bitmapBytes, SwapTag);

        seg.handles = nullptr;
        if (seg.allocBitmap != nullptr)
            seg.handles = (SwapHandle*)PoolAllocWired(handleBytes, SwapTag);

        if (seg.handles == nullptr)
        {
            if (seg.allocBitmap != nullptr)
                PoolFreeWired(seg.allocBitmap, bitmapBytes, SwapTag);

            seg.allocBitmap = nullptr;

            if (!TakeSpareSegment(store, seg))
                return NoSwapSegment;

            //spare might not have come from an allocator, so we zero it here
            //to make sure. Worst case its needless work, best case its a
            //correctness issue.
            sl::MemSet(seg.allocBitmap, 0, bitmapBytes);
            sl::MemSet(seg.handles, 0, handleBytes);
        }

        if (fresh)
            store.nextFresh++;
        else
            PopFreeSegment(store);

        seg.cursor = 0;
        seg.liveCount = 0;
        seg.epoch++;
        seg.band = band;
        seg.open = true;
        seg.present = true;
        seg.relocateStuck = false;

        store.openSegments[static_cast<size_t>(band)] = found;
        store.liveSegments++;

        return found;
    }

    //NOTE: assumes `store.lock` is held.
    static void ReleaseSegment(SwapStore& store, size_t index)
    {
        auto& seg = store.segments[index];

        NPK_ASSERT(seg.present);
        NPK_ASSERT(seg.liveCount == 0);
        NPK_ASSERT(!seg.open);
        NPK_ASSERT(!seg.relocating);

        if (!ReturnSpareSegment(store, seg))
        {
            PoolFreeWired(seg.allocBitmap, SegmentBitmapBytes(store), SwapTag);
            PoolFreeWired(seg.handles, store.segmentPages * sizeof(SwapHandle),
                SwapTag);
        }

        seg.allocBitmap = nullptr;
        seg.handles = nullptr;
        seg.present = false;
        PushFreeSegment(store, index);

        store.liveSegments--;
    }

    //NOTE: assumes `store.lock` is held.
    static void MaybeReleaseSegment(SwapStore& store, size_t index)
    {
        auto& seg = store.segments[index];

        if (!seg.present || seg.open || seg.relocating)
            return;
        if (seg.liveCount != 0)
            return;

        ReleaseSegment(store, index);
    }

    //NOTE: assumes `store.lock` is held and the slot is current.
    static void ClearSlot(SwapStore& store, size_t which, size_t index)
    {
        auto& seg = store.segments[which];

        sl::BitmapClear(seg.allocBitmap, index);
        seg.handles[index] = NoSwapHandle;
        seg.liveCount--;
        store.livePages--;
    }

    //NOTE: assumes `store.lock` is held.
    static bool AllocSlotRun(size_t& segment, size_t& index, SwapStore& store,
        SwapBand band, size_t count, bool forRelocation)
    {
        NPK_CHECK(count <= store.segmentPages, false);

        const size_t bandIndex = static_cast<size_t>(band);
        size_t which = store.openSegments[bandIndex];

        if (which != NoSwapSegment)
        {
            auto& seg = store.segments[which];

            if (seg.cursor + count > store.segmentPages)
            {
                const size_t closing = which;

                seg.open = false;
                seg.closedAt = store.closeEpoch;
                store.closeEpoch++;
                store.openSegments[bandIndex] = NoSwapSegment;
                which = NoSwapSegment;

                MaybeReleaseSegment(store, closing);
            }
        }

        if (which == NoSwapSegment)
        {
            which = OpenSegment(store, band, forRelocation);
            if (which == NoSwapSegment)
                return false;
        }

        auto& seg = store.segments[which];
        NPK_ASSERT(seg.cursor + count <= store.segmentPages);

        segment = which;
        index = seg.cursor;

        for (size_t i = 0; i < count; i++)
            sl::BitmapSet(seg.allocBitmap, seg.cursor + i);

        seg.cursor += count;
        seg.liveCount += count;
        store.livePages += count;

        return true;
    }

    static SwapStore* GetNextBestStore(const SwapStore* after)
    {
        const size_t count = swapStoreCount.Load(sl::Acquire);
        SwapStore* best = nullptr;

        for (size_t i = 0; i < count; i++)
        {
            auto* store = swapStores[i];
            if (store == nullptr)
                continue;

            if (after != nullptr)
            {
                if (store->priority < after->priority)
                    continue;

                if (store->priority == after->priority
                    && store->index <= after->index)
                    continue;
            }

            if (best == nullptr || store->priority < best->priority)
                best = store;
        }

        return best;
    }

    //NOTE: assumes `store.lock` is held.
    static void FreeSlotRun(SwapStore& store, size_t which, size_t first,
        size_t count)
    {
        for (size_t i = 0; i < count; i++)
            ClearSlot(store, which, first + i);

        MaybeReleaseSegment(store, which);
    }

    static NpkStatus PlaceRun(SwapStore** out, SwapOp& op, SwapBand band,
        size_t count)
    {
        SwapStore* store = GetNextBestStore(nullptr);

        while (store != nullptr)
        {
            auto result = AcquireMutex(&store->lock, sl::NoTimeout,
                NPK_WAIT_LOCATION);
            if (result != NpkStatus::Success)
                return result;

            size_t which = 0;
            size_t first = 0;
            if (!AllocSlotRun(which, first, *store, band, count, false))
            {
                ReleaseMutex(&store->lock);
                store = GetNextBestStore(store);
                continue;
            }

            SwapHandle handle = NoSwapHandle;
            result = AllocSwapHandles(handle, count);
            if (result != NpkStatus::Success)
            {
                FreeSlotRun(*store, which, first, count);
                ReleaseMutex(&store->lock);

                if (result == NpkStatus::LockAcquireFailed)
                    return result;

                return NpkStatus::Shortage;
            }

            auto& seg = store->segments[which];
            for (size_t i = 0; i < count; i++)
            {
                const auto where = GetLocation(*store, which, first + i);
                BindSwapLocation(handle + i, where);

                seg.handles[first + i] = handle + i;
                op.handles[i] = handle + i;
                op.slots[i] = SlotAt(*store, which, first + i);
            }

            ReleaseMutex(&store->lock);
            *out = store;

            return NpkStatus::Success;
        }

        return NpkStatus::NotAvailable;
    }

    static NpkStatus LockHandleStore(SwapStore** out, SwapLocation& where,
        size_t& generation, SwapHandle handle)
    {
        while (true)
        {
            uint32_t index;
            if (!TryGetSwapLocationHint(index, handle))
                return NpkStatus::NotFound;
            if (index >= swapStoreCount.Load(sl::Acquire))
                return NpkStatus::NotFound;

            auto* store = swapStores[index];

            const auto result = AcquireMutex(&store->lock, sl::NoTimeout,
                NPK_WAIT_LOCATION);
            if (result != NpkStatus::Success)
                return result;

            if (TryGetSwapLocation(where, generation, handle, index))
            {
                *out = store;

                return NpkStatus::Success;
            }

            //someone else changed something, try again.
            ReleaseMutex(&store->lock);
        }
    }

    static size_t CalculateMetadataBytes(size_t pages)
    {
        return HwPageMetadataSize() * pages;
    }

    static void ReleaseTransferMetadata(SwapOp& op, size_t count)
    {
        if (!op.reserveMetadata && op.metadata != nullptr)
            PoolFreeWired(op.metadata, CalculateMetadataBytes(count), SwapTag);

        op.metadata = nullptr;
        op.reserveMetadata = false;
    }

    static bool AllocTransferMetadata(SwapOp& op, size_t count)
    {
        const size_t metadataBytes = CalculateMetadataBytes(count);
        if (metadataBytes == 0)
            return true;

        op.metadata = PoolAllocWired(metadataBytes, SwapTag);

        return op.metadata != nullptr;
    }

    static NpkStatus BuildTransfer(SwapOp& op, IoType type, SwapStore& store,
        sl::Span<PageInfo*> pages, SwapSlot firstSlot, bool allowReserve)
    {
        const size_t count = pages.Size();

        if (!AllocTransferMetadata(op, count))
        {
            if (!allowReserve)
                return NpkStatus::Shortage;

            op.reserveSlot = ClaimReserveSlot(store.reserve);
            if (op.reserveSlot == NoSwapReserveSlot)
                return NpkStatus::Shortage;

            op.metadata = GetReserveMetadata(store.reserve, op.reserveSlot);
            op.reserveMetadata = true;
        }

        for (size_t i = 0; i < count; i++)
            op.pages[i] = pages[i];

        op.buffer = {};
        op.buffer.type = TransferBufferType::PageList;
        op.buffer.offset = 0;
        op.buffer.length = count << PfnShift();
        op.buffer.physical.pages = sl::Span<PageInfo*>(op.pages, count);

        IoRequest request {};
        request.type = type;
        request.flags = IopFlag::Wired;
        request.buffers = { &op.buffer, 1 };
        request.residual = op.buffer.length;
        request.params.readwrite.offset = StoreOffsetOf(store, firstSlot);
        request.params.readwrite.metadata = op.metadata;
        request.completion.data = &op.done;
        request.completion.type = CompletionType::Condition;

        NpkStatus result;
        if (op.reserveSlot != NoSwapReserveSlot)
        {
            auto packetStore = GetReservePacket(store.reserve,
                op.reserveSlot);
            result = ResetIop(&op.packet, packetStore, store.reserve.packetSize,
                store.io, request);
        }
        else
        {
            result = CreateIop(&op.packet, store.io, request);

            if (result != NpkStatus::Success && allowReserve)
            {
                op.reserveSlot = ClaimReserveSlot(store.reserve);

                if (op.reserveSlot != NoSwapReserveSlot)
                {
                    auto packetStore = GetReservePacket(store.reserve,
                        op.reserveSlot);
                    result = ResetIop(&op.packet, packetStore,
                        store.reserve.packetSize, store.io, request);
                }
            }
        }

        if (result != NpkStatus::Success)
        {
            ReleaseTransferMetadata(op, count);

            if (op.reserveSlot != NoSwapReserveSlot)
            {
                ReleaseReserveSlot(store.reserve, op.reserveSlot);
                op.reserveSlot = NoSwapReserveSlot;
            }

            return result;
        }

        op.store = &store;
        op.pageCount = count;

        return NpkStatus::Success;
    }

    static void ReleaseTransfer(SwapOp& op)
    {
        if (op.packet != nullptr)
        {
            DestroyIop(op.packet);
            op.packet = nullptr;
        }

        ReleaseTransferMetadata(op, op.pageCount);

        if (op.reserveSlot != NoSwapReserveSlot)
        {
            NPK_ASSERT(op.store != nullptr);

            ReleaseReserveSlot(op.store->reserve, op.reserveSlot);
            op.reserveSlot = NoSwapReserveSlot;
        }
    }

    static NpkStatus WaitForTransfer(SwapOp& op)
    {
        WaitOne(&op.done, &op.wait, sl::NoTimeout, NPK_WAIT_LOCATION);

        NpkStatus outcome = NpkStatus::InternalError;
        const auto read = ReadIopResult(&outcome, nullptr, op.packet);
        NPK_ASSERT(read == NpkStatus::Success);

        if (outcome == NpkStatus::Success)
            return NpkStatus::Success;

        Log("Swap transfer failed: %s", LogLevel::Error, StatusStr(outcome));

        return NpkStatus::Aborted;
    }

    static void SaveTransferMetadata(SwapOp& op)
    {
        if (op.metadata == nullptr)
            return;

        const size_t stride = HwPageMetadataSize();
        auto* base = static_cast<uint8_t*>(op.metadata);

        for (size_t i = 0; i < op.pageCount; i++)
        {
            const Paddr paddr = LookupPagePaddr(op.pages[i]);

            HwPageMetadataSave(base + (i * stride), paddr);
        }
    }

    static void RestoreTransferMetadata(SwapOp& op)
    {
        if (op.metadata == nullptr)
            return;

        const size_t stride = HwPageMetadataSize();
        const auto* base = static_cast<const uint8_t*>(op.metadata);

        for (size_t i = 0; i < op.pageCount; i++)
        {
            const Paddr paddr = LookupPagePaddr(op.pages[i]);

            HwPageMetadataRestore(paddr, base + (i * stride));
        }
    }

    static NpkStatus StartTransfer(SwapOp& op)
    {
        auto result = ResetCondition(&op.done, 1);
        NPK_ASSERT(result == NpkStatus::Success);

        const auto started = StartIop(op.packet, false);

        if (started != NpkStatus::Success && started != NpkStatus::Pending)
            ReleaseTransfer(op);

        return started;
    }

    static void ResetSwapOp(SwapOp& op)
    {
        for (size_t i = 0; i < MaxSwapClusterPages; i++)
        {
            op.slots[i] = 0;
            op.handles[i] = NoSwapHandle;
            op.generations[i] = 0;
            op.pages[i] = nullptr;
        }

        op.packet = nullptr;
        op.store = nullptr;
        op.buffer = {};
        op.metadata = nullptr;
        op.pageCount = 0;

        op.reserveSlot = NoSwapReserveSlot;
        op.reserveMetadata = false;
    }

    static void EndClaims(SwapOp& op, size_t count, bool success)
    {
        for (size_t i = 0; i < count; i++)
        {
            const auto outcome = CompletePageWriteback(op.pages[i],
                op.handles[i], success);

            if (outcome == WritebackStatus::Released)
                op.released |= 1u << i;
        }
    }

    static size_t ClaimPages(SwapOp& op, sl::Span<PageInfo*> pages)
    {
        size_t claimed = 0;
        while (claimed < pages.Size())
        {
            if (!ClaimPageForWriteback(pages[claimed]))
                break;

            op.pages[claimed] = pages[claimed];
            claimed++;
        }

        return claimed;
    }

    static void AbandonWrite(SwapOp& op, size_t count)
    {
        ReleaseTransfer(op);
        EndClaims(op, count, false);
        ResetSwapOp(op);
    }

    static NpkStatus BeginRead(SwapOp& op, SwapSlot first,
        sl::Span<PageInfo*> pages, bool allowReserve)
    {
        ResetSwapOp(op);

        if (pages.Size() == 0 || pages.Size() > MaxSwapClusterPages)
            return NpkStatus::InvalidArg;

        for (size_t i = 0; i < pages.Size(); i++)
        {
            if (pages[i] == nullptr)
                return NpkStatus::InvalidArg;
        }

        auto* store = StoreOfSlot(first);
        if (store == nullptr)
            return NpkStatus::InvalidArg;

        const auto head = ExpandSlot(first);

        if (head.index + pages.Size() > store->segmentPages)
            return NpkStatus::InvalidArg;

        const auto locked = AcquireMutex(&store->lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return locked;

        bool current = true;
        for (size_t i = 0; i < pages.Size() && current; i++)
        {
            const SwapSlot slot = MakeSwapSlot(store->index, head.epoch,
                head.segment, head.index + i);

            current = SlotIsLive(*store, slot);
            op.slots[i] = slot;
        }

        ReleaseMutex(&store->lock);

        if (!current)
        {
            ResetSwapOp(op);

            return NpkStatus::NotFound;
        }

        auto result = BuildTransfer(op, IoType::Read, *store, pages, first,
            allowReserve);

        if (result != NpkStatus::Success)
        {
            ResetSwapOp(op);

            return result;
        }

        const auto started = StartTransfer(op);
        if (started != NpkStatus::Success && started != NpkStatus::Pending)
            ResetSwapOp(op);

        return started;
    }

    //NOTE: assumes `store.lock` is held and `seg` is closed.
    static size_t GetRelocationScore(const SwapStore& store,
        const SwapSegment& seg)
    {
        /* Costs and scores are mostly copied from the LFS paper
         * ("the design and implementation of a log structured filesystem"),
         * and the derived work in F2FS.
         * Aging tracks per-store segment closes, not time, as it tracks
         * usage levels better I think.
         */
        constexpr size_t MaxScoredAge = (static_cast<size_t>(1) << 24) - 1;

        const size_t freeShare = ((store.segmentPages - seg.liveCount) * 128)
            / (store.segmentPages + seg.liveCount);
        const size_t age = sl::Min(store.closeEpoch - seg.closedAt,
            MaxScoredAge);

        return freeShare * age;
    }

    //NOTE: assumes `store.lock` is held, skipped indicates if a stuck segment
    //would have been a target.
    static size_t FindRelocationTarget(bool& skipped, const SwapStore& store,
        size_t threshold)
    {
        skipped = false;

        size_t best = NoSwapSegment;
        size_t fewest = 0;
        size_t bestScore = 0;

        for (size_t i = 0; i < store.segmentCount; i++)
        {
            const auto& seg = store.segments[i];

            if (!seg.present || seg.open || seg.relocating)
                continue;
            if (seg.liveCount == 0 || seg.liveCount >= store.segmentPages)
                continue;
            if (!store.relocateScarce && seg.liveCount > threshold)
                continue;

            if (seg.relocateStuck)
            {
                skipped = true;
                continue;
            }

            size_t score = 0;
            if (store.relocateScarce)
                score = GetRelocationScore(store, seg);

            if (best == NoSwapSegment || score > bestScore
                || (score == bestScore && seg.liveCount < fewest))
            {
                best = i;
                fewest = seg.liveCount;
                bestScore = score;
            }
        }

        return best;
    }

    //NOTE: `store.lock` must be held.
    static size_t ChooseRelocationTarget(SwapStore& store)
    {
        const size_t threshold = swapConfig.relocateThreshold;
        const size_t floor = swapConfig.relocateMinSegments;

        if (threshold == 0)
            return NoSwapSegment;

        const size_t writable = store.segmentCount - store.reservedSegments;
        if (store.liveSegments < sl::Min(floor, writable))
            return NoSwapSegment;

        const size_t freeSegments = store.segmentCount - store.liveSegments;
        if (freeSegments <= store.relocateLowCount)
            store.relocateScarce = true;
        else if (freeSegments >= store.relocateHighCount)
            store.relocateScarce = false;

        bool skipped = false;
        const size_t best = FindRelocationTarget(skipped, store, threshold);

        if (best != NoSwapSegment || !skipped)
            return best;

        for (size_t i = 0; i < store.segmentCount; i++)
            store.segments[i].relocateStuck = false;

        return FindRelocationTarget(skipped, store, threshold);
    }

    static NpkStatus HasRelocationRoom(bool& room, SwapStore& store,
        size_t count)
    {
        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return locked;

        const auto band = static_cast<size_t>(GetSwapBand(SwapWeightCold));
        const size_t which = store.openSegments[band];

        room = store.liveSegments < store.segmentCount;
        if (which != NoSwapSegment)
        {
            const auto& seg = store.segments[which];

            room = room || seg.liveCount == 0
                || seg.cursor + count <= store.segmentPages;
        }

        ReleaseMutex(&store.lock);

        return NpkStatus::Success;
    }

    static NpkStatus PrepareRelocationRun(RelocationRun& run, size_t& index,
        size_t& drops, SwapStore& store, size_t which)
    {
        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return locked;

        auto& seg = store.segments[which];

        NPK_ASSERT(seg.present && seg.relocating && !seg.open);

        while (index < store.segmentPages && run.count < MaxSwapClusterPages)
        {
            const size_t at = index;
            const SwapHandle handle = seg.handles[at];

            auto verdict = SwapRelocateVerdict::Skip;
            const bool live = sl::BitmapTest(seg.allocBitmap, at);
            if (live && handle != NoSwapHandle)
                verdict = ScanHandleForRelocation(handle);

            if (verdict == SwapRelocateVerdict::Discarded)
            {
                ClearSlot(store, which, at);
                drops++;
            }

            if (verdict != SwapRelocateVerdict::Move)
            {
                if (run.count != 0)
                    break;

                index++;
                continue;
            }

            run.slots[run.count] = SlotAt(store, which, at);
            run.handles[run.count] = handle;
            run.count++;
            index++;
        }

        ReleaseMutex(&store.lock);

        return NpkStatus::Success;
    }

    static void AllocRunPages(RelocationRun& run)
    {
        for (size_t i = 0; i < run.count; i++)
        {
            run.carrierPages[i] = AllocPage(true);

            if (run.carrierPages[i] == nullptr)
            {
                run.count = i;
                break;
            }
        }
    }

    static NpkStatus BeginRelocationWrite(SwapOp& op, SwapStore& store,
        RelocationRun& run)
    {
        ResetSwapOp(op);

        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return NpkStatus::Busy;

        size_t which = 0;
        size_t first = 0;
        const auto band = GetSwapBand(SwapWeightCold);

        if (!AllocSlotRun(which, first, store, band, run.count, true))
        {
            ReleaseMutex(&store.lock);

            return NpkStatus::NotAvailable;
        }

        auto& seg = store.segments[which];
        for (size_t i = 0; i < run.count; i++)
        {
            op.slots[i] = SlotAt(store, which, first + i);
            seg.handles[first + i] = run.handles[i];
        }

        ReleaseMutex(&store.lock);

        const auto pages = sl::Span<PageInfo*>(run.carrierPages, run.count);
        auto result = BuildTransfer(op, IoType::Write, store, pages,
            op.slots[0], false);

        if (result == NpkStatus::Success)
        {
            SaveTransferMetadata(op);
            result = StartTransfer(op);
        }

        if (result != NpkStatus::Success && result != NpkStatus::Pending)
        {
            const auto relocked = AcquireMutex(&store.lock, sl::NoTimeout,
                NPK_WAIT_LOCATION);
            NPK_ASSERT(relocked == NpkStatus::Success);

            FreeSlotRun(store, which, first, run.count);
            ReleaseMutex(&store.lock);
            ResetSwapOp(op);
        }

        return result;
    }

    static NpkStatus FinishRelocationRun(size_t& moved, SwapOp& op,
        SwapStore& store, RelocationRun& run)
    {
        const auto result = WaitForTransfer(op);

        ReleaseTransfer(op);

        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(locked == NpkStatus::Success);

        moved = 0;
        for (size_t i = 0; i < run.count; i++)
        {
            const auto fresh = ExpandSlot(op.slots[i]);
            const auto old = ExpandSlot(run.slots[i]);
            const auto to = GetLocation(store, fresh.segment, fresh.index);
            const auto from = GetLocation(store, old.segment, old.index);

            bool won = result == NpkStatus::Success;
            if (won)
                won = PublishRelocatedHandle(run.handles[i], from, to);

            auto dead = fresh;
            if (won)
            {
                dead = old;
                moved++;
            }

            ClearSlot(store, dead.segment, dead.index);
            MaybeReleaseSegment(store, dead.segment);
        }

        ReleaseMutex(&store.lock);
        ResetSwapOp(op);

        return result;
    }

    static NpkStatus RelocateRun(size_t& moved, SwapStore& store,
        RelocationRun& run)
    {
        moved = 0;

        const auto pages = sl::Span<PageInfo*>(run.carrierPages, run.count);

        SwapOp op {};
        auto result = BeginRead(op, run.slots[0], pages, false);
        if (result == NpkStatus::Success || result == NpkStatus::Pending)
            result = EndSwapRead(op);

        if (result == NpkStatus::Success)
        {
            result = BeginRelocationWrite(op, store, run);
            if (result == NpkStatus::Success || result == NpkStatus::Pending)
                result = FinishRelocationRun(moved, op, store, run);
        }

        for (size_t i = 0; i < run.count; i++)
            FreePage(run.carrierPages[i]);

        return result;
    }

    static NpkStatus ReleaseRelocationClaim(SwapStore& store, size_t which,
        size_t moved, size_t drops)
    {
        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return locked;

        store.segments[which].relocating = false;
        store.segments[which].relocateStuck = (moved == 0 && drops == 0);

        MaybeReleaseSegment(store, which);
        ReleaseMutex(&store.lock);

        return NpkStatus::Success;
    }

    NpkStatus CleanupAndFreeSwapHandle(SwapHandle handle)
    {
        SwapStore* store = nullptr;
        SwapLocation where;
        size_t generation;
        auto result = LockHandleStore(&store, where, generation, handle);

        if (result == NpkStatus::NotFound)
            return FreeSwapHandle(handle);
        if (result != NpkStatus::Success)
            return result;

        const size_t which = LocationSegment(*store, where);
        const size_t index = LocationIndex(*store, where);
        auto& seg = store->segments[which];
        NPK_ASSERT(seg.handles[index] == handle);

        result = FreeSwapHandle(handle);
        if (result == NpkStatus::Success)
        {
            ClearSlot(*store, which, index);
            MaybeReleaseSegment(*store, which);
        }

        ReleaseMutex(&store->lock);

        return result;
    }

    void InitSwapStores()
    {
        constexpr auto EnableStr = "npk.vm.swap_enable"_span;
        constexpr auto ReserveSlotsStr = "npk.vm.swap_reserve_slots"_span;
        constexpr auto ReserveStr = "npk.vm.swap_relocate_reserve"_span;
        constexpr auto LowPercentStr = "npk.vm.swap_relocate_low_percent"_span;
        constexpr auto HiPercentStr = "npk.vm.swap_relocate_high_percent"_span;
        constexpr auto ThresholdStr = "npk.vm.swap_relocate_threshold"_span;
        constexpr auto MinSegsStr = "npk.vm.swap_relocate_min_segments"_span;

        auto& cfg = swapConfig;
        cfg.enabled = ReadConfigUint(EnableStr, true);
        cfg.reserveSlots = sl::Clamp<size_t>(
            ReadConfigUint(ReserveSlotsStr, 2), 1, MaxSwapReserveSlots);
        cfg.relocateReserve = ReadConfigUint(ReserveStr, 2);
        cfg.relocateLowPercent = sl::Min<size_t>(100,
            ReadConfigUint(LowPercentStr, 10));
        cfg.relocateHighPercent = sl::Min<size_t>(100,
            ReadConfigUint(HiPercentStr, 20));
        cfg.relocateThreshold = sl::Min<size_t>(
            ReadConfigUint(ThresholdStr, 4), MaxSwapSegmentPages);
        cfg.relocateMinSegments = sl::Min<size_t>(
            ReadConfigUint(MinSegsStr, 3), MaxSwapSegments);
    }

    NpkStatus RegisterSwapStore(SwapStore** out,
        const SwapStoreDescriptor& desc)
    {
        if (!swapConfig.enabled)
            return NpkStatus::BadConfig;
        if (out == nullptr || desc.io == nullptr)
            return NpkStatus::InvalidArg;
        if (desc.segmentPages == 0 || desc.segmentPages > MaxSwapSegmentPages)
            return NpkStatus::InvalidArg;
        if (desc.priority == 0)
            return NpkStatus::InvalidArg;

        size_t segmentCount = desc.capacityPages / desc.segmentPages;
        if (segmentCount == 0)
            return NpkStatus::InvalidArg;

        if (segmentCount > MaxSwapSegments)
        {
            Log("Swap store %.*s: %zu segements, limit is %zu", LogLevel::Error,
                (int)desc.name.Size(), desc.name.Begin(), segmentCount,
                MaxSwapSegments);

            return NpkStatus::InvalidArg;
        }

        const uint64_t storePages = static_cast<uint64_t>(segmentCount)
            * desc.segmentPages;
        if (storePages > (static_cast<uint64_t>(1) << SwapOffsetBits))
        {
            Log("Swap store %.*s: %zu segments of %zu pages, limit is 2^%zu",
                LogLevel::Error, (int)desc.name.Size(), desc.name.Begin(),
                segmentCount, desc.segmentPages, SwapOffsetBits);

            return NpkStatus::InvalidArg;
        }

        void* ptr = PoolAllocWired(sizeof(SwapStore), SwapTag);
        if (ptr == nullptr)
            return NpkStatus::Shortage;

        auto* store = new(ptr) SwapStore {};
        store->io = desc.io;
        store->name = desc.name;
        store->priority = desc.priority;
        store->segmentPages = desc.segmentPages;
        store->segmentCount = segmentCount;

        const size_t reserve
            = sl::Min(swapConfig.relocateReserve, segmentCount / 2);
        const size_t low = sl::Max<size_t>(1,
            (segmentCount * swapConfig.relocateLowPercent) / 100);
        const size_t high = sl::Max(low + 1,
            (segmentCount * swapConfig.relocateHighPercent) / 100);
        store->reservedSegments = reserve;
        store->relocateLowCount = sl::Min(segmentCount, reserve + low);
        store->relocateHighCount = sl::Min(segmentCount, reserve + high);

        for (size_t i = 0; i < static_cast<size_t>(SwapBand::Count); i++)
            store->openSegments[i] = NoSwapSegment;

        auto result = ResetMutex(&store->lock, 1);
        NPK_ASSERT(result == NpkStatus::Success);

        const size_t segmentsBytes = segmentCount * sizeof(SwapSegment);
        store->segments = static_cast<SwapSegment*>(
            PoolAllocWired(segmentsBytes, SwapTag));
        if (store->segments == nullptr)
        {
            FreeStore(store);

            return NpkStatus::Shortage;
        }

        store->freeHead = NoFreeSegment;
        store->freeTail = NoFreeSegment;
        store->nextFresh = 0;

        auto reserved = AllocReserve(*store);
        if (reserved != NpkStatus::Success)
        {
            Log("Swap store not registered: no reclaim reserve (%s).",
                LogLevel::Error, StatusStr(reserved));
            FreeStore(store);

            return reserved;
        }

        swapRegistryLock.Lock();
        const size_t index = swapStoreCount.Load(sl::Relaxed);
        const bool registered = index < SwapStoreLimit;

        if (registered)
        {
            store->index = index;
            swapStores[index] = store;
            swapStoreCount.Store(index + 1, sl::Release);
        }
        swapRegistryLock.Unlock();

        if (!registered)
        {
            FreeReserve(*store);
            FreeStore(store);

            return NpkStatus::Shortage;
        }

        *out = store;

        const auto conv = sl::ConvertUnits(segmentCount * desc.segmentPages
            * PageSize());
        Log("Registered swap store %zu: %.*s, prio=%zu, %zu.%03zu %sB (%zu segs"
            ", %zu pages each)", LogLevel::Info, index, (int)desc.name.Size(),
            desc.name.Begin(), desc.priority, conv.major, conv.minor,
            conv.prefix, segmentCount, desc.segmentPages);

        return NpkStatus::Success;
    }

    bool SwapAvailable()
    {
        return swapStoreCount.Load(sl::Acquire) != 0;
    }

    size_t GetSwapClusterLimit()
    {
        const size_t count = swapStoreCount.Load(sl::Acquire);
        size_t limit = MaxSwapClusterPages;

        for (size_t i = 0; i < count; i++)
        {
            auto* store = swapStores[i];

            if (store != nullptr)
                limit = sl::Min(limit, store->segmentPages);
        }

        return sl::Max<size_t>(limit, 1);
    }

    NpkStatus BeginSwapWrite(SwapOp& op, sl::Span<PageInfo*> pages,
        SwapWeight weight)
    {
        ResetSwapOp(op);
        op.released = 0;

        if (pages.Size() == 0)
            return NpkStatus::InvalidArg;
        if (pages.Size() > MaxSwapClusterPages)
            return NpkStatus::InvalidArg;

        for (size_t i = 0; i < pages.Size(); i++)
        {
            if (pages[i] == nullptr)
                return NpkStatus::InvalidArg;
        }

        if (!SwapAvailable())
            return NpkStatus::NotAvailable;

        const size_t claimed = ClaimPages(op, pages);
        if (claimed == 0)
            return NpkStatus::Busy;

        const auto band = GetSwapBand(weight);
        SwapStore* store = nullptr;
        const auto placed = PlaceRun(&store, op, band, claimed);
        if (placed != NpkStatus::Success)
        {
            EndClaims(op, claimed, false);
            ResetSwapOp(op);

            return placed;
        }

        const auto claimedPages = pages.Subspan(0, claimed);
        auto result = BuildTransfer(op, IoType::Write, *store, claimedPages,
            op.slots[0], true);
        if (result != NpkStatus::Success)
        {
            AbandonWrite(op, claimed);

            return result;
        }

        SaveTransferMetadata(op);

        const auto started = StartTransfer(op);
        if (started != NpkStatus::Success && started != NpkStatus::Pending)
        {
            EndClaims(op, claimed, false);
            ResetSwapOp(op);
        }

        return started;
    }

    size_t GetSwapOpPageCount(const SwapOp& op)
    {
        return op.pageCount;
    }

    bool IsSwapOpReleased(const SwapOp& op, size_t index)
    {
        static_assert(MaxSwapClusterPages <= sizeof(op.released) * 8);

        return (op.released & (1u << index)) != 0;
    }

    NpkStatus EndSwapWrite(SwapOp& op)
    {
        if (op.packet == nullptr)
            return NpkStatus::InvalidArg;

        const size_t count = op.pageCount;
        const auto result = WaitForTransfer(op);

        ReleaseTransfer(op);

        EndClaims(op, count, result == NpkStatus::Success);
        ResetSwapOp(op);

        return result;
    }

    NpkStatus BeginSwapRead(SwapOp& op, sl::Span<const SwapHandle> handles,
        sl::Span<PageInfo*> pages)
    {
        ResetSwapOp(op);

        const size_t want = handles.Size();
        if (want == 0)
            return NpkStatus::InvalidArg;
        if (want > MaxSwapClusterPages)
            return NpkStatus::InvalidArg;
        if (pages.Size() < want)
            return NpkStatus::InvalidArg;

        for (size_t i = 0; i < want; i++)
        {
            if (pages[i] == nullptr)
                return NpkStatus::InvalidArg;
        }

        SwapStore* store = nullptr;
        SwapLocation first;
        size_t generation;
        const auto locked = LockHandleStore(&store, first, generation,
            handles[0]);
        if (locked != NpkStatus::Success)
            return locked;

        size_t count = 0;
        for (; count < want; count++)
        {
            SwapLocation where = first;
            if (count != 0)
            {
                const bool located = TryGetSwapLocation(where, generation,
                    handles[count], static_cast<uint32_t>(store->index));
                if (!located || where.offset != first.offset + count)
                    break;

                const size_t segment = LocationSegment(*store, where);
                if (segment != LocationSegment(*store, first))
                    break;
            }

            op.handles[count] = handles[count];
            op.generations[count] = generation;
            op.pages[count] = pages[count];
            op.slots[count] = GetSlotForLocation(*store, where);
        }
        ReleaseMutex(&store->lock);

        const auto span = sl::Span<PageInfo*>(pages.Begin(), count);

        auto result = BuildTransfer(op, IoType::Read, *store, span,
            op.slots[0], true);
        if (result != NpkStatus::Success)
        {
            ResetSwapOp(op);

            return result;
        }

        const auto started = StartTransfer(op);
        if (started != NpkStatus::Success && started != NpkStatus::Pending)
            ResetSwapOp(op);

        return started;
    }

    NpkStatus EndSwapRead(SwapOp& op)
    {
        if (op.packet == nullptr)
            return NpkStatus::InvalidArg;

        auto result = WaitForTransfer(op);
        if (result == NpkStatus::Success)
            RestoreTransferMetadata(op);
        ReleaseTransfer(op);

        SwapHandle handles[MaxSwapClusterPages];
        size_t generations[MaxSwapClusterPages];
        PageInfo* pages[MaxSwapClusterPages];

        const size_t count = op.pageCount;
        for (size_t i = 0; i < count; i++)
        {
            handles[i] = op.handles[i];
            generations[i] = op.generations[i];
            pages[i] = op.pages[i];
        }
        ResetSwapOp(op);

        for (size_t i = 0; i < count && result == NpkStatus::Success; i++)
        {
            while (true)
            {
                size_t now;
                const auto state = SnapshotHandleState(&now, handles[i]);
                if (now == generations[i] || state != SwapHandleState::Backed)
                    break;

                SwapStore* store = nullptr;
                SwapLocation where;
                const auto locked = LockHandleStore(&store, where, now,
                    handles[i]);
                if (locked == NpkStatus::NotFound)
                    break;
                if (locked != NpkStatus::Success)
                {
                    result = locked;
                    break;
                }

                const SwapSlot slot = GetSlotForLocation(*store, where);
                ReleaseMutex(&store->lock);
                generations[i] = now;

                const auto one = sl::Span<PageInfo*>(&pages[i], 1);
                const auto begun = BeginRead(op, slot, one, true);
                if (begun == NpkStatus::NotFound)
                    continue; //moved or freed again, check the handle again.
                if (begun != NpkStatus::Success && begun != NpkStatus::Pending)
                {
                    result = begun;
                    break;
                }

                const auto reread = WaitForTransfer(op);
                if (reread == NpkStatus::Success)
                    RestoreTransferMetadata(op);
                ReleaseTransfer(op);
                ResetSwapOp(op);

                if (reread != NpkStatus::Success)
                {
                    result = reread;
                    break;
                }
            }
        }

        return result;
    }

    NpkStatus RelocateSwapSegment(size_t& moved, SwapStore& store)
    {
        moved = 0;

        const auto locked = AcquireMutex(&store.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        if (locked != NpkStatus::Success)
            return locked;

        const size_t which = ChooseRelocationTarget(store);
        if (which == NoSwapSegment)
        {
            ReleaseMutex(&store.lock);

            return NpkStatus::Success;
        }

        store.segments[which].relocating = true;
        ReleaseMutex(&store.lock);

        size_t drops = 0;
        size_t index = 0;
        auto result = NpkStatus::Success;
        while (index < store.segmentPages)
        {
            RelocationRun run {};

            result = PrepareRelocationRun(run, index, drops, store, which);
            if (result != NpkStatus::Success)
                break;

            if (run.count == 0)
                continue;

            bool room = false;
            result = HasRelocationRoom(room, store, run.count);
            if (result != NpkStatus::Success)
                break;
            if (!room)
                continue;

            AllocRunPages(run);
            if (run.count == 0)
            {
                result = NpkStatus::Shortage;
                break;
            }

            size_t runMoved = 0;
            result = RelocateRun(runMoved, store, run);
            moved += runMoved;

            if (result == NpkStatus::NotFound)
                result = NpkStatus::Success;
            if (result != NpkStatus::Success)
                break;
        }

        const auto dropped = ReleaseRelocationClaim(store, which, moved, drops);
        if (dropped != NpkStatus::Success)
        {
            Log("Swap store %zu: segment %zu stays claimed (%s).",
                LogLevel::Error, store.index, which, StatusStr(dropped));

            if (result == NpkStatus::Success)
                result = dropped;
        }

        if (moved != 0 || drops != 0)
        {
            Log("Swap store %zu relocated segment %zu: %zu moved, %zu"
                " dropped.", LogLevel::Verbose, store.index, which, moved,
                drops);
        }

        return result;
    }

    NpkStatus RelocateSwapStores(size_t& moved)
    {
        moved = 0;

        const size_t count = swapStoreCount.Load(sl::Acquire);
        auto result = NpkStatus::Success;

        for (size_t i = 0; i < count; i++)
        {
            auto* store = swapStores[i];

            if (store == nullptr)
                continue;

            size_t storeMoved = 0;
            const auto passed = RelocateSwapSegment(storeMoved, *store);
            moved += storeMoved;

            if (passed != NpkStatus::Success && result == NpkStatus::Success)
                result = passed;
        }

        return result;
    }
}
