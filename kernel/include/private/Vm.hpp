#pragma once

#include "../Vm.hpp"
#include <Core.hpp>
#include <Hardware.hpp>

namespace Npk::Private
{
    constexpr size_t TrieIndexBits = 32;
    constexpr size_t TrieNodeAlign = 16;
    constexpr uintptr_t TrieHeightMask = TrieNodeAlign - 1;

    constexpr size_t TrieLog2(size_t value)
    {
        size_t bits = 0;
        while ((static_cast<size_t>(1) << bits) < value)
            bits++;

        return bits;
    }

    /* An index into one book. `PageInfo::offset` is what limits a book, so
     * the type follows it.
     */
    using BookIndex = decltype(PageInfo::offset);
    static_assert(static_cast<BookIndex>(-1) > 0);
    static_assert(sizeof(BookIndex) <= sizeof(size_t));

    constexpr size_t BookPageLimit = static_cast<BookIndex>(-1);
    constexpr size_t BookFillLimit = 16;
    constexpr size_t BookTrieNodeBytes = 256;
    constexpr size_t CellInlineSharers = 2;
    constexpr size_t CellBlockSharers = 6;

    /* Node entry of a book's trie structure, format as follows:
     * - bit 0: lock bit
     * - bit 1: reserved (intended to be used as a waiters bit)
     * - bits 2-3: entry type, indicates what the address bits refer to.
     * - bits 4+: address of the target, indicated by the type.
     */
    using BookEntry = uintptr_t;

    constexpr BookEntry BookEntryLocked = 1 << 0;
    constexpr BookEntry BookEntryWaiters = 1 << 1;
    constexpr size_t BookEntryTypeShift = 2;
    constexpr BookEntry BookEntryTypeMask = 0b11 << BookEntryTypeShift;
    constexpr size_t BookEntryAddrShift = 4;
    constexpr BookEntry BookEntryAddrMask = ~static_cast<BookEntry>(0b1111);

    using SwapHandle = uint32_t;

    constexpr size_t GetSwapHandleLimit(size_t bits)
    {
        constexpr size_t MaxBits = sizeof(SwapHandle) * 8;

        size_t accum = 1;
        if (bits - BookEntryAddrShift >= MaxBits)
            accum = (accum << MaxBits) - 1;
        else
            accum = (accum << (bits - BookEntryAddrShift)) - 1;

        return accum;
    }

    constexpr auto SwapHandleLimit = GetSwapHandleLimit(sizeof(BookEntry) * 8);
    constexpr size_t SwapHandleRunLimit = 16;
    constexpr SwapHandle NoSwapHandle = 0;

    constexpr size_t SwapStoreBits = 6;
    constexpr size_t SwapOffsetBits = 32;
    constexpr size_t SwapSegmentBits = 24;
    constexpr size_t SwapIndexBits = 24;
    constexpr size_t SwapStoreLimit = (size_t(1) << SwapStoreBits) - 1;

    //set in `VmRange::faultRefs` once a detach owns the range.
    constexpr uint32_t VmRangeDying = 1u << 31;

    constexpr auto VmSourceTag = NPK_MAKE_HEAP_TAG("VSrc");
    constexpr HeapTag TrieNodeTag = NPK_MAKE_HEAP_TAG("Trie");
    constexpr HeapTag AmapTag = NPK_MAKE_HEAP_TAG("Amap");

    constexpr uint8_t LiveListIsolated = 0xFD; //trimmer owns + not on a list
    constexpr uint8_t LiveListDoomed = 0xFE; //isolated + someone wants it freed
    static_assert((size_t)LiveList::Count < LiveListIsolated);

    constexpr size_t MaxSourceClusterPages = BookFillLimit;
    constexpr size_t MaxClusterPages = 16;
    constexpr size_t DefaultClusterPages = 8;
    constexpr size_t MaxSwapClusterPages = BookFillLimit;
    static_assert(MaxSwapClusterPages <= SwapHandleRunLimit);

    /* Forward declarations.
     */
    struct BookFill;
    struct SwapStore;

    enum class ZoneSharing
    {
        Packed,
        CpuShared,
    };

    /* Convenience struct representing a range of entries within a book, this
     * struct is dumb and plays no part in ownership semantics of the book.
     */
    struct BookSpan
    {
        Book* book;
        BookIndex begin;
        BookIndex end;
    };

    struct TrieSpares
    {
        static constexpr size_t Capacity = 16;

        void* nodes[Capacity];
        size_t count;
    };

    void* AllocTrieNode(size_t size, HeapTag tag);
    void FreeTrieNode(void* node, size_t size, HeapTag tag);
    void RetireTrieNode(void* node, EbrCallback freeNow);

    constexpr size_t TrieNodeSize(size_t leaf, size_t interior)
    {
        size_t size = leaf;
        if (interior > size)
            size = interior;

        return (size + TrieNodeAlign - 1) & ~(TrieNodeAlign - 1);
    }

    template<size_t Fanout, typename Extra>
    struct TrieInterior
    {
        EbrItem retire;
        sl::Atomic<void*> children[Fanout];
        Extra extra;
    };

    template<size_t Fanout>
    struct TrieInterior<Fanout, void>
    {
        EbrItem retire;
        sl::Atomic<void*> children[Fanout];
    };

    //TODO: fully template and move to syslib
    template<typename Leaf, typename Traits, size_t Budget, HeapTag Tag,
        typename InteriorExtra = void>
    struct Trie
    {
        constexpr static size_t LeafFanout = Budget / sizeof(Leaf);
        constexpr static size_t LeafBits = TrieLog2(LeafFanout);
        constexpr static size_t InteriorFanout = Budget / sizeof(void*);
        constexpr static size_t InteriorBits = TrieLog2(InteriorFanout);
        constexpr static size_t MaxHeight = 1 + (TrieIndexBits - LeafBits
            + InteriorBits - 1) / InteriorBits;

        struct LeafNode
        {
            EbrItem retire;
            Leaf slots[LeafFanout];
        };

        using InteriorNode = TrieInterior<InteriorFanout, InteriorExtra>;

        constexpr static size_t NodeSize = TrieNodeSize(sizeof(LeafNode),
            sizeof(InteriorNode));

