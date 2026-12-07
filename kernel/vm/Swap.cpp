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

        SwapBand band;
        bool open;
        bool present;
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

        SwapReserve reserve;
    };

    struct SwapConfig
    {
        size_t reserveSlots;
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
    static size_t OpenSegment(SwapStore& store, SwapBand band)
    {
        const size_t freeSegments = store.segmentCount - store.liveSegments;
        const size_t bitmapBytes = SegmentBitmapBytes(store);
        const size_t handleBytes = store.segmentPages * sizeof(SwapHandle);

        if (freeSegments == 0)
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

        if (!seg.present || seg.open)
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
        SwapBand band, size_t count)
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
                store.openSegments[bandIndex] = NoSwapSegment;
                which = NoSwapSegment;

                MaybeReleaseSegment(store, closing);
            }
        }

        if (which == NoSwapSegment)
        {
            which = OpenSegment(store, band);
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

    //NOTE: assumes `store.lock` is held.
    static void FreeSlotRun(SwapStore& store, size_t which, size_t first,
        size_t count)
    {
        for (size_t i = 0; i < count; i++)
            ClearSlot(store, which, first + i);

        MaybeReleaseSegment(store, which);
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
        auto& cfg = swapConfig;
        cfg.enabled = ReadConfigUint("npk.vm.swap_enable"_span, true);

        const size_t slots
            = ReadConfigUint("npk.vm.swap_reserve_slots"_span, 2);
        cfg.reserveSlots = sl::Clamp<size_t>(slots, 1, MaxSwapReserveSlots);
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
}
