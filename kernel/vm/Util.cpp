#include <private/Vm.hpp>
#include <lib/PlacementNew.hpp>

namespace Npk::Private
{
    static void FreeAmapNow(EbrItem* item)
    {
        auto* map = reinterpret_cast<Amap*>(item);

        PoolFreeWired(map, sizeof(Amap), AmapTag);
    }

    static void UnpinAll(sl::Span<PageInfo*> pages)
    {
        for (size_t i = 0; i < pages.Size(); i++)
        {
            if (pages[i] == nullptr)
                continue;

            BookUnpin(pages[i]);
            pages[i] = nullptr;
        }
    }

    void ZeroPageFrom(PageInfo* page, size_t from)
    {
        const auto prevIpl = EnsureIpl(Ipl::Dpc);

        auto access = AccessPage(page);
        NPK_ASSERT(access.Valid());

        sl::MemSet(static_cast<uint8_t*>(access.vaddr) + from, 0,
            PageSize() - from);

        DestroyPageAccess(&access);
        RestoreIpl(prevIpl);
    }

    static void EmptyAndRetireBook(Book& book, EbrCallback freeNow)
    {
        NPK_ASSERT(book.ranges.Empty());

        auto result = AcquireSxMutexExclusive(&book.mutex, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(result == NpkStatus::Success);

        BookRemoveRange(MakeBookSpan(book, 0, BookPageLimit),
            ReleaseRemovedPage, nullptr);
        ReleaseSxMutexExclusive(&book.mutex);

        FinishBook(book);
        book.retire.callback = freeNow;
        result = RcuCall(&book.retire);
        NPK_ASSERT(result == NpkStatus::Success);
    }

    //NOTE: must hold owning book's lock in exclusive mode.
    static bool UntrackForDrop(PageInfo* page)
    {
        if (PageHasFlag(page, PageVmFlag::Mapped))
            return false;

        return UntrackIfListed(page);
    }

    static NpkStatus PinCluster(VmSource& src, sl::Span<PageInfo*> out,
        size_t base, size_t mainIndex, PagerFlags flags)
    {
        NPK_ASSERT(out.Size() != 0 && out.Size() <= MaxSourceClusterPages);
        NPK_ASSERT(mainIndex < out.Size());

        const size_t count = out.Size();
        auto& book = src.book;

        while (true)
        {
            const auto extent = GetSourceSize(&src);
            uint64_t limit = static_cast<uint64_t>(-1);

            if (extent.bounded)
                limit = PageCountFor(extent.size);
            if (base + mainIndex >= limit)
                return NpkStatus::BadVaddr;

            bool wanted[MaxSourceClusterPages] {};
            BookFill* theirs = nullptr;
            bool swapped = false;

            //first pass, extract what the book has for each wanted page.
            for (size_t i = 0; i < count; i++)
            {
                out[i] = nullptr;

                if (base + i >= limit)
                    continue;
                if (i != mainIndex && BookHasEntry(book, base + i))
                    continue;

                const auto found = BookLookupPin(book, base + i, false);
                const auto kind = found.result;

                if (kind == BookFindResult::Page)
                    out[i] = found.page;
                else if (kind == BookFindResult::Empty)
                    wanted[i] = true;
                else if (kind == BookFindResult::Filling && i == mainIndex)
                    theirs = found.fill;
                else if (kind == BookFindResult::Filling)
                    BookLeaveFill(found.fill); //read-ahead: never wait on it
                else if (kind == BookFindResult::Swapped && i == mainIndex)
                    swapped = true;
            }

            if (swapped)
            {
                //main page is swapped out, read it in.

                UnpinAll(out);

                PageInfo* page;
                const auto result = SwapInBookEntry(&page, book,
                    base + mainIndex,
                    GetReadaheadWindowFor(book, base + mainIndex));
                if (result == NpkStatus::Retry)
                    continue;
                if (result != NpkStatus::Success)
                    return result;

                out[mainIndex] = page;

                return NpkStatus::Success;
            }

            if (theirs != nullptr)
            {
                UnpinAll(out);
                BookWaitFill(theirs);
                continue;
            }

            //determine the run (start, count) of pages to read in.
            const bool needMain = wanted[mainIndex];
            size_t start = mainIndex;
            if (needMain)
            {
                while (start > 0 && wanted[start - 1])
                    start--;
            }
            else
            {
                start = mainIndex + 1;
                while (start < count && !wanted[start])
                    start++;
                if (start == count)
                    return NpkStatus::Success;
            }

            BookFill* fill;
            size_t fillMain = 0;
            if (needMain)
                fillMain = mainIndex - start;

            size_t claimable = count - start;
            if (limit - (base + start) < claimable)
                claimable = static_cast<size_t>(limit - (base + start));
            claimable = sl::Min<size_t>(claimable, BookPageLimit
                - (base + start));

            if (claimable == 0)
                return NpkStatus::Success;
            const auto claim = MakeBookSpan(book, base + start,
                base + start + claimable);

            //claim the run within the book, signal our intent to others.
            auto result = BookBeginFill(&fill, claim, fillMain);
            if (result != NpkStatus::Success && !needMain)
                return NpkStatus::Success;
            if (result == NpkStatus::Exists)
            {
                UnpinAll(out);
                continue;
            }
            if (result != NpkStatus::Success)
            {
                UnpinAll(out);

                return result;
            }

            //at this point the claim promises to hold the main entry,
            //but the cluster we asked for may have been truncated either side
            //depending on what was available.
            start = fill->first - base;
            const size_t claimed = fill->count;

            PageInfo* got[MaxSourceClusterPages] {};
            PageInfo* span[MaxSourceClusterPages] {};

            bool shortage = false;
            for (size_t i = 0; i < claimed; i++)
            {
                got[i] = AllocPage(true);

                if (got[i] != nullptr)
                    PageClearFlag(got[i], PageVmFlag::Filled);
                else if (start + i == mainIndex)
                    shortage = true;

                span[start + i] = got[i];
            }

            bool needGet = false;
            bool mainZeroed = false;
            for (size_t i = 0; i < claimed && !shortage; i++)
            {
                if (got[i] == nullptr)
                    continue;

                const uint64_t at = (base + start + i) << PfnShift();
                if (extent.bounded && at >= extent.initializedSize)
                {
                    PageSetFlag(got[i], PageVmFlag::Filled);
                    span[start + i] = nullptr;

                    if (start + i == mainIndex)
                        mainZeroed = true;
                    continue;
                }

                needGet = true;
            }

            NpkStatus pagerResult = NpkStatus::Shortage;
            if (!shortage && needGet)
            {
                pagerResult = src.ops->Get(&src, { span, count }, base,
                    mainIndex, nullptr, flags);
            }
            if (!shortage && (mainZeroed || !needGet))
                pagerResult = NpkStatus::Success;

            //the initialized size can split a page, so we zero the part of
            //that page that is beyond the source's initialized size.
            for (size_t i = 0; i < claimed && !shortage && extent.bounded; i++)
            {
                if (got[i] == nullptr || span[start + i] == nullptr
                    || !PageHasFlag(got[i], PageVmFlag::Filled))
                    continue;

                const uint64_t at = (base + start + i) << PfnShift();
                if (extent.initializedSize > at
                    && extent.initializedSize - at < PageSize())
                    ZeroPageFrom(got[i], extent.initializedSize - at);
            }

            bool mainFilled = false;
            if (!shortage && needMain)
            {
                auto* main = got[mainIndex - start];
                mainFilled = PageHasFlag(main, PageVmFlag::Filled);
            }

            //create the bitmap of which pages were filled in as readahead,
            //so that they can be marked as such.
            static_assert(BookFillLimit < 32);

            uint32_t ahead = (1u << claimed) - 1;
            if (needMain)
                ahead &= ~(1u << (mainIndex - start));
            const uint32_t published = BookEndFill(book, fill,
                { got, claimed }, ahead);

            for (size_t i = 0; i < claimed; i++)
            {
                if ((published & (1u << i)) == 0)
                    continue;

                TrackPage(got[i]);
                out[start + i] = got[i];
            }

            if (out[mainIndex] != nullptr)
                return NpkStatus::Success;

            UnpinAll(out);

            if (mainFilled)
                continue;
            if (pagerResult == NpkStatus::Success)
                return NpkStatus::Shortage;

            return pagerResult;
        }
    }

    void RegisterExactPoolZone(HeapTag tag, size_t size, ZoneSharing sharing)
    {
        PoolZoneDesc desc {};

        desc.tag = tag;
        desc.objectSize = size;
        desc.wired = true;
        desc.flags = PoolZoneFlag::ExactSize;
        if (sharing == ZoneSharing::CpuShared)
            desc.flags.Set(PoolZoneFlag::CpuShared);

        const auto result = RegisterPoolZone(desc);
        NPK_ASSERT(result == NpkStatus::Success);
    }

    void* AllocTrieNode(size_t size, HeapTag tag)
    {
        void* node = PoolAllocWired(size, tag);
        if (node == nullptr)
            return nullptr;

        const auto addr = reinterpret_cast<uintptr_t>(node);
        NPK_ASSERT((addr & TrieHeightMask) == 0);

        return node;
    }

    void FreeTrieNode(void* node, size_t size, HeapTag tag)
    {
        PoolFreeWired(node, size, tag);
    }

    void RetireTrieNode(void* node, EbrCallback freeNow)
    {
        auto* item = static_cast<EbrItem*>(node);
        item->callback = freeNow;

        const auto result = RcuCall(item);
        NPK_ASSERT(result == NpkStatus::Success);
    }

    LiveListHead& GetLiveListHead(SystemDomain& dom, LiveList which)
    {
        NPK_ASSERT(which != LiveList::Count);

        const auto index = static_cast<size_t>(which);

        return dom.liveLists.heads[index];
    }

    void LiveListLink(SystemDomain& dom, LiveList which, PageInfo* page)
    {
        NPK_ASSERT(page->liveList == 0);

        auto& head = GetLiveListHead(dom, which);
        const auto success = head.pages.PushBack(page);
        NPK_ASSERT(success);
        page->liveList = LiveListToId(which);
        head.length++;

        uint8_t age = PageAgeNone;
        if (which >= LiveList::Active0 && which <= LiveList::Active3)
        {
            const size_t gen = (size_t)which - (size_t)LiveList::Active0;
            age = static_cast<uint8_t>(gen);
        }
        page->age.Store(age, sl::Relaxed);
    }

    void LiveListUnlink(SystemDomain& dom, PageInfo* page)
    {
        NPK_ASSERT(IsOnLiveList(page->liveList));

        auto& head = GetLiveListHead(dom, IdToLiveList(page->liveList));
        NPK_ASSERT(head.length > 0);

        const bool success = head.pages.Remove(page);
        NPK_ASSERT(success);
        page->liveList = 0;
        head.length--;
    }

    void IsolateFromLiveList(SystemDomain& dom, PageInfo* page)
    {
        LiveListUnlink(dom, page);
        page->liveList = LiveListIsolated;
    }

    bool ReturnToLiveList(SystemDomain& dom, LiveList which, PageInfo* page)
    {
        if (page->liveList == LiveListDoomed)
        {
            page->liveList = 0;
            dom.liveLists.stats.Add(TrimStat::Doomed, 1);

            return false;
        }

        NPK_ASSERT(page->liveList == LiveListIsolated);
        page->liveList = 0;
        LiveListLink(dom, which, page);

        return true;
    }

    void ForgetLiveList(PageInfo* page)
    {
        NPK_ASSERT(page->liveList == LiveListIsolated);
        page->liveList = 0;
    }

    bool AmapTryRefBook(Book* book)
    {
        NPK_ASSERT(book->kind == BookKind::Amap);

        AmapRef held = reinterpret_cast<Amap*>(book);
        if (!held.Valid())
            return false;
        held.Disown();

        return true;
    }

    void AmapUnrefBook(Book* book)
    {
        auto held = AmapRef::Adopt(reinterpret_cast<Amap*>(book));

        held.Release();
    }

    NpkStatus CreateAmap(Amap** map)
    {
        if (map == nullptr)
            return NpkStatus::InvalidArg;

        void* ptr = PoolAllocWired(sizeof(Amap), AmapTag);
        if (ptr == nullptr)
            return NpkStatus::Shortage;

        auto* newMap = new(ptr) Amap {};
        ResetBook(newMap->book, BookKind::Amap, BookBacking::Swap);
        newMap->refcount = 1;
        *map = newMap;

        return NpkStatus::Success;
    }

    void TrackPage(PageInfo* page)
    {
        auto& dom = MySystemDomain();

        PageVmOwnerType type;
        void* owner = PageInfoGetVmOwner(type, page);
        NPK_ASSERT(owner != nullptr);

        LiveList to = LiveList::Active1;
        if (type == PageVmOwnerType::Book
            && static_cast<Book*>(owner)->kind == BookKind::Source)
            to = LiveList::Probation;

        auto result = AcquireMutex(&dom.liveLists.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(result == NpkStatus::Success);

        LiveListLink(dom, to, page);
        dom.liveLists.stats.Add(TrimStat::Tracked, 1);
        ReleaseMutex(&dom.liveLists.lock);
    }

    bool UntrackIfListed(PageInfo* page)
    {
        NPK_ASSERT(page != nullptr);

        auto& dom = MySystemDomain();

        auto result = AcquireMutex(&dom.liveLists.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(result == NpkStatus::Success);

        const bool listed = IsOnLiveList(page->liveList);
        if (listed)
        {
            LiveListUnlink(dom, page);
            dom.liveLists.stats.Add(TrimStat::Untracked, 1);
        }

        ReleaseMutex(&dom.liveLists.lock);

        return listed;
    }

    void ReleaseRemovedPage(PageInfo* page, void* arg)
    {
        (void)arg;

        NPK_ASSERT(page != nullptr);

        auto& dom = MySystemDomain();
        auto result = AcquireMutex(&dom.liveLists.lock, sl::NoTimeout,
            NPK_WAIT_LOCATION);
        NPK_ASSERT(result == NpkStatus::Success);

        bool shouldFree = true;
        if (IsOnLiveList(page->liveList))
        {
            LiveListUnlink(dom, page);
            dom.liveLists.stats.Add(TrimStat::Untracked, 1);
        }
        else if (page->liveList == LiveListIsolated)
        {
            page->liveList = LiveListDoomed;
            shouldFree = false;
        }
        else
            NPK_ASSERT(page->liveList == 0);

        ReleaseMutex(&dom.liveLists.lock);

        if (shouldFree)
            FreePage(page);
    }

    void DestroySource(VmSource& src, EbrCallback freeNow)
    {
        EmptyAndRetireBook(src.book, freeNow);
    }

    NpkStatus SwapInBookEntry(PageInfo** out, Book& book, size_t index,
        size_t count)
    {
        if (index >= BookPageLimit)
            return NpkStatus::InvalidArg;
        if (count == 0 || count > MaxSwapClusterPages)
            return NpkStatus::InvalidArg;

        count = sl::Min<size_t>(count, BookPageLimit - index);

        BookFill* fill;
        auto result = BeginSwapIn(&fill,
            MakeBookSpan(book, index, index + count));
        if (result == NpkStatus::NotFound)
            return NpkStatus::Retry;
        if (result != NpkStatus::Success)
            return result;

        PageInfo* pages[MaxSwapClusterPages] {};
        size_t allocated = 0;
        while (allocated < fill->count)
        {
            pages[allocated] = AllocPage(true);
            if (pages[allocated] == nullptr)
                break;
            allocated++;
        }

        uint32_t read = 0;
        result = NpkStatus::Shortage;
        if (allocated != 0)
        {
            SwapOp op {};
            const auto handles = sl::Span<const SwapHandle>(fill->handles,
                allocated);
            result = BeginSwapRead(op, handles, { pages, allocated });

            const size_t started = GetSwapOpPageCount(op);
            if (result == NpkStatus::Success || result == NpkStatus::Pending)
                result = EndSwapRead(op);
            if (result == NpkStatus::Success)
                read = (1u << started) - 1;
        }

        bool held;
        const size_t claimed = fill->count;
        const auto span = sl::Span<PageInfo*>(pages, claimed);
        const uint32_t published = EndSwapIn(held, book, fill, span, read);

        for (size_t i = 0; i < claimed; i++)
        {
            if ((published & (1u << i)) != 0)
                TrackPage(pages[i]);
        }

        if (!held)
            return NpkStatus::Retry;

        if (result == NpkStatus::NotFound)
        {
            Log("A swap-backed book page (%p:%zu) has a handle with no location"
                ": its contents are lost.", LogLevel::Error, &book, index);

            return NpkStatus::InternalError;
        }
        if (result != NpkStatus::Success)
            return result;

        //held and read, the main page was published.
        NPK_ASSERT((published & 1) != 0);
        *out = pages[0];

        return NpkStatus::Success;
    }

    NpkStatus SourcePinCluster(VmSource& src, sl::Span<PageInfo*> out,
        size_t base, size_t mainIndex, PagerFlags flags)
    {
        const auto result = PinCluster(src, out, base, mainIndex, flags);

        if (result != NpkStatus::Success)
            return result;

        const auto swapBacked = src.book.backing == BookBacking::Swap;
        if (flags.Has(PagerFlag::Write) && swapBacked)
            BookMarkWritten(&src.book, out[mainIndex]);

        return result;
    }

    void BeginMappingRemovals(VmRange& range)
    {
        if (range.source != nullptr)
            range.source->book.removalsInFlight.FetchAdd(1);
        if (range.amapRef.Valid())
            range.amapRef->book.removalsInFlight.FetchAdd(1);
    }

    void EndMappingRemovals(VmRange& range)
    {
        if (range.source != nullptr)
        {
            const size_t prev = range.source->book.removalsInFlight.FetchSub(1);
            NPK_ASSERT(prev != 0);
        }

        if (range.amapRef.Valid())
        {
            const size_t prev = range.amapRef->book.removalsInFlight.FetchSub(1);
            NPK_ASSERT(prev != 0);
        }
    }

    NpkStatus SettleMappedPage(Paddr paddr, bool dirtied)
    {
        if (IsZeroPage(paddr))
            return NpkStatus::Success;
        if (!PaddrHasPageInfo(paddr))
            return NpkStatus::Unsupported;
        if (!dirtied)
            return NpkStatus::Success;

        BookMarkWritten(nullptr, LookupPageInfo(paddr));

        return NpkStatus::Success;
    }

    void DestroyAmap(Amap* map)
    {
        NPK_ASSERT(map != nullptr);
        NPK_ASSERT(map->refcount == 0);

        EmptyAndRetireBook(map->book, FreeAmapNow);
    }
}

namespace Npk
{
    //TODO: reflow these into intent-based helpers over the pmap.
    NpkStatus SetKernelMap(uintptr_t vaddr, Paddr paddr, VmFlags flags)
    {
        MmuPermissions perms {};
        MmuCacheMode mode = MmuCacheMode::Default;

        if (flags.Has(VmFlag::Write))
            perms.Set(MmuPermission::Write);
        if (flags.Has(VmFlag::Fetch))
            perms.Set(MmuPermission::Fetch);
        if (flags.Has(VmFlag::Mmio))
            mode = MmuCacheMode::Mmio;

        MapBatchRange rangeStore[1];
        MapBatch batch {};
        ResetMapBatch(batch, HwKernelMap(), { rangeStore, 1 });

        auto result = HwMapAdd(batch, vaddr, paddr, perms, mode, true);

        HwMapUpdate(batch, false);
        FinishMapBatch(batch);

        return result;
    }

    NpkStatus ClearKernelMap(MapBatch& batch, Paddr* paddr, uintptr_t vaddr)
    {
        if (paddr != nullptr)
        {
            auto result = HwMapExtract(paddr, nullptr, nullptr,
                HwKernelMap(), vaddr);

            if (result != NpkStatus::Success)
                return result;
        }
        auto result = HwMapRemove(batch, vaddr, 1);

        return result;
    }

    NpkStatus SourcePagePin(PageInfo** out, VmSource* source, size_t index)
    {
        if (out == nullptr || source == nullptr)
            return NpkStatus::InvalidArg;
        if (source->ops->Get == nullptr)
            return NpkStatus::Unsupported;

        PageInfo* pages[1] = {};
        const auto result = Private::SourcePinCluster(*source, { pages, 1 },
            index, 0, {});

        if (result == NpkStatus::Success)
            *out = pages[0];

        return result;
    }

    void SourcePageUnpin(VmSource* source, PageInfo* page)
    {
        (void)source;

        Private::BookUnpin(page);
    }

    bool SourcePageResident(VmSource* source, size_t index)
    {
        using namespace Private;

        const auto found = BookLookupPin(source->book, index, false);

        if (found.result == Private::BookFindResult::Page)
        {
            Private::BookUnpin(found.page);
            return true;
        }

        if (found.result == Private::BookFindResult::Filling)
            BookWaitFill(found.fill);

        return false;
    }

    NpkStatus SourcePageDrop(VmSource* source, size_t index)
    {
        using namespace Private;

        if (source->book.removalsInFlight.Load(sl::Acquire) != 0)
            return NpkStatus::Busy;

        PageInfo* page;
        const bool taken = BookTakePage(&page, source->book, index,
            UntrackForDrop, TrackPage);
        if (!taken)
            return NpkStatus::Busy;

        if (page != nullptr)
            FreePage(page);

        return NpkStatus::Success;
    }
}