        static_assert((static_cast<size_t>(1) << LeafBits) == LeafFanout);
        static_assert((static_cast<size_t>(1) << InteriorBits)
            == InteriorFanout);
        static_assert(MaxHeight <= TrieHeightMask);
        static_assert(2 * MaxHeight <= TrieSpares::Capacity);
        static_assert(sizeof(LeafNode) <= NodeSize);
        static_assert(sizeof(InteriorNode) <= NodeSize);
        SL_ASSERT_OFFSET(LeafNode, retire, 0);
        SL_ASSERT_OFFSET(InteriorNode, retire, 0);

        static void FreeRetired(EbrItem* item)
        {
            FreeTrieNode(item, NodeSize, Tag);
        }

        static void Retire(void* node)
        {
            RetireTrieNode(node, FreeRetired);
        }

        static NpkStatus FillSpares(TrieSpares& spares, size_t want)
        {
            NPK_ASSERT(want <= TrieSpares::Capacity);

            while (spares.count < want)
            {
                void* node = AllocTrieNode(NodeSize, Tag);
                if (node == nullptr)
                    return NpkStatus::Shortage;

                spares.nodes[spares.count++] = node;
            }

            return NpkStatus::Success;
        }

        static void DrainSpares(TrieSpares& spares)
        {
            while (spares.count != 0)
                FreeTrieNode(spares.nodes[--spares.count], NodeSize, Tag);
        }

        static size_t HeightOf(uintptr_t word)
        {
            return word & TrieHeightMask;
        }

        static void* NodeOf(uintptr_t word)
        {
            return reinterpret_cast<void*>(word & ~TrieHeightMask);
        }

        static uintptr_t Pack(void* node, size_t height)
        {
            const auto value = reinterpret_cast<uintptr_t>(node);
            NPK_ASSERT((value & TrieHeightMask) == 0);

            return value | height;
        }

        static size_t BitsAt(size_t height)
        {
            if (height == 0)
                return 0;

            return LeafBits + (height - 1) * InteriorBits;
        }

        static bool Fits(size_t height, size_t index)
        {
            const size_t bits = BitsAt(height);
            if (bits >= sizeof(size_t) * 8)
                return true;

            return (index >> bits) == 0;
        }

        static size_t HeightFor(size_t index)
        {
            size_t height = 1;
            while (!Fits(height, index))
                height++;

            return height;
        }

        static size_t ChildIndex(size_t index, size_t level)
        {
            if (level == 1)
                return index & (LeafFanout - 1);

            const size_t shift = BitsAt(level - 1);

            return (index >> shift) & (InteriorFanout - 1);
        }

        static Leaf* Lookup(const sl::Atomic<uintptr_t>& root, size_t index,
            size_t* run = nullptr)
        {
            const uintptr_t word = root.Load(sl::Acquire);

            size_t level = HeightOf(word);
            if (level == 0 || !Fits(level, index))
                return nullptr;

            void* node = NodeOf(word);
            while (level > 1)
            {
                auto* interior = static_cast<InteriorNode*>(node);
                const size_t child = ChildIndex(index, level);
                node = interior->children[child].Load(sl::Acquire);

                if (node == nullptr)
                    return nullptr;
                level--;
            }

            auto* leaf = static_cast<LeafNode*>(node);
            const size_t slot = ChildIndex(index, 1);
            if (run != nullptr)
                *run = LeafFanout - slot;

            return &leaf->slots[slot];
        }

        static size_t NodesNeeded(const sl::Atomic<uintptr_t>& root,
            size_t index)
        {
            const uintptr_t word = root.Load(sl::Acquire);
            size_t height = HeightOf(word);
            const size_t target = HeightFor(index);

            if (height == 0)
                return target;
            if (height < target)
                return (target - height) + (target - 1);

            size_t needed = 0;
            size_t level = height;
            void* node = NodeOf(word);
            while (level > 1)
            {
                auto* interior = static_cast<InteriorNode*>(node);
                const size_t child = ChildIndex(index, level);
                node = interior->children[child].Load(sl::Acquire);

                level--;
                if (node == nullptr)
                {
                    needed = level;
                    break;
                }
            }

            return needed;
        }

        static Leaf* Ensure(sl::Atomic<uintptr_t>& root, size_t index,
            TrieSpares& spares)
        {
            if (spares.count < NodesNeeded(root, index))
                return nullptr;

            uintptr_t word = root.Load(sl::Acquire);
            size_t height = HeightOf(word);
            const size_t target = HeightFor(index);

            if (height == 0)
            {
                void* node = spares.nodes[--spares.count];
                height = target;
                word = Pack(node, height);

                root.Store(word, sl::Release);
            }

            while (height < target)
            {
                auto* top = static_cast<InteriorNode*>(
                    spares.nodes[--spares.count]);

                top->children[0].Store(NodeOf(word), sl::Relaxed);
                height++;
                word = Pack(top, height);

                root.Store(word, sl::Release);
            }

            size_t level = height;
            void* node = NodeOf(word);
            while (level > 1)
            {
                auto* interior = static_cast<InteriorNode*>(node);

                const size_t child = ChildIndex(index, level);
                void* next = interior->children[child].Load(sl::Acquire);
                if (next == nullptr)
                {
                    next = spares.nodes[--spares.count];
                    interior->children[child].Store(next, sl::Release);
                }

                node = next;
                level--;
            }

            auto* leaf = static_cast<LeafNode*>(node);

            return &leaf->slots[ChildIndex(index, 1)];
        }

        static bool LeafVacant(const LeafNode* leaf)
        {
            for (size_t i = 0; i < LeafFanout; i++)
            {
                if (!Traits::Vacant(leaf->slots[i]))
                    return false;
            }

            return true;
        }

        static bool InteriorVacant(const InteriorNode* node)
        {
            for (size_t i = 0; i < InteriorFanout; i++)
            {
                if (node->children[i].Load(sl::Relaxed) != nullptr)
                    return false;
            }

            return true;
        }

        static void Prune(sl::Atomic<uintptr_t>& root, size_t index)
        {
            uintptr_t word = root.Load(sl::Acquire);
            const size_t height = HeightOf(word);
            if (height == 0 || !Fits(height, index))
                return;

            InteriorNode* path[MaxHeight];

            void* node = NodeOf(word);
            size_t level = height;
            while (level > 1)
            {
                auto* interior = static_cast<InteriorNode*>(node);

                path[level - 1] = interior;
                const size_t child = ChildIndex(index, level);
                node = interior->children[child].Load(sl::Acquire);

                if (node == nullptr)
                    break;
                level--;
            }

            if (level == 1)
            {
                if (!LeafVacant(static_cast<LeafNode*>(node)))
                {
                    Shrink(root);

                    return;
                }

                UnlinkNode(root, path, height, 1, index, node);
                level = 2;
            }

            for (; level <= height; level++)
            {
                InteriorNode* interior = path[level - 1];
                if (!InteriorVacant(interior))
                    break;
                UnlinkNode(root, path, height, level, index, interior);
            }

            Shrink(root);
        }

