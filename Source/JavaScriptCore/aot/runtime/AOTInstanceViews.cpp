/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTInstanceViews.h"

#if ENABLE(AOT)

#include "AOTBuiltinModules.h"
#include "AOTClassTable.h"
#include "AOTHeapCacheRegistry.h"
#include "AOTKeyOrderTable.h"
#include "AOTObjectModel.h"
#include "AOTObjectModelCaches.h"
#include "AOTPropertyCaches.h"
#include "AOTPropertyCachesStringKeys.h"
#include "AOTVMState.h"
#include "AbstractSlotVisitorInlines.h"
#include "JSCInlines.h"
#include "ThreadMemory.h"
#include "VMGroup.h"
#include <wtf/OSAllocator.h>
#include <wtf/PageBlock.h>

#if OS(WINDOWS)
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#if OS(DARWIN)
#include <mach/mach.h>
#include <mach/mach_vm.h>
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace AOT {

namespace {

// Offsets from the instance.
struct RegionOfInstance {
    size_t size() const { return end - begin; }
    uint8_t* in(Instance* instance) const { return reinterpret_cast<uint8_t*>(instance) + begin; }

    ptrdiff_t begin;
    ptrdiff_t end;
    bool isShared;
};

} // anonymous namespace

static Vector<RegionOfInstance, 5> regionsOfInstance(const ProgramTables& tables, size_t below, size_t above)
{
    static_assert(InstanceLayout::beginsAtPage(InstanceLayout::offsetOfTablesAboveInstance));
    InstanceSizes sizes = tables.instanceSizes;
    RELEASE_ASSERT(!tables.staticsClearedEachCollection().empty());

    Vector<RegionOfInstance, 5> regions;
    ptrdiff_t begin = -static_cast<ptrdiff_t>(below);
    auto addUpTo = [&](ptrdiff_t end, bool isShared) {
        RELEASE_ASSERT(begin <= end && InstanceLayout::beginsAtPage(end));
        if (begin != end)
            regions.append({ std::exchange(begin, end), end, isShared });
    };
    // The cards, and the statics without their caches.
    addUpTo(InstanceLayout::offsetOfStatics(sizes) + tables.staticsClearedEachCollection()[0].offset, true);
    addUpTo(InstanceLayout::offsetOfTablesAboveInstance, false);
    // The built-in cells and values, the string cells and the global bindings.
    addUpTo(InstanceLayout::offsetOfMethodTable(sizes), true);
    addUpTo(InstanceLayout::offsetOfSiteCaches(sizes), true);
    addUpTo(InstanceLayout::firstPageAt(above), false);
    return regions;
}

#if !OS(DARWIN)
#if OS(WINDOWS)
using FileOfSharedRegions = HANDLE;
#else
struct FileOfSharedRegions {
    // The program can close any descriptor, and get its number for another file.
    bool isOpen() const
    {
        struct stat status;
        return !fstat(descriptor, &status) && status.st_dev == device && status.st_ino == inode;
    }

    int descriptor { -1 };
    uint64_t device { 0 };
    uint64_t inode { 0 };
};
#endif

static Lock s_filesOfHomesLock;

static HashMap<Instance*, FileOfSharedRegions>& filesOfHomes() WTF_REQUIRES_LOCK(s_filesOfHomesLock)
{
    static NeverDestroyed<HashMap<Instance*, FileOfSharedRegions>> files;
    return files;
}
#endif

#if OS(WINDOWS)

static void unmapRegionsOfInstance(std::span<const RegionOfInstance>, Instance*);

static Instance* tryMapRegionsOfInstance(std::span<const RegionOfInstance> regions, Instance* home)
{
    HMODULE library = GetModuleHandleW(L"kernelbase.dll");
    auto virtualAlloc2 = std::bit_cast<decltype(&VirtualAlloc2)>(GetProcAddress(library, "VirtualAlloc2"));
    auto mapViewOfFile3 = std::bit_cast<decltype(&MapViewOfFile3)>(GetProcAddress(library, "MapViewOfFile3"));
    RELEASE_ASSERT(virtualAlloc2 && mapViewOfFile3);

    ptrdiff_t begin = regions.front().begin;
    size_t size = regions.back().end - begin;
    auto* base = static_cast<uint8_t*>(virtualAlloc2(GetCurrentProcess(), nullptr, size, MEM_RESERVE | MEM_RESERVE_PLACEHOLDER, PAGE_NOACCESS, nullptr, 0));
    if (!base)
        return nullptr;
    auto* instance = reinterpret_cast<Instance*>(base - begin);

    Locker locker { s_filesOfHomesLock };
    if (!home)
        filesOfHomes().add(instance, CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(size >> 32), static_cast<DWORD>(size), nullptr));
    HANDLE file = filesOfHomes().get(home ? home : instance);
    RELEASE_ASSERT(file, GetLastError());
    for (const RegionOfInstance& region : regions) {
        uint8_t* address = region.in(instance);
        if (&region != &regions.back())
            VirtualFree(address, region.size(), MEM_RELEASE | MEM_PRESERVE_PLACEHOLDER);
        void* result = region.isShared
            ? mapViewOfFile3(file, GetCurrentProcess(), address, region.begin - begin, region.size(), MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0)
            : virtualAlloc2(GetCurrentProcess(), address, region.size(), MEM_RESERVE | MEM_COMMIT | MEM_REPLACE_PLACEHOLDER, PAGE_READWRITE, nullptr, 0);
        if (result == address)
            continue;
        VirtualFree(address, 0, MEM_RELEASE);
        if (&region != &regions.back())
            VirtualFree(address + region.size(), 0, MEM_RELEASE);
        locker.unlockEarly();
        unmapRegionsOfInstance(regions.first(&region - regions.data()), instance);
        return nullptr;
    }
    return instance;
}

