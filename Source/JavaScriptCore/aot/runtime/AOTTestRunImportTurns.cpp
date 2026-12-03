/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTModules.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTModuleNamespace.h"
#include "AOTModuleRecord.h"
#include "AOTState.h"
#include "AOTVMState.h"
#include "AsyncContextSwapScope.h"
#include "InternalFieldTuple.h"
#include "JSCInlines.h"
#include "JSMicrotask.h"
#include "JSModuleLoader.h"
#include "ModuleLoaderPayload.h"
#include "MicrotaskQueueInlines.h"
#include "ModuleRegistryEntry.h"
#include "TopExceptionScope.h"
#include "VMInlines.h"
#include <wtf/text/MakeString.h>

namespace JSC { namespace AOT {

static void queueStepOfImportInImportTurns(JSPromise* importPromise, ModuleID module, uint8_t stepsLeft)
{
    JSGlobalObject* realm = importPromise->realm();
    realm->queueMicrotask(realm->vm(), InternalMicrotask::CompiledModuleImportStep, stepsLeft, importPromise, jsNumber(module.index()), JSValue(), realm->moduleLoader()->asyncContextOfImport(realm));
}

static void settleAsLoaderDoesInImportTurns(JSGlobalObject* realm, JSPromise* promiseOfProgram, JSPromise* loaded)
{
    VM& vm = realm->vm();
    if (loaded->status() == JSPromise::Status::Fulfilled)
        promiseOfProgram->fulfill(vm, loaded->result());
    else
        promiseOfProgram->resolve(realm, vm, loaded);
}

void Modules::tellHostOfImport(JSPromise* promise, const String& path, std::optional<ModuleID> file)
{
    auto* didStartImport = host().didStartImport;
    if (!didStartImport || promise->status() != JSPromise::Status::Pending)
        return;
    didStartImport(m_instance.globalObject, promise, path, [&] {
        return file ? modulesInLoadGraph(*file) : BitVector();
    });
}

bool Modules::isTextReadOnOtherThread(ModuleID file)
{
    return host().scheduleFetchFulfillment && isFileOfProgram(file) && !m_instance.vm->synchronousModuleQueue() && !isFetchedInsideCall(file);
}

bool Modules::isTestRun() const
{
    return host().isInPreload && host().isInPreload(m_instance.globalObject).has_value();
}

bool Modules::hostHasProgramSources() const
{
    return host().hasProgramSources && host().hasProgramSources(m_instance.globalObject);
}

bool Modules::hasTextAtHand() const
{
    return !m_innermostWalkOfImports && m_queuedFetches.isEmpty() && hostHasProgramSources() && !isTestRun();
}

bool Modules::isFetchedBesideFactory(ModuleID module)
{
    if (!isTestRun() || !host().hasRunningFactory(m_instance.globalObject) || isLinkedAndUnevaluated(module)) [[likely]]
        return false;
    for (size_t index : modulesInLoadGraph(module)) {
        if (isPatchPending(fileOf(ModuleID(index))))
            return true;
    }
    return false;
}

BitVector Modules::filesImportedByLoad(ModuleID root) const
{
    BitVector files(m_table.size());
    for (size_t index : modulesInLoadGraph(root)) {
        ModuleID importer(index);
        if (isCommonJSModuleOrFacade(importer) || status(importer) >= ModuleStatus::Evaluating)
            continue;
        for (const ModuleRequestData& request : m_table.imports(importer))
            files.quickSet(fileOf(moduleLoadedBy(request)).index());
    }
    return files;
}

Vector<ModuleID, 4> Modules::rootsOfLoadsUnderWay() const
{
    Vector<ModuleID, 4> roots;
    for (ModuleID root : m_rootsWhoseFactoriesAreCalled)
        roots.appendIfNotContains(root);
    for (ModuleID root : m_factoryBlockedImportRoots)
        roots.appendIfNotContains(root);
    for (const auto& held : m_factoryBlockedFetches) {
        if (held.second->status() == JSPromise::Status::Pending)
            roots.appendIfNotContains(held.first);
    }
    for (const WalkOfImports* walk = m_innermostWalkOfImports; walk; walk = walk->outer)
        roots.appendIfNotContains(walk->root);
    for (LoadInFlight& load : m_loadsInFlight) {
        if (load.promise->status() == JSPromise::Status::Pending)
            roots.appendIfNotContains(load.root);
    }
    return roots;
}

BitVector Modules::filesImportedByLoadsUnderWay() const
{
    BitVector files;
    for (ModuleID root : rootsOfLoadsUnderWay())
        files.merge(filesImportedByLoad(root));
    return files;
}

bool Modules::textOfImportComesInLaterTurn(ModuleID module, AskedBy askedBy)
{
    ModuleID file = fileOf(module);
    if (!isTextReadOnOtherThread(file) || activeMock(module) || activeMock(file))
        return false;
    if (isCommonJSModuleOrFacade(module)) {
        for (ModuleID moduleOrFacade : { module, file }) {
            if (!hasNotBegun(moduleOrFacade))
                return false;
        }
        if (wasLoadedForWalk(moduleWithExportsOf(file)))
            return false;
    } else if (!isNotLoaded(module) || (hasInstances(file) && m_linkedInstances.get(file.index())))
        return false;
    if (askedBy == AskedBy::Import) {
        for (ModuleID moduleOrFacade : { module, file }) {
            if (loader()->registryEntry(moduleKey(moduleOrFacade)))
                return false;
        }
    }
    return true;
}

void Modules::holdTextOfCall(JSPromise* promise, ModuleID module, ModuleRecord* requested, std::optional<int64_t> referrerAsyncOrder, ImportCaller caller)
{
    VM& vm = *m_instance.vm;
    if (m_innermostWalkOfImports || !m_queuedFetches.isEmpty()) {
        enqueueFetch(promise, module, requested, referrerAsyncOrder, m_sourceArrivalCount);
        return;
    }
    auto fetch = makeUnique<BatchedFetch>();
    fetch->place = static_cast<uint64_t>(m_sourceArrivalCount) << 32 | m_numberOfTextsAskedFor++;
    fetch->batchNumber = m_batchBeingFulfilled.value_or(m_currentBatchNumber);
    fetch->promise.set(vm, promise);
    fetch->module = module;
    fetch->file = fileOf(module);
    if (requested)
        fetch->requestedRecord.set(vm, requested);
    fetch->referrerAsyncOrder = referrerAsyncOrder;
    fetch->caller = caller;
    fetch->callSequenceNumber = vm.aotState().momentOfLoads;
    fetch->asyncContext.set(vm, loader()->asyncContextOfImport(m_instance.globalObject));
    fetch->precedingDiskReads = host().scheduleFetchFulfillment(m_instance.globalObject);
    m_batchedFetches.addCall(WTF::move(fetch));
}

bool Modules::BatchedFetches::containsCallOf(ModuleID module, ModuleID file) const
{
    auto found = m_callsByFile.find(file);
    return found != m_callsByFile.end() && found->value.containsIf([&](const BatchedFetch* call) { return call->module == module; });
}

void Modules::BatchedFetches::addCall(std::unique_ptr<BatchedFetch> call)
{
    m_callsByFile.add(call->file, Vector<BatchedFetch*, 1> { }).iterator->value.append(call.get());
    m_inOrder.append(call.release());
}

void Modules::BatchedFetches::addImport(std::unique_ptr<BatchedFetch> fetch)
{
    m_importersByFile.add(fetch->file, Vector<BatchedFetch*, 1> { });
    m_inOrder.append(fetch.release());
}

void Modules::BatchedFetches::addImporter(BatchedFetch& call, ModuleID imported)
{
    m_importersByFile.find(imported)->value.append(&call);
    ++call.missingImports;
}

std::unique_ptr<Modules::BatchedFetch> Modules::BatchedFetches::takeFirst()
{
    BatchedFetch& fetch = *m_inOrder.begin();
    fetch.remove();
    return std::unique_ptr<BatchedFetch>(&fetch);
}

void Modules::BatchedFetches::letWait(std::unique_ptr<BatchedFetch> call)
{
    m_waiting.append(call.release());
}

std::unique_ptr<Modules::BatchedFetch> Modules::BatchedFetches::takeWaiting(BatchedFetch& call)
{
    call.remove();
    return std::unique_ptr<BatchedFetch>(&call);
}

void Modules::BatchedFetches::didTakeCall(BatchedFetch& call)
{
    auto calls = m_callsByFile.find(call.file);
    calls->value.removeFirst(&call);
    if (calls->value.isEmpty())
        m_callsByFile.remove(calls);
}

Vector<std::unique_ptr<Modules::BatchedFetch>> Modules::BatchedFetches::takeCalls()
{
    Vector<std::unique_ptr<BatchedFetch>> calls;
    for (auto* fetches : { &m_inOrder, &m_waiting }) {
        while (!fetches->isEmpty()) {
            BatchedFetch& fetch = *fetches->begin();
            fetch.remove();
            std::unique_ptr<BatchedFetch> owned(&fetch);
            if (owned->isCall())
                calls.append(WTF::move(owned));
        }
    }
    m_callsByFile.clear();
    m_importersByFile.clear();
    return calls;
}

void Modules::BatchedFetches::clear()
{
    takeCalls();
}

bool Modules::hasImportsToFetch(ModuleID module)
{
    for (const ModuleRequestData& request : m_table.requests(module)) {
        if (!request.isDeferred && !request.isRequire && !request.isHoisted && textOfImportComesInLaterTurn(request.targetModule(), AskedBy::Import))
            return true;
    }
    return false;
}

bool Modules::hasDeferredFetchOf(ModuleID file)
{
    if (m_batchedFetches.containsCallOf(file))
        return true;
    for (const QueuedFetch& text : m_queuedFetches) {
        if (fileOf(text.module) == file)
            return true;
    }
    return false;
}

bool Modules::hasCallThatWaitsForTextOf(ModuleID file)
{
    auto waits = [&](const auto& text) {
        return fileOf(text.module) == file && !(text.promise->flags() & JSPromise::isFirstResolvingFunctionCalledFlag);
    };
    return m_batchedFetches.containsCallIf(waits) || m_queuedFetches.containsIf(waits);
}

bool Modules::hasDeferredFetchToEvict()
{
    for (size_t file : m_filesToEvictOnceFetched) {
        if (hasDeferredFetchOf(ModuleID(file)))
            return true;
    }
    m_filesToEvictOnceFetched.clearAll();
    return false;
}

void Modules::willRunTestFileAgain(ModuleID file)
{
    if (m_filesToEvictOnceFetched.isEmpty()) [[likely]]
        return;
    bool hasReleasedImport = std::ranges::any_of(m_table.imports(file), [&](const ModuleRequestData& request) { return m_modulesReleasedByLoader.get(moduleLoadedBy(request).index()); });
    if (!hasReleasedImport && !hasImportsToFetch(file))
        m_filesToEvictOnceFetched.clearAll();
}

void Modules::putCallsThatWaitApartInLine()
{
    if (m_batchedFetches.isEmpty()) [[likely]]
        return;
    Vector<std::unique_ptr<BatchedFetch>> calls = m_batchedFetches.takeCalls();
    m_filesWithSource.clearAll();
    std::ranges::sort(calls, { }, [](const auto& call) { return call->place; });
    for (auto& fetch : calls) {
        if (!fetch->requestedRecord)
            m_modulesOfQueuedImports.set(fetch->module.index());
        m_queuedFetches.appendAndBubble(QueuedFetch { fetch->place, WTF::move(fetch->promise), fetch->module, WTF::move(fetch->requestedRecord), fetch->referrerAsyncOrder, std::nullopt, fetch->callSequenceNumber, WTF::move(fetch->asyncContext), { }, 0, fetch->precedingDiskReads }, [&](const QueuedFetch& inLine) {
            return inLine.place > fetch->place;
        });
    }
}

void Modules::clearBatchedFetches()
{
    m_batchedFetches.clear();
    m_filesWithSource.clearAll();
    m_promiseOfJobInWhichLoadAsksForOriginal.clear();
}

void Modules::fetchImports(BatchedFetch& call, ModuleID importer, const BatchedFetch& arrived)
{
    Vector<ModuleID, 16> work { importer };
    while (!work.isEmpty()) {
        ModuleID module = work.takeLast();
        for (const ModuleRequestData& request : m_table.requests(module)) {
            if (request.isDeferred || request.isRequire || request.isHoisted)
                continue;
            ModuleID imported = request.targetModule();
            ModuleID file = fileOf(imported);
            if (file == fileOf(module) || !call.importedFiles.add(file).isNewEntry)
                continue;
            if (m_filesWithSource.get(file.index())) {
                work.append(imported);
                continue;
            }
            if (!m_batchedFetches.isFetchedForImporters(file)) {
                if (!textOfImportComesInLaterTurn(imported, AskedBy::Import))
                    continue;
                auto fetch = makeUnique<BatchedFetch>();
                fetch->batchNumber = arrived.batchNumber;
                fetch->module = imported;
                fetch->file = file;
                bool isBehindLaterBatch = !m_batchedFetches.isEmpty() && m_batchedFetches.last().batchNumber > arrived.batchNumber;
                fetch->precedingDiskReads = isBehindLaterBatch ? host().scheduleFetchFulfillment(m_instance.globalObject) : arrived.precedingDiskReads;
                m_batchedFetches.addImport(WTF::move(fetch));
            }
            m_batchedFetches.addImporter(call, file);
        }
    }
}

bool Modules::tryFulfillFirstBatchedFetch()
{
    auto scope = DECLARE_THROW_SCOPE(*m_instance.vm);
    std::unique_ptr<BatchedFetch> arrived = m_batchedFetches.takeFirst();
    uint32_t batchNumber = arrived->batchNumber;
    bool isDiscarded = m_instance.globalObject->microtaskRunnability() == QueuedTaskResult::Discard;
    Vector<std::unique_ptr<BatchedFetch>, 1> calls;
    if (!arrived->isCall()) {
        m_filesWithSource.set(arrived->file.index());
        for (BatchedFetch* call : m_batchedFetches.takeImportersOf(arrived->file)) {
            --call->missingImports;
            fetchImports(*call, arrived->module, *arrived);
            if (!call->missingImports)
                calls.append(m_batchedFetches.takeWaiting(*call));
        }
        if (calls.size() > 2)
            std::stable_partition(calls.mutableSpan().begin() + 1, calls.mutableSpan().end(), [](const auto& call) { return call->joinsEarlierCall; });
    } else {
        if (!arrived->requestedRecord && !isDiscarded) {
            if (m_batchedFetches.isFetchedForImporters(arrived->file)) {
                arrived->joinsEarlierCall = true;
                arrived->importedFiles.add(arrived->file);
                m_batchedFetches.addImporter(*arrived, arrived->file);
            } else {
                arrived->joinsEarlierCall = m_filesWithSource.get(arrived->file.index());
                fetchImports(*arrived, arrived->module, *arrived);
            }
        }
        if (arrived->missingImports) {
            m_filesWithSource.set(arrived->file.index(), !m_batchedFetches.isFetchedForImporters(arrived->file));
            m_batchedFetches.letWait(WTF::move(arrived));
        } else
            calls.append(WTF::move(arrived));
    }
    for (auto& call : calls) {
        m_batchedFetches.didTakeCall(*call);
        m_filesWithSource.clear(call->file.index());
        for (ModuleID file : call->importedFiles)
            m_filesWithSource.clear(file.index());
    }
    if (isDiscarded)
        return false;
    bool isFollowedInBatch = firstBatchNumber() == batchNumber;
    m_batchBeingFulfilled = isFollowedInBatch ? std::optional(batchNumber) : std::nullopt;
    m_isInJobsAfterArrival = !isFollowedInBatch;
    JSArray* line = nullptr;
    bool settlesInLine = !m_mocks && m_modulesWithPendingMock.isEmpty() && calls.containsIf([&](const auto& call) { return call->joinsEarlierCall; }) && calls.containsIf([&](const auto& call) { return call->file != calls.first()->file; });
    for (auto& call : calls) {
        JSPromise* promise = call->promise.get();
        EnsureStillAliveScope keepsPromise(promise);
        if (settlesInLine && line) {
            JSPromise* loaded = JSPromise::create(*m_instance.vm, m_instance.globalObject->promiseStructure());
            settleInLine(line, promise, loaded);
            RETURN_IF_EXCEPTION(scope, true);
            call->promise.set(*m_instance.vm, loaded);
        }
        makeCallAgain(*call);
        RETURN_IF_EXCEPTION(scope, true);
        if (settlesInLine && !line) {
            bool wasHandled = promise->isHandled();
            line = createLineBehindCall(promise);
            RETURN_IF_EXCEPTION(scope, true);
            if (!wasHandled)
                promise->setFlags(promise->flags() & ~JSPromise::isHandledFlag);
        }
    }
    return true;
}

bool Modules::tryFulfillFirstQueuedFetch()
{
    if (m_instance.globalObject->microtaskRunnability() == QueuedTaskResult::Discard) {
        m_queuedFetches.removeFirst();
        return false;
    }
    fulfillFirstQueuedFetch();
    return true;
}

void Modules::makeCallAgain(BatchedFetch& text)
{
    VM& vm = *m_instance.vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSPromise* promise = text.promise.get();
    if (text.requestedRecord) {
        promise->fulfill(vm, text.requestedRecord.get());
        return;
    }
    AsyncContextOfImportScope asyncContextScope(vm, m_instance.globalObject, text.asyncContext.get());
    SetForScope callSequenceNumber(m_resumingCallSequenceNumber, text.callSequenceNumber);
    bool wasHeldBeforeWalk = holdsLinksOfLoadThatMayFail(text.module);
    JSPromise* loaded = startImport(text.module, text.referrerAsyncOrder, text.caller, ImportSourceState::Arrived, promise);
    bool walkFiledLinks = !wasHeldBeforeWalk && holdsLinksOfLoadThatMayFail(text.module);
    if (scope.exception()) [[unlikely]] {
        promise->rejectWithCaughtException(vm, scope);
        if (walkFiledLinks)
            bringBackLinksOfLoadThatFailed(text.module);
        return;
    }
    if (walkFiledLinks) [[unlikely]] {
        if (loaded->status() == JSPromise::Status::Rejected)
            bringBackLinksOfLoadThatFailed(text.module);
        else
            hearWhetherImportThatLinkedAnewFails(text.module, loaded);
    }
    scope.release();
    if (loaded != promise)
        settleAsLoaderDoesInImportTurns(m_instance.globalObject, promise, loaded);
}

void Modules::forgetMockLaidBehindCallWhoseTextHasCome(ModuleID file)
{
    if (std::optional<uint32_t> callSequenceNumber = std::exchange(m_resumingCallSequenceNumber, std::nullopt))
        forgetMockRegisteredAfter(file, *callSequenceNumber);
}

bool hasBatchedFetches(JSGlobalObject* realm)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->hasBatchedFetches();
}

uint32_t momentOfLoads(JSGlobalObject* realm)
{
    return realm->vm().aotState().momentOfLoads;
}

void forgetMockRegisteredAfter(JSGlobalObject* realm, ModuleID module, uint32_t moment)
{
    if (Modules* modules = modulesOf(realm))
        modules->forgetMockRegisteredAfter(module, moment);
}

void Modules::forgetMockRegisteredAfter(ModuleID module, uint32_t moment)
{
    ModuleID file = fileOf(module);
    if (!m_modulesWithPendingMock.get(file.index()))
        return;
    auto laid = m_pendingMockCalls.find(file);
    if (laid == m_pendingMockCalls.end() || laid->value.moment <= moment || pendingFactoryCallID(file))
        return;
    if (m_importsAwaitingSource.containsIf([&](const ImportAwaitingSource& each) { return each.isMockImport && !each.missingMockFailure && fileOf(each.module) == file; }))
        return;
    if (m_importersEnteredAboveMocks.containsIf([&](const ImportersEnteredAboveMock& above) { return above.mocked == file && above.original; }))
        return;
    forgetMockThatWaits(file);
    forgetCallOfMock(file);
    m_unseenMocks.set(file.index());
    evictAtNextLoad(moduleWithExportsOf(file));
}

void Modules::layUnseenMock(ModuleID file, CallsThatHaveFile calls)
{
    if (m_unseenMocks.get(file.index()))
        deferMock(file, m_mocksRetriedAfterFailure.get(file.index()) ? FactoryFailurePolicy::RetryFactory : FactoryFailurePolicy::CacheError, false, calls);
}

// A require() of the file asks the mock. One of an importer registers the mock, unless a call has registered the file.
void Modules::layUnseenMocksThatRequireComesTo(ModuleID target)
{
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(*m_instance.vm);
    for (size_t index : BitVector(m_unseenMocks)) {
        ModuleID file(index);
        ModuleID imported = moduleWithExportsOf(file);
        if (file == target && isDataFile(file)) {
            if (status(file) <= ModuleStatus::Linked)
                evaluateSynchronously(file, SynchronousEvaluationReason::Require);
            bool isKept = !scope.exception() && tryKeepOriginalIntact(file, false, std::nullopt, true);
            if (!scope.exception() && isKept) {
                leaveDataFileToCallsThatHaveIt(file, CallsWhoseFileIsRegistered::KeepIt);
                m_modulesToEvictOnceLoaded.removeAll(file);
                if (!scope.exception())
                    layUnseenMock(file);
            }
        } else if (isInHandsOfImportCall(file) && (file == target || (!loader()->registryEntry(moduleKey(imported)) && staticImportClosure(target, MockTraversal::Stop).get(imported.index())))) {
            // An import of a CommonJS file is made of what require() has stored.
            m_modulesToEvictOnceLoaded.removeAll(imported);
            layUnseenMock(file, CallsThatHaveFile::GetMock);
        }
        if (scope.exception()) [[unlikely]]
            TRY_CLEAR_EXCEPTION(scope, void());
    }
}

// `bun test` reads a data file during the call, and a load that has failed has read the CommonJS file that it left.
bool Modules::isInHandsOfImportCall(ModuleID file)
{
    return (isDataFile(file) || data(file).kind == ModuleKind::CommonJs) && status(file) <= ModuleStatus::Linked && !isReplacedByMock(file) && isRootOfPendingLoad(moduleWithExportsOf(file));
}

// The load was handed the record during the call, and has registered it in its first job.
void Modules::unregisterRecordSetAsideDuringLoad(JSPromise* settled)
{
    if (m_mocksWithIntactOriginal.isEmpty()) [[likely]]
        return;
    LoadInFlight* load = m_loadsInFlight.find(settled);
    if (!load || isRootOfPendingLoad(load->root) || !m_rootsSetAsideDuringLoad.clear(load->root.index()))
        return;
    if (ModuleRecord* record = displacedRecord(load->root))
        loader()->removeEntriesForRecord(record);
}

void Modules::noteCallThatReadsDataFile(JSPromise* promise, ModuleID file)
{
    if (!data(file).mayBeMocked() || !isDataFile(file) || isMocked(file) || activeMock(file) || isMockPending(file) || hasBeenImported(file))
        return;
    m_callsThatReadDataFiles.removeAllMatching([](const CallThatReadDataFile& call) { return call.promise->status() != JSPromise::Status::Pending; });
    m_callsThatReadDataFiles.append({ Strong<JSPromise>(*m_instance.vm, promise), file });
}

void Modules::leaveDataFileToCallsThatHaveIt(ModuleID file, CallsWhoseFileIsRegistered registered)
{
    auto isOfFile = [&](const CallThatReadDataFile& call) { return call.file == file && call.promise->status() == JSPromise::Status::Pending; };
    if (!m_callsThatReadDataFiles.containsIf(isOfFile)) [[likely]]
        return;
    if (registered == CallsWhoseFileIsRegistered::ArePatched && (loader()->registryEntry(moduleKey(file)) || m_callsThatReadDataFiles.containsIf([&](const auto& call) { return isOfFile(call) && call.hasRunFirstStep; })))
        return;
    auto scope = DECLARE_THROW_SCOPE(*m_instance.vm);
    JSObject* namespaceOfFile = originalNamespace(file);
    RETURN_IF_EXCEPTION(scope, void());
    for (CallThatReadDataFile& call : m_callsThatReadDataFiles) {
        if (isOfFile(call))
            call.namespaceOfFile.set(*m_instance.vm, namespaceOfFile);
    }
}

JSObject* Modules::takeDataFileThatCallRead(JSPromise* promise)
{
    size_t place = m_callsThatReadDataFiles.findIf([&](const CallThatReadDataFile& call) { return call.promise.get() == promise; });
    if (place == notFound) [[likely]]
        return nullptr;
    JSObject* namespaceOfFile = m_callsThatReadDataFiles[place].namespaceOfFile.get();
    m_callsThatReadDataFiles.removeAt(place);
    return namespaceOfFile;
}

void Modules::addImportAwaitingSource(ModuleID module)
{
    VM& vm = *m_instance.vm;
    bool isMockImport = needsOriginalBeforeFactory(module) || needsOriginalBeforeFactory(fileOf(module));
    m_importsAwaitingSource.append({ module, isMockImport });
    m_importsAwaitingSource.last().callSequenceNumber = vm.aotState().momentOfLoads;
    if (!isMockImport)
        return;
    if (isMockedByImporterOfOriginal(fileOf(module)))
        m_mocksImportedAheadOfFactories.set(fileOf(module).index());
    if (hasLoaderSettledOriginalOf(fileOf(module))) {
        m_importsAwaitingSource.last().hasRequestedOriginal = true;
        return;
    }
    if (!m_promiseOfJobInWhichLoadAsksForOriginal)
        m_promiseOfJobInWhichLoadAsksForOriginal.set(vm, JSPromise::create(vm, m_instance.globalObject->promiseStructure()));
    queueStepOfImportInImportTurns(m_promiseOfJobInWhichLoadAsksForOriginal.get(), module, 4);
}

JSPromise* Modules::takeMissingMockFailure(ModuleID module)
{
    size_t place = m_importsAwaitingSource.findIf([&](const ImportAwaitingSource& each) { return each.module == module && each.missingMockFailure && (!m_resumingCallSequenceNumber || each.callSequenceNumber == *m_resumingCallSequenceNumber); });
    if (place == notFound)
        return m_didFinishTests ? nullptr : findMissingMockFailure(module);
    JSPromise* failed = m_importsAwaitingSource[place].missingMockFailure.get();
    m_importsAwaitingSource.removeAt(place);
    return failed;
}

bool Modules::takeImportWithRemovedMock(ModuleID module)
{
    ModuleID file = fileOf(module);
    if (m_modulesWithPendingMock.get(module.index()) || m_modulesWithPendingMock.get(file.index()) || activeMock(module) || activeMock(file) || hasPendingMock(file))
        return false;
    return m_importsAwaitingSource.removeFirstMatching([&](const ImportAwaitingSource& each) { return each.module == module && each.isMockImport && each.hasRequestedOriginal && !each.didRunMocksBeforeSource && !each.missingMockFailure; });
}

bool Modules::isInAnotherLoadGraph(ModuleID file)
{
    auto leadsToFile = [&](ModuleID root) {
        return fileOf(root) != file && modulesInLoadGraph(root, LoadGraphMode::IgnoreMocks).get(file.index());
    };
    if (m_batchedFetches.containsCallIf([&](const BatchedFetch& call) { return leadsToFile(call.module); }))
        return true;
    for (const QueuedFetch& text : m_queuedFetches) {
        if (leadsToFile(text.module))
            return true;
    }
    for (size_t queued : m_modulesOfQueuedImports) {
        if (leadsToFile(ModuleID(queued)))
            return true;
    }
    return false;
}

bool Modules::needsOriginalDespiteMock(ModuleID module)
{
    ModuleID file = fileOf(module);
    if (m_modulesWithPendingMock.get(module.index()) || m_modulesWithPendingMock.get(file.index()) || hasPendingMock(file) || (!activeMock(module) && !activeMock(file)))
        return false;
    if (wasOriginalEvaluated(file) || hasLoaderSettledOriginalOf(file))
        return false;
    return m_importsAwaitingSource.containsIf([&](const ImportAwaitingSource& each) { return each.module == module && each.wasOvertakenByRequire && each.isMockImport && each.hasRequestedOriginal && !each.didRunMocksBeforeSource && !each.missingMockFailure; });
}

void Modules::letLoadInFlightAskForOriginal(ModuleID module)
{
    auto isBookingThatAsksNow = [&](const ImportAwaitingSource& each) { return each.module == module && each.isMockImport && !each.hasRequestedOriginal; };
    size_t place = m_importsAwaitingSource.findIf(isBookingThatAsksNow);
    if (place == notFound)
        return;
    if (m_importsAwaitingSource[place].didRunMocksBeforeSource) {
        m_importsAwaitingSource[place].hasRequestedOriginal = true;
        return;
    }
    VM& vm = *m_instance.vm;
    JSGlobalObject* realm = m_instance.globalObject;
    auto scope = DECLARE_THROW_SCOPE(vm);
    JSPromise* failed = findMissingMockFailure(module);
    if (!failed) {
        Identifier file = moduleKey(fileOf(module));
        loader()->resolve(realm, Identifier::fromString(vm, makeString('\0', file.string())), file, nullptr, true);
        if (scope.exception()) {
            failed = rejectedPromiseWithPendingException(realm, scope);
            failed->markAsHandled();
            m_missingMockFailures.append({ module, Strong<JSPromise>(vm, failed) });
        }
        place = m_importsAwaitingSource.findIf(isBookingThatAsksNow);
        if (place == notFound)
            return;
    }
    m_importsAwaitingSource[place].hasRequestedOriginal = true;
    if (!failed)
        return;
    m_importsAwaitingSource[place].missingMockFailure.set(vm, failed);
    auto isFetchForCall = [&, callSequenceNumber = m_importsAwaitingSource[place].callSequenceNumber](const auto& text) { return text.module == module && text.callSequenceNumber == callSequenceNumber && !(text.promise->flags() & JSPromise::isFirstResolvingFunctionCalledFlag); };
    JSPromise* promiseOfCall = nullptr;
    for (const QueuedFetch& text : m_queuedFetches) {
        if (!promiseOfCall && !text.requested && isFetchForCall(text))
            promiseOfCall = text.promise.get();
    }
    const BatchedFetch* fetchOfCall = nullptr;
    m_batchedFetches.forEachCall([&](const BatchedFetch& call) {
        if (!call.requestedRecord && isFetchForCall(call) && (!fetchOfCall || call.place < fetchOfCall->place))
            fetchOfCall = &call;
    });
    if (!promiseOfCall && fetchOfCall)
        promiseOfCall = fetchOfCall->promise.get();
    if (promiseOfCall)
        RELEASE_AND_RETURN(scope, promiseOfCall->resolve(realm, vm, failed));
}

void Modules::walkInPlaceOfCallsHeldForTextOf(ModuleID file)
{
    size_t place = m_importsAwaitingSource.findIf([&](const ImportAwaitingSource& each) { return each.isMockImport && !each.didRunMocksBeforeSource && fileOf(each.module) == file; });
    if (place == notFound)
        return;
    ModuleID asked = m_importsAwaitingSource[place].module;
    if (!needsOriginalBeforeFactory(asked) && !needsOriginalBeforeFactory(file))
        return;
    if (!host().shouldBypassMock || !host().shouldBypassMock(m_instance.globalObject, m_table.fullPath(file), String(), false)) {
        for (ImportAwaitingSource& each : m_importsAwaitingSource)
            each.wasOvertakenByRequire |= fileOf(each.module) == file;
        return;
    }
    for (ImportAwaitingSource& each : m_importsAwaitingSource)
        each.didRunMocksBeforeSource |= fileOf(each.module) == file;
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(*m_instance.vm);
    {
        SetForScope moduleThatProgramImportsNow(m_moduleThatProgramImportsNow, std::optional(asked));
        SetForScope currentImportTarget(m_currentImportTarget, asked);
        SetForScope currentImportWaitState(m_currentImportWaitState, JSValue());
        runMocksInGraph(asked);
    }
    Exception* exception = scope.exception();
    if (!exception)
        return;
    JSValue error = exception->value();
    if (!scope.tryClearException())
        return;
    noteImportFailedUnderMock(asked, error);
    recordFactoryFailure(file, error);
}

void Modules::updateRetainedImportNamespaces(ModuleID module)
{
    bool isChangedByImport = m_currentImportTarget && (m_modulesWithRunningFactory.isEmpty() || m_modulesWithRunningFactory.get(module.index()) || m_currentImportTarget != m_factoryCallImportTarget);
    if (!isChangedByImport)
        m_lastDeedsOnMocksUnderCallsOfImport.remove(fileOf(module));
    if (m_retainedImportNamespaceCount == (isChangedByImport ? m_mockedImports.size() : 0))
        return;
    JSObject* namespaceHeld = isChangedByImport ? namespaceIfCreated(module, ModulePhase::Evaluation) : nullptr;
    for (MockedImport& call : m_mockedImports.values()) {
        if (call.module != module || call.endedMock != EndedMockRetention::IsForgotten)
            continue;
        if (!isChangedByImport) {
            if (call.namespaceBeforeImportChangedMock)
                --m_retainedImportNamespaceCount;
            call.namespaceBeforeImportChangedMock.clear();
        } else if (!call.namespaceBeforeImportChangedMock) {
            if (JSObject* namespaceObject = namespaceHeld) {
                ++m_retainedImportNamespaceCount;
                call.namespaceBeforeImportChangedMock.set(*m_instance.vm, namespaceObject);
            }
        }
    }
}

void Modules::recordMockedImport(JSPromise* promise, ModuleID module)
{
    unsigned serial = ++m_lastMockedImportSerial;
    m_mockedImports.add(promise, MockedImport { Strong<JSPromise>(*m_instance.vm, promise), moduleWithExportsOf(module), { }, serial });
    m_importsAwaitingFirstStep.append({ serial, promise });
}

void Modules::didRunFirstImportStepSlow(JSPromise* promise)
{
    for (CallThatReadDataFile& call : m_callsThatReadDataFiles)
        call.hasRunFirstStep |= call.promise.get() == promise;
    auto call = m_mockedImports.find(promise);
    if (call != m_mockedImports.end())
        advanceMockedImportsThrough(call->value.serial);
}

void Modules::advanceMockedImportsThrough(unsigned serial)
{
    while (!m_importsAwaitingFirstStep.isEmpty() && m_importsAwaitingFirstStep.first().first <= serial) {
        auto found = m_mockedImports.find(m_importsAwaitingFirstStep.takeFirst().second);
        if (found == m_mockedImports.end())
            continue;
        MockedImport& call = found->value;
        scheduleImportBinding(call.promise.get());
        if (call.endedMock != EndedMockRetention::IsForgotten) [[unlikely]] {
            call.endedMock = EndedMockRetention::IsKept;
            continue;
        }
        auto deed = m_lastDeedsOnMocksUnderCallsOfImport.find(fileOf(call.module));
        if (deed == m_lastDeedsOnMocksUnderCallsOfImport.end() || call.serial > deed->value.lastCallInFrontOfIt)
            continue;
        if (call.namespaceBeforeImportChangedMock) {
            call.namespaceBeforeImportChangedMock.clear();
            --m_retainedImportNamespaceCount;
        }
        if (deed->value.bringsBackFileThatHadRun || !deed->value.mock)
            continue;
        if (!deed->value.viewOfMock) {
            ModuleNamespace* view = ModuleNamespace::create(*m_instance.vm, namespaceStructure(true), call.module, ModulePhase::Evaluation, { });
            view->setMockOfView(*m_instance.vm, deed->value.mock.get());
            deed->value.viewOfMock.set(*m_instance.vm, view);
        }
        call.namespaceBeforeImportChangedMock.set(*m_instance.vm, deed->value.viewOfMock.get());
        ++m_retainedImportNamespaceCount;
    }
    if (m_importsAwaitingFirstStep.isEmpty())
        m_lastDeedsOnMocksUnderCallsOfImport.clear();
}

void Modules::noteDeedOnMockUnderCallsOfImportSlow(ModuleID module, DeedOnMock kind)
{
    LastDeedOnMock& deed = m_lastDeedsOnMocksUnderCallsOfImport.ensure(fileOf(module), [] { return LastDeedOnMock { }; }).iterator->value;
    if (!deed.mock) {
        if (JSObject* mock = activeMock(moduleWithExportsOf(module)))
            deed.mock.set(*m_instance.vm, mock);
    }
    deed.lastCallInFrontOfIt = m_lastMockedImportSerial;
    deed.bringsBackFileThatHadRun = kind == DeedOnMock::Ends && (hasIntactOriginal(module) || wasPatchedAfterEvaluation(module));
}

void Modules::keepMockForPendingImports(ModuleID module, MockChange change)
{
    if (m_mockedImports.isEmpty()) [[likely]]
        return;
    if (change == MockChange::Replaced) {
        for (MockedImport& call : m_mockedImports.values()) {
            if (call.module == moduleWithExportsOf(module))
                call.hasProvisionalView = false;
        }
    }
    ModuleRecord* original = displacedRecord(module);
    if (!original || (original->isSCCEvaluated() && !original->evaluationError()) || wasDisplacedAfterFailure(module) || wasMockedAfterFailure(module))
        return;
    ModuleID mocked = moduleWithExportsOf(module);
    JSObject* mock = activeMock(mocked);
    if (!mock)
        return;
    ModuleNamespace* view = nullptr;
    for (MockedImport& call : m_mockedImports.values()) {
        if (call.module != mocked || call.namespaceBeforeImportChangedMock || m_importsAwaitingFirstStep.containsIf([&](const auto& waiting) { return waiting.first == call.serial; }))
            continue;
        if (!view) {
            view = ModuleNamespace::create(*m_instance.vm, namespaceStructure(true), mocked, ModulePhase::Evaluation, { });
            view->setMockOfView(*m_instance.vm, mock);
        }
        call.namespaceBeforeImportChangedMock.set(*m_instance.vm, view);
        call.hasProvisionalView = change == MockChange::Removed && !call.isBoundToMock;
        ++m_retainedImportNamespaceCount;
    }
}

// Nothing that the module ran comes back when the mock ends.
void Modules::keepEndingMockForImportsInFlight(ModuleID module)
{
    if (m_mockedImports.isEmpty()) [[likely]]
        return;
    ModuleID mocked = moduleWithExportsOf(module);
    JSObject* mock = activeMock(mocked);
    if (!mock || hasIntactOriginal(module) || displacedRecord(module) || isPatchedByMock(module))
        return;
    ModuleNamespace* view = nullptr;
    for (MockedImport& call : m_mockedImports.values()) {
        if (call.module != mocked || call.endedMock != EndedMockRetention::IsForgotten)
            continue;
        bool awaitsFirstStep = m_importsAwaitingFirstStep.containsIf([&](const auto& waiting) { return waiting.first == call.serial; });
        call.endedMock = awaitsFirstStep ? EndedMockRetention::IsKeptUntilRequire : EndedMockRetention::IsKept;
        if (call.namespaceBeforeImportChangedMock)
            continue;
        JSObject* kept = awaitsFirstStep ? nullptr : namespaceIfCreated(mocked, ModulePhase::Evaluation);
        if (!kept) {
            if (!view) {
                view = ModuleNamespace::create(*m_instance.vm, namespaceStructure(true), mocked, ModulePhase::Evaluation, { });
                view->setMockOfView(*m_instance.vm, mock);
            }
            kept = view;
        }
        call.namespaceBeforeImportChangedMock.set(*m_instance.vm, kept);
        ++m_retainedImportNamespaceCount;
    }
}

static JSC_DECLARE_HOST_FUNCTION(importBindingJob);

JSC_DEFINE_HOST_FUNCTION(importBindingJob, (JSGlobalObject* realm, CallFrame* callFrame))
{
    if (Modules* modules = modulesOf(realm))
        modules->didBindImportToMock(uncheckedDowncast<JSPromise>(callFrame->argument(1)));
    return JSValue::encode(jsUndefined());
}

void Modules::scheduleImportBinding(JSPromise* importPromise)
{
    VM& vm = *m_instance.vm;
    JSGlobalObject* realm = m_instance.globalObject;
    JSPromise* tick = JSPromise::create(vm, realm->promiseStructure());
    tick->fulfill(vm, jsUndefined());
    JSFunction* didBind = JSFunction::create(vm, realm, 2, String(), importBindingJob, ImplementationVisibility::Private);
    tick->performPromiseThenWithContext(vm, realm, didBind, didBind, jsUndefined(), importPromise);
}

void Modules::didBindImportToMock(JSPromise* promise)
{
    auto found = m_mockedImports.find(promise);
    if (found == m_mockedImports.end())
        return;
    MockedImport& call = found->value;
    call.isBoundToMock = true;
    if (!std::exchange(call.hasProvisionalView, false) || !call.namespaceBeforeImportChangedMock)
        return;
    call.namespaceBeforeImportChangedMock.clear();
    --m_retainedImportNamespaceCount;
}

void Modules::clearRetainedImportNamespaces()
{
    m_lastDeedsOnMocksUnderCallsOfImport.clear();
    if (!m_retainedImportNamespaceCount)
        return;
    m_retainedImportNamespaceCount = 0;
    for (MockedImport& call : m_mockedImports.values()) {
        if (call.endedMock == EndedMockRetention::IsKept) {
            m_retainedImportNamespaceCount += !!call.namespaceBeforeImportChangedMock;
            continue;
        }
        call.endedMock = EndedMockRetention::IsForgotten;
        call.namespaceBeforeImportChangedMock.clear();
    }
}

JSObject* Modules::takeRetainedImportNamespace(JSPromise* importPromise, bool* isViewOfEndedMock)
{
    auto call = m_mockedImports.find(importPromise);
    if (call == m_mockedImports.end())
        return nullptr;
    JSObject* namespaceObject = call->value.namespaceBeforeImportChangedMock.get();
    if (namespaceObject)
        --m_retainedImportNamespaceCount;
    if (isViewOfEndedMock)
        *isViewOfEndedMock = call->value.endedMock != EndedMockRetention::IsForgotten;
    m_mockedImports.remove(call);
    return namespaceObject;
}

static JSC_DECLARE_HOST_FUNCTION(resumeLoadAfterFactory);

JSC_DEFINE_HOST_FUNCTION(resumeLoadAfterFactory, (JSGlobalObject* realm, CallFrame* callFrame))
{
    auto* load = uncheckedDowncast<InternalFieldTuple>(callFrame->argument(1));
    auto* root = uncheckedDowncast<ModuleRecord>(load->getInternalField(0));
    auto* payload = uncheckedDowncast<ModuleLoaderPayload>(load->getInternalField(1));
    root->setMayMeetNewMocks();
    InternalMicrotask job = payload->deferred() ? InternalMicrotask::DynamicImportDeferLoadSettled : InternalMicrotask::DynamicImportLoadSettled;
    realm->queueMicrotask(realm->vm(), job, static_cast<uint8_t>(JSPromise::Status::Fulfilled), root, jsUndefined(), payload);
    return JSValue::encode(jsUndefined());
}

static JSC_DECLARE_HOST_FUNCTION(rejectLoadAfterFactory);

JSC_DEFINE_HOST_FUNCTION(rejectLoadAfterFactory, (JSGlobalObject* realm, CallFrame* callFrame))
{
    auto* load = uncheckedDowncast<InternalFieldTuple>(callFrame->argument(1));
    uncheckedDowncast<ModuleLoaderPayload>(load->getInternalField(1))->promise()->reject(realm->vm(), callFrame->argument(0));
    return JSValue::encode(jsUndefined());
}

static JSC_DECLARE_HOST_FUNCTION(waitForNextFactory);
static JSC_DECLARE_HOST_FUNCTION(callNextFactoriesOfLoadThatFailed);

JSC_DEFINE_HOST_FUNCTION(waitForNextFactory, (JSGlobalObject*, CallFrame* callFrame))
{
    return JSValue::encode(callFrame->argument(1));
}

JSC_DEFINE_HOST_FUNCTION(callNextFactoriesOfLoadThatFailed, (JSGlobalObject* realm, CallFrame* callFrame))
{
    if (Modules* modules = modulesOf(realm))
        modules->callFactoriesOfLoadThatFailed(ModuleID(callFrame->argument(1).asUInt32()), Modules::IsInJobOfItsOwn::Yes);
    return JSValue::encode(jsUndefined());
}

JSPromise* Modules::callFactoriesInGraph(ModuleID root)
{
    VM& vm = *m_instance.vm;
    if (status(root) > ModuleStatus::Linked || !(hasPendingMocks() || (m_mocks && vm.synchronousModuleQueue())))
        return nullptr;
    JSGlobalObject* realm = m_instance.globalObject;
    auto scope = DECLARE_THROW_SCOPE(vm);
    SetForScope factoriesCalledFor(m_factoriesCalledFor, std::max(m_factoriesCalledFor, FactoriesCalledFor::Loader));
    JSValue state;
    if (!vm.synchronousModuleQueue()) {
        bool factoryHasNotSettled = runMocksInGraphForLoadThatWaits(root);
        RETURN_IF_EXCEPTION(scope, nullptr);
        RELEASE_AND_RETURN(scope, factoryHasNotSettled ? pendingFactoryInGraph(root, PendingFactoryRequester::ImportCall, state) : nullptr);
    }
    SetForScope evaluatesSynchronously(m_evaluatesSynchronously, true);
    SetForScope requireRunsMocks(vm.aotState().requireRunsMocks, true);
    SetForScope currentRequireTarget(m_currentRequireTarget, vm.synchronousModuleQueue()->keepsPostponedRequests ? root : m_currentRequireTarget);
    SetForScope requiringModule(m_requiringModule, ModuleID());
    SetForScope shouldContinuePastPendingFactories(m_shouldContinuePastPendingFactories, true);
    SetForScope finishesLoadsOfFactoriesBeforeWalk(m_finishesLoadsOfFactoriesBeforeWalk, false);
    bool factoryHasNotSettled = runMocksInGraph(root);
    RETURN_IF_EXCEPTION(scope, nullptr);
    JSPromise* factories = nullptr;
    while (factoryHasNotSettled) {
        JSPromise* next = pendingFactoryInGraph(root, PendingFactoryRequester::Loader, state);
        RETURN_IF_EXCEPTION(scope, nullptr);
        if (!next)
            break;
        next->markAsHandled();
        if (JSPromise* earlier = std::exchange(factories, next)) {
            factories = JSPromise::create(vm, realm->promiseStructure());
            factories->markAsHandled();
            earlier->performPromiseThenWithContext(vm, realm, JSFunction::create(vm, realm, 2, String(), waitForNextFactory, ImplementationVisibility::Private), jsUndefined(), factories, next);
        }
    }
    if (JSValue stateOfRequire; !factories && mockWhoseFactoryHoldsUpRequire(root, isInLoadThatWaitsForFactoryBelow(root)))
        RELEASE_AND_RETURN(scope, pendingFactoryInGraph(root, PendingFactoryRequester::Require, stateOfRequire));
    return factories;
}

JSPromise* Modules::callFactoriesForWalk(ModuleID importer, CyclicModuleRecord* rootOfWalk, bool& isFailureKept)
{
    VM& vm = *m_instance.vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    bool waits = !vm.synchronousModuleQueue();
    JSPromise* factory = nullptr;
    if (waits && sharesFactoryWithWalkThatWaits(importer)) [[unlikely]] {
        JSValue state;
        factory = pendingFactoryInGraph(importer, PendingFactoryRequester::ImportCall, state);
        RETURN_IF_EXCEPTION(scope, nullptr);
    }
    if (!factory) {
        m_didFactoryThatIsRetriedThrow = false;
        factory = callFactoriesInGraph(importer);
        isFailureKept = !m_didFactoryThatIsRetriedThrow;
    }
    if (Exception* exception = scope.exception()) [[unlikely]] {
        for (WalkThatWaitsForFactory& walk : m_walksThatWaitForFactories) {
            if (!waits || isFailureKept || walk.importer != importer)
                continue;
            walk.awaited.set(vm, JSPromise::create(vm, m_instance.globalObject->promiseStructure()));
            walk.awaited->rejectAsHandled(vm, exception->value());
        }
        return nullptr;
    }
    if (factory && waits)
        m_walksThatWaitForFactories.append({ Strong<CyclicModuleRecord>(vm, rootOfWalk), importer, Strong<JSPromise>(vm, factory) });
    return factory;
}

bool Modules::sharesFactoryWithWalkThatWaits(ModuleID importer)
{
    if (m_walksThatWaitForFactories.isEmpty() || status(importer) > ModuleStatus::Linked)
        return false;
    BitVector awaited;
    for (const WalkThatWaitsForFactory& walk : m_walksThatWaitForFactories)
        awaited.merge(modulesInLoadGraph(walk.importer));
    awaited.filter(modulesInLoadGraph(importer));
    awaited.filter(mocksOfFilesAndLibraryModules());
    for (size_t index : awaited) {
        ModuleID mocked(index);
        if (!activeMock(mocked) && pendingFactoryCallID(mocked) && !m_factoryLoadedImporters.contains(std::pair { importer, mocked }))
            return true;
    }
    return false;
}

JSValue Modules::takeErrorOfFactoryThatWalkWaitedFor(CyclicModuleRecord* rootOfWalk)
{
    if (m_walksThatWaitForFactories.isEmpty()) [[likely]]
        return { };
    m_walksThatWaitForFactories.removeAllMatching([](const WalkThatWaitsForFactory& walk) {
        return walk.root->status() > CyclicModuleRecord::Status::Linked;
    });
    size_t index = m_walksThatWaitForFactories.findIf([&](const WalkThatWaitsForFactory& walk) {
        return walk.root.get() == rootOfWalk && walk.awaited->status() != JSPromise::Status::Pending;
    });
    if (index == notFound)
        return { };
    JSPromise* awaited = m_walksThatWaitForFactories[index].awaited.get();
    m_walksThatWaitForFactories.removeAt(index);
    return awaited->status() == JSPromise::Status::Rejected ? awaited->result() : JSValue();
}

void Modules::callFactoriesOfLoadThatFailed(ModuleID root, IsInJobOfItsOwn isInJobOfItsOwn)
{
    VM& vm = *m_instance.vm;
    JSGlobalObject* realm = m_instance.globalObject;
    if (vm.hasPendingTerminationException())
        return;
    auto scope = DECLARE_THROW_SCOPE(vm);
    Exception* failure = scope.exception();
    TRY_CLEAR_EXCEPTION(scope, void());
    auto isBelowRoot = [&](const ModuleHeldAheadOfLink& held) { return held.root == root; };
    JSPromise* factory = nullptr;
    {
        SetForScope factoriesCalledFor(m_factoriesCalledFor, FactoriesCalledFor::LoadThatFailed);
        factory = callFactoriesInGraph(root);
        if (JSValue state; !factory && !scope.exception() && m_modulesHeldAheadOfLink.containsIf(isBelowRoot)) [[unlikely]]
            factory = pendingFactoryInGraph(root, PendingFactoryRequester::ImportCall, state);
    }
    TRY_CLEAR_EXCEPTION(scope, void());
    if (!factory && isInJobOfItsOwn == IsInJobOfItsOwn::No && m_modulesHeldAheadOfLink.containsIf(isBelowRoot)) [[unlikely]] {
        factory = JSPromise::create(vm, realm->promiseStructure());
        factory->fulfill(vm, jsUndefined());
    }
    for (size_t index; !factory && (index = m_modulesHeldAheadOfLink.findIf(isBelowRoot)) != notFound;) {
        ModuleID module = m_modulesHeldAheadOfLink[index].module;
        m_modulesHeldAheadOfLink.removeAt(index);
        if (!hasNotBegun(module))
            continue;
        JSPromise* evaluation = evaluate(module, std::nullopt, nullptr);
        RETURN_IF_EXCEPTION(scope, void());
        evaluation->markAsHandled();
    }
    if (factory && !vm.synchronousModuleQueue()) {
        JSFunction* callNext = JSFunction::create(vm, realm, 2, String(), callNextFactoriesOfLoadThatFailed, ImplementationVisibility::Private);
        factory->performPromiseThenWithContext(vm, realm, callNext, callNext, jsUndefined(), jsNumber(root.index()));
    }
    if (failure)
        throwException(realm, scope, failure);
}

bool Modules::callFactoriesAheadOfFailure(WalkOfImports& walk, JSValue& error)
{
    auto scope = DECLARE_THROW_SCOPE(*m_instance.vm);
    WalkOfImports* outermost = &walk;
    while (outermost->outer && outermost->outer->visited == walk.visited)
        outermost = outermost->outer;
    catchUpWithList(walk);
    m_mockThatEndedLoad = std::nullopt;
    JSPromise* factories = nullptr;
    {
        SetForScope factoriesCalledFor(m_factoriesCalledFor, FactoriesCalledFor::LoadThatFailed);
        factories = callFactoriesInGraph(outermost->root);
    }
    Exception* exception = scope.exception();
    TRY_CLEAR_EXCEPTION(scope, false);
    if (exception && m_mockThatEndedLoad && walk.reached.get(moduleWithExportsOf(*m_mockThatEndedLoad).index())) {
        error = exception->value();
        return false;
    }
    walk.outcome = walk.walkOfLoader->didCallFactoriesAheadOfFailure(factories);
    return true;
}

bool Modules::tryDeferForFactories(ModuleRecord& root, JSCell* payload)
{
    VM& vm = *m_instance.vm;
    JSGlobalObject* realm = m_instance.globalObject;
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    JSPromise* factory = callFactoriesInGraph(root.module());
    if (Exception* exception = scope.exception()) [[unlikely]] {
        JSValue error = exception->value();
        if (scope.tryClearException())
            uncheckedDowncast<ModuleLoaderPayload>(payload)->promise()->reject(vm, error);
        return true;
    }
    if (!factory)
        return false;
    auto* load = InternalFieldTuple::create(vm, realm->internalFieldTupleStructure(), &root, payload);
    JSFunction* resume = JSFunction::create(vm, realm, 2, String(), resumeLoadAfterFactory, ImplementationVisibility::Private);
    JSFunction* reject = JSFunction::create(vm, realm, 2, String(), rejectLoadAfterFactory, ImplementationVisibility::Private);
    factory->performPromiseThenWithContext(vm, realm, resume, reject, jsUndefined(), load);
    return true;
}

static Modules* modulesIfInitialized(Instance* instance)
{
    return instance->state ? instance->state->modules.get() : nullptr;
}

bool fulfillDeferredFetches(VM& vm, uint64_t completedDiskReads)
{
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    VMState& state = vm.aotState();
    for (Instance* instance : state.instances) {
        Modules* modules = modulesIfInitialized(instance);
        if (!modules || !modules->hasDeferredFetches())
            continue;
        if (!modules->isFirstFetchDue(completedDiskReads))
            return false;
        break;
    }
    for (Instance* instance : state.instances) {
        if (Modules* modules = modulesIfInitialized(instance))
            modules->willFulfillDeferredFetches();
    }
    bool isDelivered = false;
    while (!isDelivered) {
        Modules* first = nullptr;
        for (Instance* instance : state.instances) {
            Modules* modules = modulesIfInitialized(instance);
            if (modules && modules->hasDeferredFetches()) {
                first = modules;
                break;
            }
        }
        if (!first)
            return true;
        std::optional<uint32_t> batchNumber = first->firstBatchNumber();
        isDelivered = batchNumber ? first->tryFulfillFirstBatchedFetch() : first->tryFulfillFirstQueuedFetch();
        if (scope.exception()) [[unlikely]]
            return true;
    }
    return true;
}

std::optional<uint32_t> firstDeferredBatchNumber(VM& vm)
{
    for (Instance* instance : vm.aotState().instances) {
        if (Modules* modules = modulesIfInitialized(instance); modules && modules->hasDeferredFetches())
            return modules->firstBatchNumber();
    }
    return std::nullopt;
}

void didDrainDeferredFetchJobs(VM& vm)
{
    for (Instance* instance : vm.aotState().instances) {
        if (Modules* modules = modulesIfInitialized(instance))
            modules->didDrainDeferredFetchJobs();
    }
}

bool shouldDeferFetchFulfillment(JSGlobalObject* realm, ModuleID module)
{
    if (!realm->vm().aotState().importFrameInLoader) [[likely]]
        return false;
    Modules* modules = modulesOf(realm);
    return modules && modules->isTestRun() && !modules->hasTextAtHand() && modules->textOfImportComesInLaterTurn(module, Modules::AskedBy::Loader);
}

bool tryEvictRequirerOfOriginal(JSGlobalObject* realm, ModuleID module)
{
    auto scope = DECLARE_THROW_SCOPE(realm->vm());
    Modules* modules = modulesOf(realm);
    bool isEvicted = modules && modules->tryEvictRequirerOfOriginal(module);
    RETURN_IF_EXCEPTION(scope, false);
    return isEvicted;
}

bool wasOriginalRunForStatement(JSGlobalObject* realm, ModuleID file)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->wasOriginalRunForStatement(file);
}