        static void UnlinkNode(sl::Atomic<uintptr_t>& root,
            InteriorNode** path, size_t height, size_t level, size_t index,
            void* node)
        {
            if (level == height)
                root.Store(0, sl::Release);
            else
            {
                InteriorNode* parent = path[level];
                const size_t child = ChildIndex(index, level + 1);

                parent->children[child].Store(nullptr, sl::Release);
            }

            Retire(node);
        }

        static void Shrink(sl::Atomic<uintptr_t>& root)
        {
            while (true)
            {
                const uintptr_t word = root.Load(sl::Acquire);
                const size_t height = HeightOf(word);
                if (height < 2)
                    return;

                auto* top = static_cast<InteriorNode*>(NodeOf(word));
                void* first = top->children[0].Load(sl::Acquire);
                if (first == nullptr)
                    return;

                for (size_t i = 1; i < InteriorFanout; i++)
                {
                    if (top->children[i].Load(sl::Relaxed) != nullptr)
                        return;
                }

                root.Store(Pack(first, height - 1), sl::Release);
                Retire(top);
            }
        }

        static Leaf* Next(size_t& index, const sl::Atomic<uintptr_t>& root,
            size_t from)
        {
            const uintptr_t word = root.Load(sl::Acquire);
            const size_t height = HeightOf(word);
            if (height == 0)
                return nullptr;

            size_t cursor = from;
            while (Fits(height, cursor))
            {
                void* node = NodeOf(word);
                size_t level = height;
                bool skipped = false;

                while (level > 1)
                {
                    auto* interior = static_cast<InteriorNode*>(node);
                    const size_t child = ChildIndex(cursor, level);
                    node = interior->children[child].Load(sl::Acquire);

                    if (node == nullptr)
                    {
                        const size_t span = static_cast<size_t>(1)
                            << BitsAt(level - 1);
                        cursor = (cursor & ~(span - 1)) + span;
                        skipped = true;
                        break;
                    }

                    level--;
                }
                if (skipped)
                {
                    if (cursor == 0)
                        return nullptr;
                    continue;
                }

                auto* leaf = static_cast<LeafNode*>(node);
                for (size_t i = ChildIndex(cursor, 1); i < LeafFanout; i++)
                {
                    if (Traits::Vacant(leaf->slots[i]))
                        continue;
                    index = (cursor & ~(LeafFanout - 1)) + i;

                    return &leaf->slots[i];
                }

                cursor = (cursor & ~(LeafFanout - 1)) + LeafFanout;
                if (cursor == 0)
                    return nullptr;
            }

            return nullptr;
        }

        static void Destroy(sl::Atomic<uintptr_t>& root)
        {
            const uintptr_t word = root.Load(sl::Acquire);
            root.Store(0, sl::Release);
            if (HeightOf(word) == 0)
                return;

            DestroyNode(NodeOf(word), HeightOf(word));
        }

        static void DestroyNode(void* node, size_t level)
        {
            if (level > 1)
            {
                auto* interior = static_cast<InteriorNode*>(node);

                for (size_t i = 0; i < InteriorFanout; i++)
                {
                    void* child = interior->children[i].Load(sl::Relaxed);
                    if (child != nullptr)
                        DestroyNode(child, level - 1);
                }
            }
            else
            {
                const auto result = LeafVacant(static_cast<LeafNode*>(node));
                NPK_ASSERT(result);
            }

            Retire(node);
        }
    };

    /* What the address bits of a leaf book entry point to:
     * aka how do we get a page to map from this thing.
     */
    enum class BookEntryType : uintptr_t
    {
        /* One of two things: if all address bits are 0, the entry is empty,
         * otherwise the bits from the virtual address of a `PageInfo` struct
         * that is the resident page.
         */
        Page = 0,

        /* Page is swapped out, address bits contain the swap handle.
         */
        Swap = 1,

        /* Page is shared by multiple books, ownership info is maintained in a
         * `struct AnonCell*` that the address bits point at.
         */
        Cell = 2,

        /* This entry is busy and someone is already doing something with it.
         * The address bits point at a `BookFill` structure that can be used to
         * synchronize on completion.
         */
        Busy = 3,
    };

    struct BookEntryTraits
    {
        static bool Vacant(const sl::Atomic<BookEntry>& slot)
        {
            return slot.Load(sl::Relaxed) == 0;
        }
    };

    using BookTrie = Private::Trie<sl::Atomic<BookEntry>, BookEntryTraits,
        BookTrieNodeBytes, TrieNodeTag>;

    /* Sync state for page-in on a book. The struct covers entries `first` to
     * `first + count` and is freed by EBR once its refcount is zero.
     */
    struct BookFill
    {
        EbrItem retire;
        sl::Atomic<size_t> refs;
        Condition done;
        size_t first;
        size_t count;
        SwapHandle handles[BookFillLimit];
    };
    SL_ASSERT_OFFSET(BookFill, retire, 0);

    struct AnonSharer
    {
        Book* book;
        size_t offset;
    };

    struct AnonSharerBlock
    {
        AnonSharerBlock* next;
        AnonSharer sharers[CellBlockSharers];
    };

    enum class BookFindResult : uint8_t
    {
        Empty,
        Page,
        Swapped,
        Filling,
    };

    /* Result of a lookup on a book, `result` determines which of
     * page/fill/handle are valid
     */
    struct BookLookup
    {
        union
        {
            /* A resident page, with its pin count incremented for the caller.
             */
            PageInfo* page;

            /* The fill operation tombstone for the entry, with a biased
             * refcount.
             */
            BookFill* fill;

            /* A snapshot of the swap handle, possible stale.
             */
            SwapHandle handle;
        };

        /* If non-null, this is the cell associated with the entry.
         */
        AnonCell* cell;

        /* Result type, determines which of page/fill/handle fields are active.
         */
        BookFindResult result;

        /* The cell had multiple sharers.
         */
        bool shared;
    };

    enum class BookBreak
    {
        UsedFresh,
        ReusedOld,
        TryAgain,
    };

    struct BookPromoteSpares
    {
        void* cells;
        AnonSharerBlock* blocks;
        void* nodes;
        size_t cellCount;
        size_t blockCount;
        size_t nodeCount;
    };

