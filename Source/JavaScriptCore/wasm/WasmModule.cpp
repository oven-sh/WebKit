/*
 * Copyright (C) 2017 Apple Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "WasmModule.h"

#if ENABLE(WEBASSEMBLY)

#include "JSWebAssemblyInstance.h"
#include "WasmCodeInImage.h"
#include "WasmFunctionIPIntMetadataGenerator.h"
#include "WasmIPIntGenerator.h"
#include "WasmIPIntPlan.h"
#include "WasmInstanceAnchor.h"
#include "WasmMergedProfile.h"
#include "WasmModuleInformation.h"
#include "WasmSections.h"
#include "WasmWorklist.h"
#include <algorithm>
#include <wtf/HashMap.h>
#include <wtf/LEBDecoder.h>
#include <wtf/NeverDestroyed.h>
#include <wtf/text/StringHasherInlines.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace Wasm {

Module::Module(IPIntPlan& plan, Name&& sourceURL)
    : m_moduleInformation(plan.takeModuleInformation())
    , m_ipintCallees(plan.takeCallees())
    , m_wasmToJSExitStubs(plan.takeWasmToJSExitStubs())
{
    if (!sourceURL.isEmpty())
        m_moduleInformation->sourceURL = WTF::move(sourceURL);
}

// What V8 keys its cache of native modules with (PrefixHash in wasm-engine.cc): what comes before the code section,
// and the size of that section. It costs the same for a module of any size, and a stream has it before its first
// function. Modules that differ have the same key only if they differ in nothing but function bodies of the same
// total size, or in what follows them (data, names, debug info).
// Returns nothing for the start of a stream that has not reached its code section.
static std::optional<uint64_t> cacheKeyOf(std::span<const uint8_t> source, bool isWholeModule)
{
    constexpr size_t headerSize = 8;
    constexpr size_t maxSectionHeaderSize = 1 + WTF::LEBDecoder::maxByteLength<uint32_t>();
    constexpr size_t maxHashedSize = 4 * KB;

    size_t prefixSize = std::min(headerSize, source.size());
    uint32_t codeSectionSize = 0;
    while (true) {
        size_t offset = prefixSize + 1;
        uint32_t payloadSize = 0;
        if (prefixSize == source.size() || !WTF::LEBDecoder::decodeUInt32(source, offset, payloadSize)) {
            // The end of the module, or a section header that is cut short or malformed.
            if (!isWholeModule && source.size() - prefixSize < maxSectionHeaderSize)
                return std::nullopt;
            break;
        }
        uint8_t id = source[prefixSize];
        if (id == static_cast<uint8_t>(Section::Code) || id == static_cast<uint8_t>(Section::Data)) {
            if (id == static_cast<uint8_t>(Section::Code))
                codeSectionSize = payloadSize;
            prefixSize = offset;
            break;
        }
        if (payloadSize > source.size() - offset) {
            if (!isWholeModule)
                return std::nullopt;
            prefixSize = source.size();
            break;
        }
        prefixSize = offset + payloadSize;
    }

    uint64_t hash = StringHasher::computeHashAndMaskTop8Bits(byteCast<Latin1Character>(source.first(std::min(prefixSize, maxHashedSize))));
    uint64_t key = (hash << 40) ^ (static_cast<uint64_t>(codeSectionSize) << 8) ^ prefixSize;
    // The hash is not 0, so neither is the key. The other value that is no key of a HashMap is the largest one.
    return std::min(key, std::numeric_limits<uint64_t>::max() - 1);
}

static bool canShare(Module::Sharing sharing)
{
    if (sharing == Module::Sharing::Unshared || !Options::useWasmModuleSharing())
        return false;
    // What is shared is the code of the tiers above IPInt. Without them, the threads that run one Module would only
    // write to the same tier-up counters.
    if (!Options::useBBQJIT())
        return false;
#if ENABLE(WEBASSEMBLY_DEBUGGER)
    // The debugger tells the modules of a process apart, and each has its own breakpoints.
    if (Options::enableWasmDebugger()) [[unlikely]]
        return false;
#endif
#if ENABLE(WEBASSEMBLY_OMGJIT)
    // An image of this process may hold the module's code, and each load of the module looks for it there.
    if (CodeInImage::needsSourceDigests()) [[unlikely]]
        return false;
#endif
    return true;
}

bool Module::rememberSource(std::span<const uint8_t> source)
{
    ASSERT(!m_cacheKey);
    auto& functions = m_moduleInformation->functions;
    size_t sizeOfFunctions = 0;
    size_t offset = 0;
    for (auto& function : functions) {
        // The parser did not keep this body as it is in the source, so there is nothing to compare it with.
        if (function.start < offset || function.end < function.start || function.end > source.size() || function.data.size() != function.end - function.start)
            return false;
        sizeOfFunctions += function.data.size();
        offset = function.end;
    }

    Vector<uint8_t> outside;
    if (!outside.tryReserveInitialCapacity(source.size() - sizeOfFunctions))
        return false;
    offset = 0;
    for (auto& function : functions) {
        outside.append(source.subspan(offset, function.start - offset));
        offset = function.end;
    }
    outside.append(source.subspan(offset));
    m_sourceOutsideFunctions = WTF::move(outside);
    m_sourceSize = source.size();
    return true;
}

bool Module::hasSource(std::span<const uint8_t> source) const
{
    if (source.size() != m_sourceSize)
        return false;
    auto outside = m_sourceOutsideFunctions.span();
    auto& functions = m_moduleInformation->functions;
    // Two modules of one key most often differ behind the code section, so that part is compared first.
    size_t sizeBehindFunctions = source.size() - (functions.isEmpty() ? 0 : functions.last().end);
    if (!equalSpans(source.last(sizeBehindFunctions), outside.last(sizeBehindFunctions)))
        return false;
    size_t offset = 0;
    size_t offsetOutside = 0;
    for (auto& function : functions) {
        size_t sizeBefore = function.start - offset;
        if (!equalSpans(source.subspan(offset, sizeBefore), outside.subspan(offsetOutside, sizeBefore)))
            return false;
        if (!equalSpans(source.subspan(function.start, function.data.size()), function.data.span()))
            return false;
        offset = function.end;
        offsetOutside += sizeBefore;
    }
    return true;
}

bool Module::hasSameSourceAs(const Module& other) const
{
    auto& functions = m_moduleInformation->functions;
    auto& otherFunctions = other.m_moduleInformation->functions;
    if (m_sourceSize != other.m_sourceSize || functions.size() != otherFunctions.size())
        return false;
    if (m_sourceOutsideFunctions.size() != other.m_sourceOutsideFunctions.size() || !equalSpans(m_sourceOutsideFunctions.span(), other.m_sourceOutsideFunctions.span()))
        return false;
    for (size_t index = 0; index < functions.size(); ++index) {
        auto& function = functions[index];
        auto& otherFunction = otherFunctions[index];
        if (function.start != otherFunction.start || function.end != otherFunction.end || !equalSpans(function.data.span(), otherFunction.data.span()))
            return false;
    }
    return true;
}

// One for the process, like the worklist: nothing of a Module belongs to the VM that asked for it. The cache keeps
// no Module alive but the ones that keepRecentlySharedModules() asks for.
class Module::Cache {
    WTF_MAKE_NONCOPYABLE(Cache);
public:
    Cache() = default;

    static Cache& singleton()
    {
        static LazyNeverDestroyed<Cache> cache;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, [] {
            cache.construct();
        });
        return cache;
    }

    // Returns the Module of a whole module's bytes if the cache has it. Otherwise `ticket` says whether the Module
    // that the caller makes of them goes into the cache.
    static RefPtr<Module> findOrGetTicket(std::span<const uint8_t> source, Sharing sharing, CacheTicket& ticket)
    {
        if (!canShare(sharing))
            return nullptr;
        return singleton().find(*cacheKeyOf(source, true), source, sharing == Sharing::Shared ? &ticket : nullptr);
    }

    // Callers with the same bytes that miss at the same time each compile them, as they did without a cache, and
    // add() gives all of them the Module of the first one to finish.
    RefPtr<Module> find(uint64_t key, std::span<const uint8_t> source, CacheTicket* ticket)
    {
        // Released without the lock: the last reference to a Module takes the lock in remove().
        Vector<Ref<Module>, 1> candidates;
        {
            Locker locker { m_lock };
            if (ticket && isWorthSharing(key))
                *ticket = key;
            if (auto iterator = m_modules.find(key); iterator != m_modules.end()) {
                for (auto& entry : iterator->value) {
                    if (RefPtr module = entry.weak.get())
                        candidates.append(module.releaseNonNull());
                }
            }
        }
        for (auto& candidate : candidates) {
            if (!candidate->hasSource(source))
                continue;
            didHandOut(candidate.get());
            return candidate.ptr();
        }
        return nullptr;
    }

    // For a stream that has reached its code section: whether its Module will go into the cache.
    bool keepsStream(uint64_t key)
    {
        Locker locker { m_lock };
        return isWorthSharing(key);
    }

    // Returns the Module that callers with these bytes get from now on: another one, if one got here first.
    Ref<Module> add(uint64_t key, Ref<Module>&& module)
    {
        ASSERT(!module->m_cacheKey && module->m_sourceSize);
        RefPtr<Module> result;
        // Released without the lock, as in find().
        Vector<Ref<Module>, 1> others;
        Vector<Ref<Module>> evicted;
        {
            Locker locker { m_lock };
            auto& entries = m_modules.add(key, Vector<Entry, 1> { }).iterator->value;
            for (auto& entry : entries) {
                RefPtr other = entry.weak.get();
                if (!other)
                    continue;
                // Only a Module of the same size is compared here, with the lock held: one that another thread
                // made of the same bytes while this one was compiled.
                if (!result && other->hasSameSourceAs(module.get()))
                    result = other;
                others.append(other.releaseNonNull());
            }
            if (!result && entries.size() < maxModulesPerKey) {
                module->m_cacheKey = key;
                entries.append(Entry { module.ptr(), module.get() });
                result = module.ptr();
            }
            if (result)
                keepRecent(*result, evicted);
        }
        if (result)
            return result.releaseNonNull();
        module->m_sourceOutsideFunctions = { };
        module->m_sourceSize = 0;
        return WTF::move(module);
    }

    void remove(Module& module)
    {
        Locker locker { m_lock };
        auto iterator = m_modules.find(module.m_cacheKey);
        if (iterator == m_modules.end())
            return;
        iterator->value.removeFirstMatching([&](auto& entry) {
            return entry.module == &module;
        });
        if (iterator->value.isEmpty())
            m_modules.remove(iterator);
    }

    void setSizeOfRecentModules(size_t maxSourceBytes)
    {
        Vector<Ref<Module>> evicted;
        Locker locker { m_lock };
        m_maxSizeOfRecentModules = maxSourceBytes;
        evictRecent(evicted);
    }

    SharingStatistics statistics()
    {
        SharingStatistics result;
        // Released without the lock, as in find().
        Vector<Ref<Module>> modules;
        Locker locker { m_lock };
        for (auto& entries : m_modules.values()) {
            for (auto& entry : entries) {
                RefPtr module = entry.weak.get();
                if (!module)
                    continue;
                ++result.sharedModules;
                result.bytesKeptForComparing += module->m_sourceOutsideFunctions.size();
                modules.append(module.releaseNonNull());
            }
        }
        result.recentModules = m_recentModules.size();
        result.recentSourceBytes = m_sizeOfRecentModules;
        return result;
    }

private:
    struct Entry {
        Module* module; // Only compared: ~Module() removes the entry, and the weak pointer is null by then.
        ThreadSafeWeakPtr<Module> weak;
    };

    // Modules of one key that are not the same module are rare (see cacheKeyOf()), and find() compares with each.
    static constexpr size_t maxModulesPerKey = 8;
    static constexpr size_t maxRecentModules = 64;
    static constexpr size_t numberOfSeenKeySets = 256;
    static constexpr size_t seenKeysPerSet = 4;

    // Whether a Module of this key is put in the cache. One is not when the process compiles its bytes for the first
    // time: most bytes are compiled once, and for those nothing is copied, allocated or kept but the key.
    bool isWorthSharing(uint64_t key) WTF_REQUIRES_LOCK(m_lock)
    {
        if (auto iterator = m_modules.find(key); iterator != m_modules.end())
            return iterator->value.size() < maxModulesPerKey;
        if (m_maxSizeOfRecentModules)
            return true;
        auto seenKeys = std::span { m_seenKeys }.subspan((WTF::intHash(key) % numberOfSeenKeySets) * seenKeysPerSet, seenKeysPerSet);
        if (std::ranges::find(seenKeys, key) != seenKeys.end())
            return true;
        // The key that was put in this set first goes. Its module is compiled once more before it is shared.
        std::ranges::copy_backward(seenKeys.first(seenKeysPerSet - 1), seenKeys.end());
        seenKeys[0] = key;
        return false;
    }

    void didHandOut(Module& module)
    {
        Vector<Ref<Module>> evicted;
        Locker locker { m_lock };
        keepRecent(module, evicted);
    }

    // `evicted` is released without the lock.
    void keepRecent(Module& module, Vector<Ref<Module>>& evicted) WTF_REQUIRES_LOCK(m_lock)
    {
        if (!m_maxSizeOfRecentModules)
            return;
        size_t index = m_recentModules.findIf([&](auto& recent) {
            return recent.ptr() == &module;
        });
        if (index != notFound) {
            evicted.append(WTF::move(m_recentModules[index]));
            m_recentModules.removeAt(index);
            m_sizeOfRecentModules -= module.m_sourceSize;
        }
        if (module.m_sourceSize > m_maxSizeOfRecentModules)
            return;
        m_recentModules.append(module);
        m_sizeOfRecentModules += module.m_sourceSize;
        evictRecent(evicted);
    }

    void evictRecent(Vector<Ref<Module>>& evicted) WTF_REQUIRES_LOCK(m_lock)
    {
        while (!m_recentModules.isEmpty() && (m_sizeOfRecentModules > m_maxSizeOfRecentModules || m_recentModules.size() > maxRecentModules)) {
            m_sizeOfRecentModules -= m_recentModules.first()->m_sourceSize;
            evicted.append(WTF::move(m_recentModules.first()));
            m_recentModules.removeAt(0);
        }
    }

    Lock m_lock;
    HashMap<uint64_t, Vector<Entry, 1>> m_modules WTF_GUARDED_BY_LOCK(m_lock);
    // The keys of bytes that were compiled once, and of which nothing else is known.
    std::array<uint64_t, numberOfSeenKeySets * seenKeysPerSet> m_seenKeys WTF_GUARDED_BY_LOCK(m_lock) { };
    // What keepRecentlySharedModules() keeps alive, the Module that was handed out last at the end.
    Vector<Ref<Module>> m_recentModules WTF_GUARDED_BY_LOCK(m_lock);
    size_t m_sizeOfRecentModules WTF_GUARDED_BY_LOCK(m_lock) { 0 };
    size_t m_maxSizeOfRecentModules WTF_GUARDED_BY_LOCK(m_lock) { 0 };
};

Module::~Module()
{
    if (m_cacheKey)
        Cache::singleton().remove(*this);
}

void Module::keepRecentlySharedModules(size_t maxSourceBytes)
{
    Cache::singleton().setSizeOfRecentModules(maxSourceBytes);
}

auto Module::sharingStatistics() -> SharingStatistics
{
    auto result = Cache::singleton().statistics();
    result.isEnabled = canShare(Sharing::Shared);
    return result;
}

Wasm::RTT const& Module::rttFromFunctionIndexSpace(FunctionSpaceIndex functionIndexSpace) const
{
    return m_moduleInformation->rtt(functionIndexSpace);
}

Module::ValidationResult Module::makeValidationResult(IPIntPlan& plan, Name&& sourceURL, CacheTicket ticket)
{
    ASSERT(!plan.hasWork());
    if (plan.failed())
        return std::unexpected<String>(plan.errorMessage());
    Ref module = createUnshared(plan, WTF::move(sourceURL));
    if (!ticket || !module->rememberSource(plan.source()))
        return module;
    return Cache::singleton().add(ticket, WTF::move(module));
}

Module::StreamedSource::StreamedSource(Sharing sharing)
    : m_keeps(sharing == Sharing::Shared && canShare(sharing) ? Keeps::UntilCodeSection : Keeps::Nothing)
{
}

std::span<const uint8_t> Module::StreamedSource::keepBytes(std::span<const uint8_t> bytes)
{
    // A stream whose first piece reaches the code section is not copied to learn that nothing of it is kept.
    if (m_keeps == Keeps::UntilCodeSection && m_bytes.isEmpty()) {
        if (auto key = cacheKeyOf(bytes, false)) {
            if (!Cache::singleton().keepsStream(*key)) {
                stop();
                return bytes;
            }
            m_key = *key;
            m_keeps = Keeps::Everything;
        }
    }
    if (!m_bytes.tryAppend(bytes)) {
        stop();
        return bytes;
    }
    auto kept = m_bytes.span().last(bytes.size());
    if (m_keeps == Keeps::Everything)
        return kept;
    auto key = cacheKeyOf(m_bytes.span(), false);
    if (!key)
        return kept;
    if (Cache::singleton().keepsStream(*key)) {
        m_key = *key;
        m_keeps = Keeps::Everything;
        return kept;
    }
    stop();
    return bytes;
}

// What a hit saves a stream is the code of the tiers above IPInt: its functions were validated as they arrived.
Module::ValidationResult Module::createFromStreaming(IPIntPlan& plan, StreamedSource&& streamed)
{
    if (plan.failed() || streamed.m_keeps == StreamedSource::Keeps::Nothing)
        return makeValidationResult(plan);

    auto source = streamed.m_bytes.span();
    CacheTicket ticket = streamed.m_key;
    RefPtr<Module> existing;
    if (streamed.m_keeps == StreamedSource::Keeps::UntilCodeSection) {
        // The module has no code section, and no key before it ended.
        existing = Cache::findOrGetTicket(source, Sharing::Shared, ticket);
    } else
        existing = Cache::singleton().find(ticket, source, nullptr);
    if (existing)
        return existing.releaseNonNull();
    if (!ticket)
        return makeValidationResult(plan);

    ASSERT(!plan.hasWork());
    Ref module = createUnshared(plan);
    if (!module->rememberSource(source))
        return module;
    return Cache::singleton().add(ticket, WTF::move(module));
}

static void completeSync(IPIntPlan& plan)
{
    // Nothing is left to compile.
    if (plan.hasCodeInImage()) {
        while (plan.hasWork())
            plan.work();
    } else
        Wasm::ensureWorklist().enqueue(plan);
    plan.waitForCompletion();
}

Module::ValidationResult Module::validateSync(VM& vm, Vector<uint8_t>&& source, Sharing sharing)
{
    CacheTicket ticket = 0;
    if (RefPtr module = Cache::findOrGetTicket(source.span(), sharing, ticket))
        return module.releaseNonNull();
    Ref<IPIntPlan> plan = adoptRef(*new IPIntPlan(vm, WTF::move(source), CompilerMode::Validation, Plan::dontFinalize()));
    completeSync(plan.get());
    return makeValidationResult(plan.get(), { }, ticket);
}

Module::ValidationResult Module::validateSync(VM& vm, std::span<const uint8_t> source, Sharing sharing)
{
    CacheTicket ticket = 0;
    if (RefPtr module = Cache::findOrGetTicket(source, sharing, ticket))
        return module.releaseNonNull();
    if (ticket) {
        // The Module will be compared with the bytes of later callers, so it is compiled from bytes that nobody
        // else can change meanwhile.
        Vector<uint8_t> copy;
        if (copy.tryAppend(source)) {
            ticket = *cacheKeyOf(copy.span(), true);
            Ref<IPIntPlan> plan = adoptRef(*new IPIntPlan(vm, WTF::move(copy), CompilerMode::Validation, Plan::dontFinalize()));
            completeSync(plan.get());
            return makeValidationResult(plan.get(), { }, ticket);
        }
    }
    Ref<IPIntPlan> plan = adoptRef(*new IPIntPlan(vm, source, CompilerMode::Validation, Plan::dontFinalize()));
    completeSync(plan.get());
    return makeValidationResult(plan.get());
}

void Module::validateAsync(VM& vm, Vector<uint8_t>&& source, Module::AsyncValidationCallback&& callback, Sharing sharing)
{
    validateAsync(vm, WTF::move(source), { }, WTF::move(callback), sharing);
}

void Module::validateAsync(VM& vm, Vector<uint8_t>&& source, Name&& sourceURL, Module::AsyncValidationCallback&& callback, Sharing sharing)
{
    CacheTicket ticket = 0;
    if (RefPtr module = Cache::findOrGetTicket(source.span(), sourceURL.isEmpty() ? sharing : Sharing::Unshared, ticket)) {
        // As when the bytes do not parse: the callback runs before this returns, and not on a compiler thread.
        callback->run(module.releaseNonNull());
        return;
    }
    Ref<Plan> plan = adoptRef(*new IPIntPlan(vm, WTF::move(source), CompilerMode::Validation, createSharedTask<Plan::CallbackType>([sourceURL = WTF::move(sourceURL), callback = WTF::move(callback), ticket] (Plan& plan) mutable {
        callback->run(makeValidationResult(static_cast<IPIntPlan&>(plan), WTF::move(sourceURL), ticket));
    })));
    Wasm::ensureWorklist().enqueue(WTF::move(plan));
}

Ref<CalleeGroup> Module::getOrCreateCalleeGroup(VM& vm, MemoryMode mode)
{
    RefPtr<CalleeGroup> calleeGroup;
    Locker locker { m_lock };
    calleeGroup = m_calleeGroups[static_cast<uint8_t>(mode)];
    // If a previous attempt at a compile errored out, let's try again.
    // Compilations from valid modules can fail because OOM and cancellation.
    // It's worth retrying.
    // FIXME: We might want to back off retrying at some point:
    // https://bugs.webkit.org/show_bug.cgi?id=170607
    if (!calleeGroup || (calleeGroup->compilationFinished() && !calleeGroup->runnable())) {
        m_calleeGroups[static_cast<uint8_t>(mode)] = calleeGroup = CalleeGroup::createFromIPInt(vm, mode, const_cast<ModuleInformation&>(moduleInformation()), m_ipintCallees.copyRef());
    }
    return calleeGroup.releaseNonNull();
}

void Module::applyCompileOptions(const WebAssemblyCompileOptions& options)
{
    // Sharing::Unshared is for the caller of this.
    RELEASE_ASSERT(!m_cacheKey);
    m_moduleInformation->applyCompileOptions(options);
}

Ref<CalleeGroup> Module::compileSync(VM& vm, MemoryMode mode)
{
    Ref<CalleeGroup> calleeGroup = getOrCreateCalleeGroup(vm, mode);
    calleeGroup->waitUntilFinished();
    return calleeGroup;
}

void Module::compileAsync(VM& vm, MemoryMode mode, CalleeGroup::AsyncCompilationCallback&& task)
{
    Ref<CalleeGroup> calleeGroup = getOrCreateCalleeGroup(vm, mode);
    calleeGroup->compileAsync(vm, WTF::move(task));
}

void Module::copyInitialCalleeGroupToAllMemoryModes(MemoryMode initialMode)
{
    Locker locker { m_lock };
    ASSERT(m_calleeGroups[static_cast<uint8_t>(initialMode)]);
    const CalleeGroup& initialBlock = *m_calleeGroups[static_cast<uint8_t>(initialMode)];
    for (unsigned i = 0; i < numberOfMemoryModes; i++) {
        if (i == static_cast<uint8_t>(initialMode))
            continue;
        // We should only try to copy the group here if it hasn't already been created.
        // If it exists but is not runnable, it should get compiled during module evaluation.
        if (auto& group = m_calleeGroups[i]; !group)
            group = CalleeGroup::createFromExisting(static_cast<MemoryMode>(i), initialBlock, moduleInformation());
    }
}

void Module::createInterpreterMetadataIfNeeded(const CalleeGroup& group)
{
    if (group.imageCodePointers() || Options::crashIfInterpreterIsUsed())
        return;
    ModuleInformation& info = m_moduleInformation.get();
    Locker locker { info.interpreterMetadataLock };
    if (!info.moduleWithSkippedFunctions)
        return;
#if ENABLE(WEBASSEMBLY_OMGJIT)
    for (unsigned index = 0; index < info.internalFunctionCount(); ++index) {
        info.functions[index].finishedValidating = false;
        auto metadata = parseAndCompileMetadata(info.functions[index].data, info.rtt(info.internalFunctionTypeSignatureIndices[index]), info, FunctionCodeIndex(index));
        RELEASE_ASSERT(metadata);
        m_ipintCallees->at(index)->takeMetadata(**metadata);
    }
#endif
    info.moduleWithSkippedFunctions = nullptr;
}

Ref<Wasm::InstanceAnchor> Module::registerAnchor(JSWebAssemblyInstance* instance)
{
    auto anchor = Wasm::InstanceAnchor::create(*this, instance);
    WTF::storeStoreFence();
    m_anchors.add(anchor.get());
    return anchor;
}

auto Module::tierUpsInFlight() -> TierUpsInFlight
{
    TierUpsInFlight result;
    for (uint8_t modeIndex = 0; modeIndex < numberOfMemoryModes; ++modeIndex) {
        auto mode = static_cast<MemoryMode>(modeIndex);
        for (auto& callee : m_ipintCallees.get()) {
            auto& tierUpCounter = callee->tierUpCounter();
            Locker locker { tierUpCounter.m_lock };
            result.bbq += tierUpCounter.compilationStatus(mode) == IPIntTierUpCounter::CompilationStatus::Compiling;
        }
#if ENABLE(WEBASSEMBLY_BBQJIT)
        RefPtr<CalleeGroup> calleeGroup;
        {
            Locker locker { m_lock };
            calleeGroup = m_calleeGroups[modeIndex];
        }
        if (!calleeGroup)
            continue;
        for (unsigned index = 0; index < m_ipintCallees->size(); ++index) {
            RefPtr<BBQCallee> bbqCallee;
            {
                Locker locker { calleeGroup->m_lock };
                bbqCallee = calleeGroup->bbqCallee(locker, FunctionCodeIndex(index));
            }
            if (!bbqCallee)
                continue;
            auto& tierUpCounter = bbqCallee->tierUpCounter();
            Locker locker { tierUpCounter.getLock() };
            result.omg += tierUpCounter.compilationStatusForOMG(mode) == TierUpCount::CompilationStatus::StartCompilation;
            result.osrEntry += tierUpCounter.compilationStatusForOMGForOSREntry(mode) == TierUpCount::CompilationStatus::StartCompilation;
        }
#endif
    }
    return result;
}

std::unique_ptr<MergedProfile> Module::createMergedProfile(const IPIntCallee& callee)
{
    auto result = makeUnique<MergedProfile>(callee);
    for (Ref anchor : m_anchors) {
        RefPtr<BaselineData> data;
        {
            Locker locker { anchor->m_lock };
            if (JSWebAssemblyInstance* instance = anchor->instance())
                data = instance->baselineData(callee.functionIndex());
        }
        if (!data)
            continue;
        result->merge(*this, callee, *data);
    }
    return result;
}

} } // namespace JSC::Wasm

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(WEBASSEMBLY)