static void unmapRegionsOfInstance(std::span<const RegionOfInstance> regions, Instance* instance)
{
    Locker locker { s_filesOfHomesLock };
    for (const RegionOfInstance& region : regions) {
        if (region.isShared)
            UnmapViewOfFile(region.in(instance));
        else
            VirtualFree(region.in(instance), 0, MEM_RELEASE);
    }
    if (HANDLE file = filesOfHomes().take(instance))
        CloseHandle(file);
}

#else

#if OS(LINUX)
// With an old size of zero, mremap() maps the same pages once more, and no descriptor has to stay open. Emulators refuse it, and so does the filter of a hardened Bun.
static bool canMapPagesAgainWithoutFile()
{
    static bool result;
    static std::once_flag once;
    std::call_once(once, [] {
        void* page = mmap(nullptr, pageSize(), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
        if (page == MAP_FAILED)
            return;
        void* again = mremap(page, 0, pageSize(), MREMAP_MAYMOVE);
        result = again != MAP_FAILED;
        if (result)
            munmap(again, pageSize());
        munmap(page, pageSize());
    });
    return result;
}
#endif

#if !OS(DARWIN)
static std::optional<FileOfSharedRegions> tryCreateFileOfHome(Instance* home, size_t size)
{
#if OS(LINUX)
    if (canMapPagesAgainWithoutFile())
        return std::nullopt;
    constexpr unsigned closesOnExec = 1; // MFD_CLOEXEC. Not every libc has it, or the function.
    constexpr unsigned allowsSealing = 2; // MFD_ALLOW_SEALING
    int descriptor = syscall(SYS_memfd_create, "JSC instance", closesOnExec | allowsSealing);
#else
    int descriptor = shm_open(SHM_ANON, O_RDWR | O_CLOEXEC, 0600);
#endif
    if (descriptor < 0)
        return std::nullopt;
    struct stat status;
    if (ftruncate(descriptor, size) || fstat(descriptor, &status)) {
        close(descriptor);
        return std::nullopt;
    }
#if OS(LINUX)
    // Against stray use of the descriptor, where the system allows it: write() and pwrite() go to an end that cannot move, and read() starts there.
    // It is no security boundary. pread() still works, and the process can change the mode back and open the file again.
    constexpr int addSeals = 1033; // F_ADD_SEALS
    constexpr int sealsOfSize = 1 | 2 | 4; // F_SEAL_SEAL, F_SEAL_SHRINK, F_SEAL_GROW
    fcntl(descriptor, addSeals, sealsOfSize);
    fcntl(descriptor, F_SETFL, O_APPEND);
    lseek(descriptor, 0, SEEK_END);
    fchmod(descriptor, 0);
#endif
    Locker locker { s_filesOfHomesLock };
    return filesOfHomes().set(home, FileOfSharedRegions { descriptor, status.st_dev, status.st_ino }).iterator->value;
}

static std::optional<FileOfSharedRegions> openFileOfHome(Instance* home)
{
    Locker locker { s_filesOfHomesLock };
    std::optional<FileOfSharedRegions> file = filesOfHomes().getOptional(home);
    return file && file->isOpen() ? file : std::nullopt;
}
#endif

static Instance* tryMapRegionsOfInstance(std::span<const RegionOfInstance> regions, Instance* home)
{
    ptrdiff_t begin = regions.front().begin;
    size_t size = regions.back().end - begin;
    auto* base = static_cast<uint8_t*>(tryReserveGuardedPages(size));
    if (!base)
        return nullptr;
    auto* instance = reinterpret_cast<Instance*>(base - begin);
#if OS(LINUX)
    madvise(base, size, MADV_NOHUGEPAGE);
#endif
#if !OS(DARWIN)
    std::optional<FileOfSharedRegions> file = home ? openFileOfHome(home) : tryCreateFileOfHome(instance, size);
#if OS(LINUX)
    // A home that gets no file still works, but can have no views.
    bool needsFile = home && !canMapPagesAgainWithoutFile();
#else
    bool needsFile = true;
#endif
    if (needsFile && !file) {
        releaseGuardedPages(base, size);
        return nullptr;
    }
#endif

    for (const RegionOfInstance& region : regions) {
        if (!region.isShared)
            continue;
        uint8_t* address = region.in(instance);
        // Not the region itself: the attempt can have left a hole there, which another thread may have mapped by now.
        auto unmapTheRest = [&] {
            if (address != base)
                munmap(base, address - base);
            if (region.end != regions.back().end)
                munmap(address + region.size(), regions.back().end - region.end);
            return nullptr;
        };
#if OS(LINUX)
        if (!file) {
            void* result = home
                ? mremap(region.in(home), 0, region.size(), MREMAP_MAYMOVE | MREMAP_FIXED, address)
                : mmap(address, region.size(), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS | MAP_FIXED, -1, 0);
            if (result != address)
                return unmapTheRest();
            continue;
        }
#endif
#if OS(DARWIN)
        if (!home)
            continue;
        auto target = std::bit_cast<mach_vm_address_t>(address);
        vm_prot_t protection;
        vm_prot_t maximumProtection;
        constexpr bool copies = false;
        kern_return_t result = mach_vm_remap(mach_task_self(), &target, region.size(), 0, VM_FLAGS_FIXED | VM_FLAGS_OVERWRITE, mach_task_self(), std::bit_cast<mach_vm_address_t>(region.in(home)), copies, &protection, &maximumProtection, VM_INHERIT_NONE);
        if (result != KERN_SUCCESS)
            return unmapTheRest();
#else
        void* result = mmap(address, region.size(), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, file->descriptor, region.begin - begin);
        if (result != address)
            return unmapTheRest();
#endif
    }
    return instance;
}

static void unmapRegionsOfInstance(std::span<const RegionOfInstance> regions, Instance* instance)
{
#if !OS(DARWIN)
    Locker locker { s_filesOfHomesLock };
    if (auto file = filesOfHomes().takeOptional(instance); file && file->isOpen())
        close(file->descriptor);
#endif
    releaseGuardedPages(regions.front().in(instance), regions.back().end - regions.front().begin);
}

#endif // OS(WINDOWS)

Instance* tryMapInstanceWithSharedRegions(const ProgramTables& tables, size_t below, size_t above, Instance* home)
{
    Instance* instance = tryMapRegionsOfInstance(regionsOfInstance(tables, below, above).span(), home);
    if (size_t size = InstanceLayout::bytesReservedForMethodTable(tables.instanceSizes); instance && size && home)
        OSAllocator::protect(instance->tableAt<uint8_t>(InstanceLayout::offsetOfMethodTable(tables.instanceSizes)), size, true, false);
    return instance;
}

void unmapInstanceWithSharedRegions(const ProgramTables& tables, Instance* instance, size_t below, size_t above)
{
    unmapRegionsOfInstance(regionsOfInstance(tables, below, above).span(), instance);
}

static thread_local Instance* t_viewBeingCreated;

ViewCreationScope::ViewCreationScope(Instance& view)
    : m_view(view)
{
    RELEASE_ASSERT(!t_viewBeingCreated);
    t_viewBeingCreated = &view;
}

// Only for changes of the lists. A state leaves its list when the realm has died or the threads have ended.
static Lock s_listsOfViewsLock;

ViewCreationScope::~ViewCreationScope()
{
    t_viewBeingCreated = nullptr;
    State& view = *m_view.state;
    // From here on, whoever sets these sets them in the view too.
    m_view.builtins.someClassOfViewsWasWrittenAbove = view.home.instance.builtins.someClassOfViewsWasWrittenAbove;
    m_view.regExpsAreRecompiled = view.home.instance.regExpsAreRecompiled;
    m_view.ownership.fieldsLeaveSlotsUnderLock = view.home.instance.ownership.fieldsLeaveSlotsUnderLock;
    Locker locker { s_listsOfViewsLock };
    view.nextView.store(view.home.nextView.load());
    view.home.nextView.store(&view);
}

void removeFromListOfViews(State& state)
{
    // Each VM destroys its part of a dead realm in its own time. A view that has lost its home points to itself.
    Locker locker { s_listsOfViewsLock };
    if (!state.isView()) {
        for (State* view = state.nextView; view;)
            view = view->nextView.exchange(view);
        return;
    }
    if (state.nextView == &state)
        return;
    State* previous = &state.home;
    while (previous->nextView != &state)
        previous = previous->nextView;
    previous->nextView = state.nextView.load();
}

void releaseMemoryOfIdleViews(VM& vm)
{
#if OS(LINUX)
    // Elsewhere ThreadMemory::releasePages() is only a hint, or does nothing.
    if (auto& tables = vm.aotState().propertyCaches)
        tables->hashedTable().releaseMemoryOfIdleThread();
#endif
    for (Instance* instance : vm.aotState().instances) {
        State& view = *instance->state;
        if (!view.isView())
            continue;
        if (auto* caches = view.propertyCaches.getIfCreated())
            ThreadMemory::zeroAndReleasePages(caches->missCounters());
        if (auto* keys = view.stringKeys.getIfCreated())
            std::ranges::for_each(keys->tables(), ThreadMemory::releasePagesOfZeros);
        for (auto [pages, size] : view.pages.ranges())
            ThreadMemory::releasePagesOfZeros({ static_cast<uint8_t*>(pages), size });
        ThreadMemory::releasePagesOfZeros(asMutableByteSpan(*view.objects->caches));
        ThreadMemory::releasePagesOfZeros(asMutableByteSpan(*view.objects->classCachesOfView));
        ThreadMemory::releasePagesOfZeros(asMutableByteSpan(view.objects->keyOrders));
    }
}

static JSC_THREADS_CALL Instance* findOrCreateInstanceOfVM(VM& vm, Instance* instance)
{
    for (Instance* own : vm.aotState().instances) {
        if (own->globalObject == instance->globalObject)
            return own;
    }
    if (t_viewBeingCreated)
        return t_viewBeingCreated;
    // What the collector does in the name of a VM needs no view.
    if (!instance->state || !vm.currentThreadIsHoldingAPILock() || vm.heap.currentThreadIsDoingGCWork() || vm.heap.isShuttingDown())
        return instance;
    // Nor does what another thread does for a stopped VM, in whose heap it may not allocate. A later view starts with empty caches.
    if (vm.group()->currentThreadHasStoppedOthers() && !vm.apiLock().currentThreadIsHoldingLock())
        return instance;
    return Instance::createView(vm, instance->state->home.instance);
}

static ALWAYS_INLINE Instance* instanceOfVM(VM& vm, Instance* instance)
{
    if (instance->vm == &vm)
        return instance;
    if (Instance* only = vm.aotState().onlyInstance; only && only->globalObject == instance->globalObject) [[likely]]
        return only;
    return findOrCreateInstanceOfVM(vm, instance);
}

void ensureViewForCurrentThread(JSGlobalObject* realm)
{
    Instance* instance = realm->aotTableInstance();
    RELEASE_ASSERT(!instance || instance->vm == &realm->vm());
}

// Objects come into compiled code through these two, as exceptions and as arguments. See BarrierEmitter::fenceAfterSubscription().
VM* JIT_OPERATION_ATTRIBUTES findVMOfCurrentThread(VM* vm)
{
    subscriptionFence();
    return &vmOfCurrentThreadSlow(*vm);
}

Instance* JIT_OPERATION_ATTRIBUTES findInstanceToEnter(JSCell* callee)
{
    subscriptionFence();
    JSGlobalObject* realm = callee->structure()->realm();
    if (VM* current = VMGroup::currentVM()) [[likely]] {
        if (Instance* only = current->aotState().onlyInstance; only && only->globalObject == realm) [[likely]]
            return only;
    }
    Instance* home = realm->aotHomeInstance();
    VM& vm = vmOfCurrentThreadSlow(*home->vm);
    Instance* instance = instanceOfVM(vm, home);
    RELEASE_ASSERT(instance->vm == &vm);
    if (!vm.aotState().onlyInstance) [[unlikely]] {
        ++vm.aotState().entriesWithSeveralInstances;
        instance->propertyCaches.hasRunSinceClear = true;
    }
    return instance;
}

static void attachThreadToStrings(State& view, const Instance& home)
{
    ConstantCellWords& constants = view.instance.runtime.constants;
    constants.stringAllocator = subspaceFor<JSString>(*view.instance.vm)->allocatorFor(sizeof(JSString), AllocatorForMode::EnsureAllocator).localAllocator();
    constants.cardsOfStringCells = home.runtime.constants.cardsOfStringCells;
    constants.wideStringCells = home.runtime.constants.wideStringCells;
    constants.keyCells = home.runtime.constants.keyCells;
    constants.wideKeyCells = home.runtime.constants.wideKeyCells;
    constants.bigIntCells = home.runtime.constants.bigIntCells;
    if (home.runtime.constants.functionNameCache) {
        constants.functionNameCache = view.tableArena.allocate<uint64_t>(ConstantCellWords::numberOfCachedFunctionNames);
        view.caches->addClearedEachCollection("names of functions"_s, asWritableBytes(std::span { constants.functionNameCache, ConstantCellWords::numberOfCachedFunctionNames }));
    }
}

namespace {

struct ThrownValueOfView {
    template<typename Visitor>
    void visitRoots(Visitor& visitor) { visitor.appendUnbarriered(JSValue::decode(instance->runtime.exceptions.thrownValue)); }

    Instance* instance;
};

} // anonymous namespace

static void attachThreadToStatics(State& view)
{
    for (const StaticsRange& range : view.tables.staticsClearedEachCollection())
        view.caches->addClearedAndGivenBackEachCollection("statics cleared each collection"_s, { view.instance.statics() + range.offset, range.size });
    auto* thrownValue = view.tableArena.allocate<ThrownValueOfView>(1);
    thrownValue->instance = &view.instance;
    view.caches->add(CacheKind::StrongRoots, "thrown value"_s, *thrownValue, RootVolatility::GreyedByExecution);
}

static void attachThreadToBuiltinCells(Instance& view, Instance& home)
{
    view.prefix().builtinCells = home.prefix().builtinCells;
    view.builtins.classesWrittenAbove = home.builtins.classesWrittenAbove;
    view.builtins.membersWritten = home.builtins.membersWritten;
    view.builtins.namesOnHolders = home.builtins.namesOnHolders;
    view.builtins.hostValues = home.builtins.hostValues;
    view.builtinBindings = home.builtinBindings;
}

static void attachThreadToClosures(Instance& view, const Instance& home)
{
    view.closureCells = home.closureCells;
    view.functionTables = home.functionTables;
    fillWordsOfCompiledMethodsOfArray(view);
    std::ranges::copy(home.closures.executables, view.closures.executables);
    std::ranges::copy(home.closures.closureHeaders, view.closures.closureHeaders);
    std::ranges::copy(home.slimClosureHeaders, view.slimClosureHeaders);
    CompleteSubspace& space = *view.vm->heap.aotClosureSpace<SubspaceAccess::OnMainThread>();
    for (unsigned i = 0; i < ClosureWords::numberOfSlimClosureAllocators; ++i)
        view.closures.slimClosureAllocators[i] = space.allocatorFor(MarkedSpace::sizeStep * (i + 1), AllocatorForMode::EnsureAllocator).localAllocator();
}

void attachThreadToSharedParts(State& view)
{
    Instance& home = view.home.instance;
    attachThreadToStrings(view, home);
    attachThreadToStatics(view);
    attachThreadToBuiltinCells(view.instance, home);
    attachThreadToClosures(view.instance, home);
    view.instance.classes.classPrototypes = home.classes.classPrototypes;
    view.instance.modules.status = view.tableArena.allocate<uint8_t>(view.tables.modules().size());
    view.instance.modules.evaluatingMark = static_cast<uint32_t>(StoredModuleStatus::Evaluating);
}

Instance* findInstanceOfCurrentThread(Instance* instance)
{
    return instance ? instanceOfVM(vmOfCurrentThreadSlow(*instance->vm), instance) : nullptr;
}

} // namespace AOT

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(AOT)