    //estimate of what `BookPromote` needs to complete when returning shortage.
    struct BookPromoteNeed
    {
        size_t cells;
        size_t blocks;
        size_t nodes;
    };

    //attempts to take a reference on a shared cell's book inside an rcu read
    //section: returns whether it could, false implies book is dying.
    using BookTryRefFunc = bool (*)(Book* book);

    //mirror to `BookTryRefFunc`, undoes the acquired ref on the book.
    using BookUnrefFunc = void (*)(Book* book);

    struct BookCellSnapshot
    {
        size_t sharerGeneration;
        size_t commitGeneration;
        uint32_t sharers;
    };

    enum class WritebackStatus
    {
        Published, //the page is now clean and holds the handle.
        Revoked, //io failed or page was dirtied, handle is freed.
        Released, //page should be freed and handle is freed.
    };

    /* Callback prototype: run per-page after a removal, at passive IPL with
     * the book's mutex still held in exclusive mode.
     * The page has no owner and no pins, and holds no additional resources.
     */
    using BookPageSink = void (*)(PageInfo* page, void* arg);

    //attempts to take `page` off of its live list: returns success, failure
    //implies someone else (the trimmer) is holding the page.
    using BookUntrack = bool (*)(PageInfo* page);

    //puts a page `BookUntrack` took back on its live list.
    using BookRetrack = void (*)(PageInfo* page);

    enum class SwapHandleState : uint8_t
    {
        Free,
        Writing, //writing in progress
        Resident, //bytes in memory, clean status
        Backed, //bytes not in memory
        Discarded, //bytes in memory, backing was dropped
    };

    struct SwapLocation
    {
        uint32_t store;
        uint32_t offset;
    };

    struct SwapHandleSlot
    {
        sl::Atomic<uint32_t> state;
        sl::Atomic<uint32_t> offset; //protected by the store's lock
    };

    enum class SwapRelocateVerdict
    {
        Skip, //in flight (writing), dont touch it.
        Discarded, //resident -> discarded, should free the old slot.
        Move, //data needs to be copied and then published to the SwapLocation.
    };

    /* Internal representation of a swap store location, encoded for brevity.
     */
    using SwapSlot = uint64_t;

    /* Descriptor handed to the swap mid-layer to describe a swap backend. All
     * fields must be filled in by the caller of `RegisterSwapStore()`.
     *
     * A swap store is a companion to a pager: pagers deal in pages that come
     * from a source, swap stores are for pages with no source (anon objects,
     * amaps).
     */
    struct SwapStoreDescriptor
    {
        /* Interface where read and write ops for this store should be sent.
         * The `offset` field of those IoPackets is in pages.
         * The `metadata` field contains buffers, each `HwPageMetadataSize()`
         * bytes in size, for pages being transferred. If the system has no per
         * page metadata this buffer will be null. The metadata storage location
         * is left to the backend.
         * For implementation convenience, a single packet will always ask for
         * pages in the same segment (i.e. it never crosses segment boundaries).
         */
        IoInterface* io;

        /* Human-readable string, has no observable effect besides "coolness".
         */
        sl::StringSpan name;

        /* Absolute priority of this store, lower is better (and implied to be
         * faster). 0 is an error.
         */
        size_t priority;

        /* Count of pages this store can hold. Should be a multiple of
         * `segmentPages`, otherwise slack capacity may be wasted.
         */
        size_t capacityPages;

        /* Count of pages per-segment, where a segment is a contiguous cluster
         * of pages in a store that are allocated/freed together.
         */
        size_t segmentPages;
    };

    /* Container for state of a swap operation. It wraps an `IoPacket` and is
     * therefore naturally async.
     */
    struct SwapOp
    {
        Iop* packet;
        SwapStore* store;
        TransferBuffer buffer;
        void* metadata; //`HwPageMetadataSize()` per page, or null.
        size_t pageCount;

        size_t reserveSlot; //whether this op came from a reserved slot.
        bool reserveMetadata; //whether metadata came from the reserve pool.

        uint32_t released; //pages released to the writeback, caller must free.

        SwapSlot slots[MaxSwapClusterPages]; //what is being moved by the op
        SwapHandle handles[MaxSwapClusterPages]; //one per slot
        size_t generations[MaxSwapClusterPages]; //one per handle
        PageInfo* pages[MaxSwapClusterPages]; //pages referenced by `buffer`.

        Condition done;
        WaitEntry wait;
    };

    enum class TrimPressure
    {
        None,
        Reclaim,
        LowLevel,
        MinLevel,
    };

    struct AnonVmSource : public VmSource
    {
        sl::RefCount refs;
        size_t length;
    };

    void RegisterExactPoolZone(HeapTag tag, size_t size, ZoneSharing sharing);

    SL_ALWAYS_INLINE
    BookEntryType GetBookEntryType(BookEntry entry)
    {
        const auto kind = (entry & BookEntryTypeMask) >> BookEntryTypeShift;

        return static_cast<BookEntryType>(kind);
    }

    SL_ALWAYS_INLINE
    bool BookEntryEmpty(BookEntry entry)
    {
        return (entry & ~(BookEntryLocked | BookEntryWaiters)) == 0;
    }

    SL_ALWAYS_INLINE
    PageInfo* BookEntryPage(BookEntry entry)
    {
        if (GetBookEntryType(entry) != BookEntryType::Page)
            return nullptr;

        return reinterpret_cast<PageInfo*>(entry & BookEntryAddrMask);
    }

    SL_ALWAYS_INLINE
    SwapHandle BookEntrySwap(BookEntry entry)
    {
        if (GetBookEntryType(entry) != BookEntryType::Swap)
            return NoSwapHandle;

        return static_cast<SwapHandle>(entry >> BookEntryAddrShift);
    }

    SL_ALWAYS_INLINE
    BookFill* BookEntryFill(BookEntry entry)
    {
        if (GetBookEntryType(entry) != BookEntryType::Busy)
            return nullptr;

        return reinterpret_cast<BookFill*>(entry & BookEntryAddrMask);
    }

    SL_ALWAYS_INLINE
    AnonCell* BookEntryCell(BookEntry entry)
    {
        if (GetBookEntryType(entry) != BookEntryType::Cell)
            return nullptr;

        return reinterpret_cast<AnonCell*>(entry & BookEntryAddrMask);
    }

    SL_ALWAYS_INLINE
    BookEntry MakeBookEntry(PageInfo* page)
    {
        return reinterpret_cast<BookEntry>(page);
    }