bool takeRequirerOfOwnOriginal(JSGlobalObject* realm, ModuleID module)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->takeRequirerOfOwnOriginal(module);
}

void didRequireOwnOriginal(JSGlobalObject* realm, ModuleID module)
{
    if (Modules* modules = modulesOf(realm))
        modules->didRequireOwnOriginal(module);
}

void willEndMocksOfTestFile(JSGlobalObject* realm)
{
    if (Modules* modules = modulesOf(realm))
        modules->willEndMocksOfTestFile();
}

void didEndMocksOfTestFile(JSGlobalObject* realm)
{
    if (Modules* modules = modulesOf(realm))
        modules->didEndMocksOfTestFile();
}

bool isOriginalEvicted(JSGlobalObject* realm, ModuleID mocked)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->isOriginalEvicted(mocked);
}

bool wasEvictedOnceLoaded(JSGlobalObject* realm, ModuleID module)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->wasEvictedOnceLoaded(module);
}

void didPatchPendingMock(JSGlobalObject* realm, ModuleID mocked)
{
    Modules* modules = modulesOf(realm);
    if (modules && modules->isAwaitedByDetachedLoad(mocked) && !modules->hasIntactOriginal(mocked))
        modules->didPatchPendingMock(mocked);
}

void evictAbandonedModules(JSGlobalObject* realm)
{
    if (Modules* modules = modulesOf(realm))
        modules->evictAbandonedModules();
}