    SL_ALWAYS_INLINE
    BookEntry MakeBookEntry(SwapHandle handle)
    {
        const auto payload = static_cast<BookEntry>(handle);
        const auto kind = static_cast<BookEntry>(BookEntryType::Swap);

        return (payload << BookEntryAddrShift)
            | (kind << BookEntryTypeShift);
    }

    SL_ALWAYS_INLINE
    BookEntry MakeBookEntry(BookFill* fill)
    {
        const auto kind = static_cast<BookEntry>(BookEntryType::Busy);

        return reinterpret_cast<BookEntry>(fill)
            | (kind << BookEntryTypeShift);
    }

    SL_ALWAYS_INLINE
    BookEntry MakeBookEntry(AnonCell* cell)
    {
        const auto kind = static_cast<BookEntry>(BookEntryType::Cell);

        return reinterpret_cast<BookEntry>(cell)
            | (kind << BookEntryTypeShift);
    }

    /* Whether the page that `cell` owns, or `book` if cell is null, is backed
     * by the swap store.
     */
    SL_ALWAYS_INLINE
    bool BookOwnerSwapBacked(const Book* book, const AnonCell* cell)
    {
        if (cell != nullptr)
            return true;

        return book != nullptr && book->backing == BookBacking::Swap;
    }

    /* Returns whether the range described in bytes fits within one book.
     */
    SL_ALWAYS_INLINE
    bool BookBytesFit(uint64_t offset, uint64_t length)
    {
        constexpr uint64_t limit = static_cast<uint64_t>(BookPageLimit)
            << PfnShift();

        return offset <= limit && length <= limit - offset;
    }

    SL_ALWAYS_INLINE
    BookSpan MakeBookSpan(Book& book, size_t begin, size_t end)
    {
        NPK_ASSERT(begin <= end && end <= BookPageLimit);

        return { &book, static_cast<BookIndex>(begin),
            static_cast<BookIndex>(end) };
    }

    /* Acquire the lock of `slot` and returns the entry. Note the conditions
     * of setting the lock bit (described on the book struct): the mutex
     * must be held in either mode to set it on an empty entry, otherwise an
     * rcu read section is fine.
     * With `conditionalEmpty` set, gives up and returns zero if the slot is
     * empty instead: the only form a path holding no book mutex may use.
     */
    BookEntry LockBookEntry(sl::Atomic<BookEntry>& slot,
        bool conditionalEmpty = false);

    /* Requires the entry to be locked: publishes `value` to the slot and drops
     * the lock. The `value` arg must not have the lock or waiter bits set.
     */
    void UnlockBookEntry(sl::Atomic<BookEntry>& slot, BookEntry value);

    /* Returns the span of `book`'s entries that `link`, one of its links,
     * exposes. This is the view that a VmRange provides of a book.
     * Needs the mutex held in either mode.
     */
    BookSpan BookLinkSpan(Book& book, const BookToRangeLink& link);

    /* Links a book to a VmRange, the book's mutex must not be held.
     */
    void LinkLayer(Book& book, BookToRangeLink& link, VmRange* range);

    /* Unlinks a book and VmRange, the book's mutex must not be held.
     */
    void UnlinkLayer(Book& book, BookToRangeLink& link);

    /* Registers the interest of a page fault handler in the vm range for
     * `addr` in `space`. On success `*out` contains the range with the fault's
     * interest flagged.
     * Must be called at passive IPL.
     */
    NpkStatus BeginFaultInRange(VmRange** out, VmSpace& space,
        uintptr_t addr);

    /* Marks the end of a page fault in `range`, undoes `BeginFaultInRange()`.
     */
    void EndFaultInRange(VmRange& range);

    /* Waits for a clone operation on `space` to clear the space's fault gate.
     */
    void WaitForFaultGateOfSpace(VmSpace& space);

    /* Initializes `book` in-place.
     */
    void ResetBook(Book& book, BookKind kind, BookBacking backing);

    void RegisterBookZones();

    /* Begins releasing resources of a book: all entries must be empty and it
     * must not be linked to any ranges.
     */
    void FinishBook(Book& book);

    /* Sugar function to get the owning book of `page`, should be called inside
     * an RCU read section. If the book's mutex isn't held the page can freely
     * remove from it's ownership.
     */
    Book* BookOwnerOf(PageInfo* page);

    /* Attempts to add a freshly (zeroed) page to `book`, at `offset`. Offset is
     * counted in pages. The book's mutex must not be held.
     * Returns success or `Exists` if the entry was already filled.
     */
    NpkStatus BookPopulate(Book& book, size_t offset, PageInfo* fresh);

    /* Attempts to lookup whaever is at `offset` of `book`, if something valid
     * the backing page has it's pin count incremented before being returned.
     * If `write` is set and the page is a **non-shared** cell (i.e. a cell with
     * share count of 1, or any anything else with a resident page) the page is
     * flagged as dirty, which must precede any writable mapping.
     * In all cases the resident page has it's pin count incremented.
     *
     * For shared cells the page should only be mapped readonly until the cell
     * is broken (`BreakCowOnBookCell()`).
     *
     * No interaction with the book's lock, must be at passive IPL.
     */
    BookLookup BookLookupPin(Book& book, size_t offset, bool write);

    /* Does `offset` in `book` have a valid entry.
     */
    bool BookHasEntry(Book& book, size_t offset);

    /* Marks `page` dirty. The `book` argument should be the owning book, or
     * `nullptr` if the page is detached and about to be freed.
     */
    void BookMarkWritten(Book* book, PageInfo* page);

    /* Converts the caller's pin of `page` into the mapping pin, or drops the
     * pin if already flagged as mapped. Must be called *after* mapping is live.
     */
    void BookCommit(Book& book, PageInfo* page);

    /* Same as `BookCommit()`, but for a caller which already holds the book's
     * mutex shared.
     */
    void BookCommitLocked(Book& book, PageInfo* page);

    /* Drops a caller's pin on `page`.
     */
    void BookUnpin(PageInfo* page);

    /* Claims as many pages as it can from the start of `span`. On success the
     * handles of `fill` are populated one per claimed page. The caller should
     * eventually call `EndSwapIn()` on the same fill if success is returned.
     * If `NotFound` is returned, the span's entries were not found as paged
     * out during this call (caller should look them up again).
     */
    NpkStatus BeginSwapIn(BookFill** out, BookSpan span);

    /* For each bit set in `read`, the corresponding entry in `pages` is
     * published in the book offset by `fill.first`. Entries with cleared bits
     * in `read` gets its handle back.
     * Published pages hold their handle still and have a clean status.
     * The main page (`pages[0]`) has an additional pin for the caller, other 
     * pages do not and are given `ReadAhead` flags.
     * Unpublished pages are freed by this function.
     * This function wakes any waiters on the fill struct.
     *
     * Returns a bitmask of the published pages (set = published).
     */
    uint32_t EndSwapIn(bool& held, Book& book, BookFill* fill,
        sl::Span<PageInfo*> pages, uint32_t read);

    /* Allocates a new `struct BookFill` and places it as a claim on slots
     * `span`. Slots are acquired and linked to the fill struct starting at
     * `span.begin + mainIndex`, so low system memory only limits how much we
     * can bring it at once, rather than running out of resources by the
     * time we get to `mainIndex`.
     *
     * The `fill.first` and `fill.count` fields are the successfully claimed
     * range, and it's allowed to cover less than requested.
     *
     * Returns the result for claiming slot `span.begin + mainIndex`.
     */
    NpkStatus BookBeginFill(BookFill** out, BookSpan span, size_t mainIndex);

    /* Completes a fill operation and publishes any pages in `pages` flagged as
     * `Filled`. Pages without this flag have their book entries released and
     * unclaimed, and the page itself is freed. The `ahead` arg is a bitmap for
     * which pages should be published as readahead.
     * Callers may hold the book's mutex shared.
     */
    uint32_t BookEndFill(Book& book, BookFill* fill,
        sl::Span<PageInfo*> pages, uint32_t ahead);

    /* Waits for the fill operation to finish, then release the reference to
     * `fill` that `BookLookupPin()` added.
     */
    void BookWaitFill(BookFill* fill);

    /* Similar to `WaitFill()` but without waiting. Drops the fill's reference
     * and returns.
     */
    void BookLeaveFill(BookFill* fill);

    /* Adjust readahead feedback that `page` (marked as readahead) was accessed.
     * Feeds into readahead score determination for a book.
     */
    void BookNoteReadaheadUse(PageInfo* page);

    /* Scale of 0-255, how effective readahead guesses for this book have been.
     */
    size_t BookReadaheadScore(const Book& book);

    /* Returns the number of pages swap-in should attempt for book:index,
     * with a limit of `max`.
     */
    size_t GetSwapInWindow(Book& book, size_t index, size_t max);

    /* Attempts to take a reference on `cell`, called inside an rcu read
     * section. Returns whether ref was acquired or not.
     */
    bool BookTryRefCell(AnonCell* cell);

    /* Drops a ref to a cell previously acquired through `BookTryRefCell()`.
     */
    void BookUnrefCell(AnonCell* cell);

    /* Breaks copy-on-write for `offset` into `book`, which is currently managed
     * by `cell`. On `ReusedOld` the book was the last sharer, and this also
     * tries to end the cell with `BookTryUnpromote()`.
     */
    BookBreak BreakCowOnBookCell(Book& book, size_t offset, AnonCell* cell,
        PageInfo* old, PageInfo* fresh);

    /* Like BeginSwapIn() but for a cell.
     */
    NpkStatus BeginCellSwapIn(BookFill** out, AnonCell* cell);

    /* Similar to `EndPageIn()` but for a single cell. The page is publishes
     * with no additional reference for the caller.
     */
    bool EndCellSwapIn(AnonCell* cell, BookFill* fill, PageInfo* page,
        bool read);

    /* Promotes the entries of `from` to `to`, where entry `i` becomes
     * `i - first`. Pages and handles become cells shared by both books,
     * existing cells gain a ref. `from.begin` advances past what is done.
     * Both books must be held exclusively, and `to` must be unreachable
     * besides this function.
     *
     * A result of `Shortage` populates `need` with what the caller should
     * allocate before trying, `Pending` populates `fill` for the caller to wait
     * on.
     */
    NpkStatus BookPromote(BookSpan& from, size_t first, Book& to,
        BookPromoteSpares& spares, BookPromoteNeed& need, BookFill** fill);

    NpkStatus BookFillPromoteSpares(BookPromoteSpares& spares,
        const BookPromoteNeed& need);
    void BookDrainPromoteSpares(BookPromoteSpares& spares);

    bool BookCellBeginSweep(BookCellSnapshot& out, AnonCell* cell,
        PageInfo* page);
    bool BookCellSharer(AnonSharer& out, AnonCell* cell,
        const BookCellSnapshot& snap, size_t index, BookTryRefFunc hold);
    bool BookCellEndSweep(AnonCell* cell, PageInfo* page,
        const BookCellSnapshot& snap, bool dirtied, bool unmapped);

    /* If a cell only has one sharer this function moves the cell's content
     * to the book's entry and releases the cell.
     * Involves a try-lock so may fail spuriously.
     */
    bool BookUnpromote(AnonCell* cell, PageInfo* page, BookTryRefFunc hold,
        BookUnrefFunc drop);

    /* As `BookUnpromote()`, for a caller that is the sharer itself: `book`
     * names `cell` at `offset`, and the caller keeps both alive (a reference
     * on the cell, and its own on the book). Best effort, a try-lock of the
     * book's mutex; false if anything changed or the mutex was busy. Holding
     * no book mutex, at passive.
     */
    bool BookTryUnpromote(Book& book, size_t offset, AnonCell* cell,
        PageInfo* page);

    /* Settles what a sweep of mappings for `page` found, `dirtied` is the
     * dirty status to fold in, if `forget` is set the mapping pin is cleared.
     * Must be called with the book mutex held in exclusive mode.
     */
    void BookSettleSweep(Book& book, PageInfo* page, bool dirtied,
        bool forget);

    /* No locks needed, page must be unpinned, dirty and not already busy.
     * Returns success.
     */
    bool ClaimPageForWriteback(PageInfo* page);

    /* Completes a writeback claim for a page that was started with
     * `ClaimPageForWriteback()`, whether or not it succeeded.
     */
    WritebackStatus CompletePageWriteback(PageInfo* page, SwapHandle handle,
        bool success);

    /* Must hold the book's mutex in exclusive mode. This function removes
     * the entries of `span`, calling `sink` on each page (see that type for
     * its exact environment).
     */
    void BookRemoveRange(BookSpan span, BookPageSink sink, void* arg);