void evictAtNextLoad(JSGlobalObject* realm, ModuleID module)
{
    if (Modules* modules = modulesOf(realm))
        modules->evictAtNextLoad(module);
}

void shareWithLoadsUnderWay(JSGlobalObject* realm, ModuleID file)
{
    if (Modules* modules = modulesOf(realm))
        modules->shareWithLoadsUnderWay(file);
}

void evictLoadedModules(JSGlobalObject* realm, std::span<const uint32_t> askedForAgain)
{
    if (Modules* modules = modulesOf(realm))
        modules->evictLoadedModules(false, Modules::IsAnswerToRequireOwed::No, askedForAgain);
}

bool wasOriginalRequiredFirst(JSGlobalObject* realm, ModuleID file)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->wasOriginalRequiredFirst(file);
}

BitVector filesImportedByLoad(JSGlobalObject* realm, ModuleID root)
{
    Modules* modules = modulesOf(realm);
    return modules ? modules->filesImportedByLoad(root) : BitVector();
}

BitVector filesImportedByLoadsUnderWay(JSGlobalObject* realm)
{
    Modules* modules = modulesOf(realm);
    return modules ? modules->filesImportedByLoadsUnderWay() : BitVector();
}

bool isMockUnseen(JSGlobalObject* realm, ModuleID mocked)
{
    Modules* modules = modulesOf(realm);
    return modules && modules->isMockUnseen(mocked);
}

void didFetch(JSGlobalObject* realm, AbstractModuleRecord* record)
{
    if (auto* compiled = dynamicDowncast<ModuleRecord>(record))
        compiled->setMomentFetched(realm->vm().aotState().momentOfLoads);
}

void deferFetchFulfillment(JSGlobalObject* realm, ModuleID module, JSPromise* fetched, AbstractModuleRecord* record)
{
    modulesOf(realm)->holdTextOfCall(fetched, module, uncheckedDowncast<ModuleRecord>(record), std::nullopt, Modules::ImportCaller::CompiledCode);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