    /* Unlinks `link` from `book`, releases every page covered by `link` that no
     * other link covers, as `BookRemoveRange()` does. Caller must not hold the
     * book lock in either mode.
     */
    void BookDetachRange(Book& book, BookToRangeLink& link, BookPageSink sink,
        void* arg);

    /* Empties the entry at `offset`. If it held a page, `out` is set to that
     * page, otherwise `out` is set to null. A swap handle in the entry is
     * freed and a fill in progress loses its claim on the entry.
     * Returns false and leaves the entry as it was if the page is in use:
     * either `Untrack` failed, or the page has a transient pin (in this case
     * `Retrack` is called to undo `Untrack`).
     * Must be called at passive, without holding the book's mutex. Only for
     * books that never contain cells: those of sources and the paged pool.
     */
    bool BookTakePage(PageInfo** out, Book& book, size_t offset,
        BookUntrack Untrack, BookRetrack Retrack);

    /* Must hold the book's mutex exclusive.
     */
    void BookLinkRange(Book& book, BookToRangeLink& link);

    /* Must hold the book's mutex exclusive.
     */
    void BookUnlinkRange(Book& book, BookToRangeLink& link);

    /* Finds the first run of indices in `within` that no linked range
     * covers. Returns false if there is none, and `out` is untouched.
     * Must hold the book's mutex exclusive.
     */
    bool BookNextUncovered(BookSpan& out, BookSpan within);

    /* Returns whether any link other than `except` covers an index of
     * `span`. Caller must hold the book's mutex in either mode.
     */
    bool BookOverlapped(BookSpan span, const BookToRangeLink* except);

    void InitSwapHandles();

    /* Attempts to allocate a run of `count` handles. The returned handles are
     * in a `Writing` state with no location associated. The `count` is at most
     * `SwapHandleRunLimit`, and this function must be called at passive IPL.
     */
    NpkStatus AllocSwapHandles(SwapHandle& first, size_t count);

    /* Frees a handle and clears its binding. Note this is limited to the handle
     * side of things only, this doesn't interact with what the handle
     * referenced (the swap location and data in the swap store itself).
     * Must be called at passive IPL with the store's lock held.
     */
    NpkStatus FreeSwapHandle(SwapHandle handle);

    /* Attempts to change `handle` from one state to another (`from` -> `to`).
     * If the generation changes during the transition, it retries. Other
     * changes are reported as failure. Note that neither state may be `Free`.
     * Can be called at DPC IPL and below, including inside of rcu sections.
     * Requires no owner store locks.
     */
    bool TransitionSwapHandle(SwapHandle handle, SwapHandleState from,
        SwapHandleState to);

    /* Returns a snapshot of `handle`'s state, and optionally its generation
     * if `generation` is non-null.
     */
    SwapHandleState SnapshotHandleState(size_t* generation, SwapHandle handle);

    /* Attempts to return (via `store`) the store currently containing `handle`.
     * Performed locklessly, so the value here is best effort and should be
     * re-checked under the store's lock.
     */
    bool TryGetSwapLocationHint(uint32_t& store, SwapHandle handle);

    /* Returns the location and generation currently bound to `handle`.
     * Caller must hold the lock of the store indicated by `store`, and the
     * location must be within `store`.
     * Returns if handle was valid and points into `store`.
     */
    bool TryGetSwapLocation(SwapLocation& out, size_t& generation,
        SwapHandle handle, uint32_t store);

    /* Binds `handle` to `where`, caller must hold the store lock for `where`.
     * The location's generation is bumped and its state untouched.
     */
    void BindSwapLocation(SwapHandle handle, const SwapLocation& where);

    /* Must hold the store lock of `handle`.
     * Returns whether a handle can be relocated or not, and prepares a resident
     * handle by setting its state to discarded.
     */
    SwapRelocateVerdict ScanHandleForRelocation(SwapHandle handle);

    /* Tries to bind `handle` to `to`, only if it is still bound to `from`.
     * Must hold the lock of any stores involved, and `from` must not be
     * re-bound while this function runs. If the bind fails, `to` is unused and
     * must be freed by the caller.
     * Returns success or not.
     */
    bool PublishRelocatedHandle(SwapHandle handle, const SwapLocation& from,
        const SwapLocation& to);

    /* Frees and releases resources associated with the swap handle (its
     * referenced location) and then frees the handle.
     * Must be called at passive IPL without the store's lock held.
     */
    NpkStatus CleanupAndFreeSwapHandle(SwapHandle handle);

    /* Reads the swap config, once at boot: must be called before any store
     * registers.
     */
    void InitSwapStores();

    /* Attempts to create a new swap store backend from `desc`. If successful an
     * opaque pointer to the store is placed in `*out`, otherwise `*out` is
     * unchanged.
     *
     * *Currently* a store cannot be unregistered, this is a one-way trip.
     */
    NpkStatus RegisterSwapStore(SwapStore** out,
        const SwapStoreDescriptor& desc);

    /* Whether swapping is available at all: requires a registered swap backend
     * and the mechanism enabled in the kernel config store (the default).
     */
    bool SwapAvailable();

    /* Returns the largest cluster size currently available. Limit is derived
     * from attached stores. Always > 0 and <= MaxSwapClusterPages.
     */
    size_t GetSwapClusterLimit();

    /* Starts writing out the longest run of `pages` that can be claimed. Each
     * page must be valid, but not all may be consumed by a single write op.
     * Use `GetSwapOpPageCount()` to determine how many pages were claimed.
     *
     * The caller of this function must ensure `EndSwapWrite()` is eventually
     * called on `op`for a `Success` or `Pending` status. On other statuses
     * the end function mustn't be called.
     *
     * The swap weight is advisory, and indicates how soon the caller expects to
     * want the pages read back.
     */
    NpkStatus BeginSwapWrite(SwapOp& op, sl::Span<PageInfo*> pages,
        SwapWeight weight);

    /* Returns how many pages a started op covers.
     */
    size_t GetSwapOpPageCount(const SwapOp& op);

    /* Inspects `op` after calling `EndSwapWrite()` or after it failed to start.
     * Returns whether the page at `index` was released and should be freed by
     * the caller.
     */
    bool IsSwapOpReleased(const SwapOp& op, size_t index);

    /* Ends a write op. Each page claimed by `BeginSwapWrite()` has its handle
     * processed (published if page is still clean, freed if dirtied in the
     * meantime).
     */
    NpkStatus EndSwapWrite(SwapOp& op);

    /* Begins reading the longest consecutive prefix of `handles` into `pages`.
     * The length used is available via `GetSwapOpPageCount()`.
     * Handles must be held by a book's tombstone.
     * Returns `Success` or `Pending` if the op started successfully, and a call
     * to `EndSwapRead()` is owed. Other return values indicate an error.
     */
    NpkStatus BeginSwapRead(SwapOp& op, sl::Span<const SwapHandle> handles,
        sl::Span<PageInfo*> pages);

    /* Ends a read op. Ensures each page was read from it's latest handle
     * (and therefore the page holds current data), that each page's metadata
     * is restored.
     */
    NpkStatus EndSwapRead(SwapOp& op);

    /* Attempts to relocate one segment of `store`, `moved` is set to how many
     * pages were moved regardless of the returned status.
     */
    NpkStatus RelocateSwapSegment(size_t& moved, SwapStore& store);

    /* Attempts a relocation pass on any registered stores, `moved` is the
     * accumulated page count of all relocations.
     * Returns the first failure, or success if all stores were happy.
     */
    NpkStatus RelocateSwapStores(size_t& moved);

    LiveListHead& GetLiveListHead(SystemDomain& dom, LiveList which);
    //NOTE: assumes `dom.liveLists.lock` is held
    void LiveListLink(SystemDomain& dom, LiveList which, PageInfo* page);
    //NOTE: assumes `dom.liveLists.lock` is held
    void LiveListUnlink(SystemDomain& dom, PageInfo* page);

    SL_ALWAYS_INLINE
    LiveList IdToLiveList(uint8_t num)
    {
        return static_cast<LiveList>(num - 1);
    }

    SL_ALWAYS_INLINE
    uint8_t LiveListToId(LiveList list)
    {
        return static_cast<uint8_t>((size_t)list + 1);
    }

    SL_ALWAYS_INLINE
    bool IsOnLiveList(uint8_t id)
    {
        return id != 0 && id <= (uint8_t)LiveList::Count;
    }

    //NOTE: assumes `dom.liveLists.lock` is held.
    void IsolateFromLiveList(SystemDomain& dom, PageInfo* page);

    //NOTE: assumes `dom.liveLists.lock` is held. Places the page on `which`
    //unless it's been doomed. Returns success of placing on list.
    bool ReturnToLiveList(SystemDomain& dom, LiveList which, PageInfo* page);

    //NOTE: assumes `dom.liveLists.lock` is held, called on isolated and
    //non-doomed pages held by the trimmer.
    void ForgetLiveList(PageInfo* page);

    NpkStatus CreateAmap(Amap** map);

    /* Attempts to acquire a refernce to an amap that embeds `book`. Called in
     * an rcu read section (or something else that keeps the amap alive).
     * Returns whether the ref bump succeeded or not.
     */
    bool AmapTryRefBook(Book* book);

    /* Drops a reference obtained via `AmapTryRefBook()`.
     */
    void AmapUnrefBook(Book* book);

    VmSource* AnonSourceAttach(size_t size);
    VmSource* NamedSourceAttach(NsObject& obj);
    VmSource* ModuleSourceAttach();
    //VmSource* DeviceSourceAttach(); TODO: revisit after driver subsystem

    bool ModuleSourceAvailable();
    NpkStatus InitModuleSource(uint64_t seed, size_t failPercent,
        size_t maxDelayUs);
    NpkStatus InitStackCaches();

    /* Backend of `FreeKenrelStack()`, `keepPerCpu` is the float count.
     * Returns number of stacks freed.
     */
    size_t TrimKernelStackCaches(size_t keepPerCpu, sl::TimeCount timeout);

    /* Publishes a newly resident page for tracking purposes (on the active
     * lists). Cannot hold page's owner lock when calling.
     */
    void TrackPage(PageInfo* page);

    /* Takes a page off its live list, returns success. No page owner lock
     * required.
     */
    bool UntrackIfListed(PageInfo* page);

    void ReleaseRemovedPage(PageInfo* page, void* arg);

    /* Empties the book and retires it, `freeNow` is the retire callback.
     * No ranges may be attached to `src`.
     */
    void DestroySource(VmSource& src, EbrCallback freeNow);

    /* Attempts to page-in `book:index` of a swap backed book, `count` is the
     * readahead limit. If successful, `*out` is pinned.
     */
    NpkStatus SwapInBookEntry(PageInfo** out, Book& book, size_t index,
        size_t count);

    /* Attempts to pin `out.Size()` pages from `src:base`. The return value
     * represents `mainIndex`, which is an offset from `base`, and on failure
     * nothing is pinned, on success at least the main page is pinned.
     * Non-resident pages are read in from backing storage if possible,
     * if PagerFlag::Write is passed the page is marked as written.
     * No locks of `src` required by caller.
     */
    NpkStatus SourcePinCluster(VmSource& src, sl::Span<PageInfo*> out,
        size_t base, size_t mainIndex, PagerFlags flags);

    size_t GetReadaheadWindowFor(Book& book, size_t index);
    size_t GetClusterInPageCount();
    size_t GetReadaheadPageCount();

    /* Helper function for partial zeroing, `from` is a byte offset into the
     * `page`. Must be called at DPC IPL or below.
     */
    void ZeroPageFrom(PageInfo* page, size_t from);

    void BeginMappingRemovals(VmRange& range);
    void EndMappingRemovals(VmRange& range);
    NpkStatus SettleMappedPage(Paddr paddr, bool dirtied);

    /* Runs once pass of page trimming, exposed here for testing purposes only.
     */
    size_t TrimOnce(size_t batch, bool ignoreRefs = false,
        bool exactRefs = false, TrimPressure pressure = TrimPressure::Reclaim);
}

namespace Npk
{
    /* Represents a page shared by multiple books, `entry` holds what the book's
     * entry field would hold.
     * The lock bit of the cell's entry should be surrounded by the lock bit
     * of the book's entry. The cell's lock bit protects generation counts and
     * sharer linkage.
     */
    struct AnonCell
    {
        EbrItem retire;
        sl::Atomic<Private::BookEntry> word;
        sl::Atomic<size_t> refs;
        size_t sharerGeneration; //bumped when a sharer joins/leaves
        size_t commitGeneration; //bumped when `entry`'s type changes.
        Private::AnonSharer inlineSharers[Private::CellInlineSharers];
        Private::AnonSharerBlock* moreSharers;
        uint32_t sharerCount;
    };
    static_assert(offsetof(AnonCell, retire) == 0);

    NpkStatus SpaceLookupLocked(VmRange** found, VmSpace& space, uintptr_t addr,
        size_t length);
}
