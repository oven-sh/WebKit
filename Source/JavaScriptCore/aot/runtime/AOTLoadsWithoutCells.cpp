/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "AOTLoadsWithoutCells.h"

#if ENABLE(AOT)

#include "AOTInstance.h"
#include "AOTModuleMicrotasks.h"
#include "AOTModules.h"
#include "AOTRuntimeReporter.h"
#include "AOTState.h"
#include "AOTVMState.h"
#include "JSCInlines.h"
#include "JSMicrotask.h"
#include "JSModuleLoader.h"
#include "MicrotaskQueueInlines.h"
#include "ModuleGraphLoadingState.h"
#include "ModuleLoadingContext.h"
#include "ModuleRegistryEntry.h"
#include "StrongInlines.h"
#include "VMInlines.h"
#include <algorithm>
#include <wtf/SetForScope.h>
#include <wtf/TZoneMallocInlines.h>

namespace JSC { namespace AOT {

WTF_MAKE_TZONE_ALLOCATED_IMPL(LoadsWithoutCells);

void LoadsWithoutCells::walk(uint32_t number, ModuleID start)
{
    auto scope = DECLARE_THROW_SCOPE(*m_modules.m_instance.vm);
    walkModules(
        *m_loads[number], start,
        [&](ModuleID module) {
            ModuleVisit result = visit(number, module);
            EXCEPTION_ASSERT(!!scope.exception() == (result == ModuleVisit::Threw));
            return result;
        },
        [&](ModuleID) {
            scope.release();
            endLoad(number);
        });
}

LoadsWithoutCells::LoadsWithoutCells(Modules& modules)
    : m_modules(modules)
{
    if (unsigned seed = Options::seedForCellsOfLoads()) [[unlikely]]
        m_random = WeakRandom(seed);
}

LoadsWithoutCells::~LoadsWithoutCells() = default;

// A load that failed leaves steps of other modules behind, which outlive the promise of the import.
bool LoadsWithoutCells::isDone() const
{
    if (m_stepsUnderWay)
        return false;
    auto isLoading = [](const auto& load) {
        return !load->isOver && (!load->state || load->state->isLoading());
    };
    auto hasStepAhead = [](const auto& loaded) {
        return loaded->queued || !loaded->isFetched;
    };
    return std::ranges::none_of(m_loads, isLoading) && std::ranges::none_of(m_loaded, hasStepAhead);
}

void LoadsWithoutCells::forgetLoadsIfDone()
{
    if (m_loads.isEmpty() || !isDone())
        return;
    // A later import() of a module that has not run finds in the registry that it is loaded.
    auto loadedModules = std::exchange(m_loaded, { });
    clear();
    m_firstModule += loadedModules.size();
    for (auto& loaded : loadedModules) {
        if (loaded->hasCells || m_modules.status(loaded->module) == ModuleStatus::Evaluated)
            continue;
        loaded->number = m_loaded.size();
        m_numbers.add(loaded->module, loaded->number);
        m_loaded.append(WTF::move(loaded));
    }
    if (isEmpty())
        m_modules.loader()->setRealmWithLoadsWithoutCells(nullptr);
}

void LoadsWithoutCells::clear()
{
    m_firstModule += m_loaded.size();
    m_firstLoad += m_loads.size();
    m_graphs.clear();
    m_loads.clear();
    m_loaded.clear();
    m_numbers.clear();
    m_requests.clear();
    m_isLeftToLoader = false;
}

bool LoadsWithoutCells::mayLoadWithoutCells() const
{
    Modules& modules = m_modules;
    VM& vm = *modules.m_instance.vm;
    if (modules.isTestRun() || vm.synchronousModuleQueue())
        return false;
    if (modules.m_mocks || modules.m_activeMockCount || !modules.m_modulesWithPendingMock.isEmpty() || !modules.m_evictedFiles.isEmpty())
        return false;
    if (modules.m_table.hasLoadFailures() || modules.m_table.hasSourceStamps())
        return false;
    return !modules.host().hasResolvePlugins || !modules.host().hasResolvePlugins(modules.m_instance.globalObject);
}

bool LoadsWithoutCells::isLoadedWithoutCells(ModuleID module)
{
    const ModuleData& moduleData = m_modules.data(module);
    if (!m_modules.isLoadedWithRequests(module) || m_modules.isCommonJSModuleOrFacade(module) || moduleData.isLoadedByLoader() || moduleData.reachesUncompiledCode())
        return false;
    return std::ranges::none_of(m_modules.m_table.imports(module), [](const ModuleRequestData& request) {
        return request.isDeferred;
    });
}

// The loader finishes a request of a module that its registry holds the record of at once.
bool LoadsWithoutCells::doesLoaderHaveRecord(ModuleID module)
{
    ModuleRecord* record = m_modules.recordIfExists(module);
    if (!record || m_modules.isEntryPointOfRealm(module) || m_modules.m_instance.vm->synchronousModuleQueue())
        return false;
    ModuleRegistryEntry* entry = m_modules.loader()->moduleMap().get({ record->moduleKey().impl(), ScriptFetchParameters::Type::JavaScript }).get();
    return entry && entry->record() == record && !entry->fetchError();
}

LoadsWithoutCells::LoadedModule* LoadsWithoutCells::find(ModuleID module) const
{
    auto found = m_numbers.find(module);
    return found == m_numbers.end() ? nullptr : m_loaded[found->value].get();
}

// Like requestedModules() of a record that the loader has walked.
bool LoadsWithoutCells::hasRequests(ModuleID module) const
{
    auto walked = m_requests.find(module);
    return walked != m_requests.end() && !walked->value.isEmpty();
}

bool LoadsWithoutCells::isNewWithoutRecord(ModuleID module) const
{
    LoadedModule* loaded = find(module);
    return loaded && !loaded->isUnlinked && m_modules.storedStatus(module) == StoredModuleStatus::Unlinked;
}

bool LoadsWithoutCells::isUnlinkedWithoutRecord(ModuleID module) const
{
    LoadedModule* loaded = find(module);
    return loaded && loaded->isUnlinked && m_modules.storedStatus(module) == StoredModuleStatus::Unlinked;
}

uint32_t LoadsWithoutCells::graphOf(ModuleGraphLoadingState& state)
{
    ModuleGraphLoadingState* root = state.rootState() ? state.rootState() : &state;
    size_t known = m_graphs.findIf([&](const auto& graph) { return graph->root.get() == root; });
    if (known != notFound)
        return known;
    auto graph = makeUnique<Graph>();
    graph->root.set(*m_modules.m_instance.vm, root);
    m_graphs.append(WTF::move(graph));
    return m_graphs.size() - 1;
}

uint32_t LoadsWithoutCells::addLoad(ModuleID module, uint32_t graph)
{
    auto load = makeUnique<Load>();
    load->module = module;
    load->graph = graph;
    load->pending = 1;
    load->mayQueueEnd = false;
    m_loads.append(WTF::move(load));
    return m_loads.size() - 1;
}

bool LoadsWithoutCells::tryLoadRequests(ModuleID module, ModuleRecord* record, ModuleGraphLoadingState& state)
{
    if (m_isAskingLoader || m_isLeftToLoader || !mayLoadWithoutCells() || !isLoadedWithoutCells(module)) {
        if (!hasRequests(module))
            return false;
        for (ModuleID target : m_requests.find(module)->value) {
            Identifier key = m_modules.keyOfRequest(target);
            record->appendRequestedModule(key, nullptr, AbstractModuleRecord::ModulePhase::Evaluation);
            record->didRequestCompiledModule(key, target);
        }
        return true;
    }
    uint32_t graph = graphOf(state);
    uint32_t number = addLoad(module, graph);
    Load& load = *m_loads[number];
    load.state.set(*m_modules.m_instance.vm, &state);
    load.record.set(*m_modules.m_instance.vm, record);
    load.isEnteredByLoader = true;
    load.visited.append(module);
    m_graphs[graph]->visited.set(module.index());
    SetForScope stepsUnderWay(m_stepsUnderWay, m_stepsUnderWay + 1);
    auto scope = DECLARE_THROW_SCOPE(*m_modules.m_instance.vm);
    walk(number, module);
    RETURN_IF_EXCEPTION(scope, true);
    if (load.isOver)
        return true;
    load.mayQueueEnd = true;
    state.setPendingModulesCount(state.pendingModulesCount() + 1);
    return true;
}

bool LoadsWithoutCells::isNew(ModuleID module)
{
    if (ModuleRecord* record = m_modules.recordIfExists(module))
        return record->status() == CyclicModuleRecord::Status::New;
    return isNewWithoutRecord(module);
}

ModuleVisit LoadsWithoutCells::visit(uint32_t number, ModuleID module)
{
    VM& vm = *m_modules.m_instance.vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    Load& load = *m_loads[number];
    LoadedModule* loaded = find(module);
    bool isOnWayOfLoad = m_modules.m_levelsOfLoads.contains(module);
    if (loaded && isOnWayOfLoad)
        giveCells(*loaded);
    ModuleRecord* record = m_modules.recordIfExists(module);
    bool isLoadedByLoader = false;
    if (!std::exchange(load.isEnteredByLoader, false)) {
        if (load.visited.contains(module) || !isNew(module))
            return ModuleVisit::IsOver;
        Graph& graph = *m_graphs[load.graph];
        bool wasVisited = graph.visited.set(module.index());
        if (record) {
            wasVisited |= graph.root->containsVisited(record);
            if (!wasVisited)
                graph.root->appendVisited(vm, record);
        }
        // What nested loads have visited, the load at the root of the graph has visited.
        if (wasVisited && load.state && load.state.get() == graph.root.get())
            return ModuleVisit::IsOver;
        if (!wasVisited && record && !m_modules.isLoadedWithRequests(module) && record->requestedModules().isEmpty()) {
            m_modules.countLoaderStep();
            countEvent(vm, RuntimeCounterID::RecordsForStatesOfLoads);
            load.visited.append(module);
            return ModuleVisit::IsOver;
        }
        isLoadedByLoader = record && !hasRequests(module) && (!loaded || isOnWayOfLoad || !record->requestedModules().isEmpty());
        if (wasVisited || !isLoadedByLoader)
            m_modules.countLoaderStep();
        if (wasVisited)
            return ModuleVisit::IsOver;
        load.visited.append(module);
        if (!isLoadedByLoader)
            countEvent(vm, RuntimeCounterID::RecordsForStatesOfLoads);
    }

    if (isLoadedByLoader) {
        {
            SetForScope isAskingLoader(m_isAskingLoader, true);
            record->willLoadRequests(*payloadOf(number));
        }
        RETURN_IF_EXCEPTION(scope, ModuleVisit::Threw);
        auto requests = record->requestedModules();
        load.pending += requests.size();
        for (const AbstractModuleRecord::ModuleRequest& request : requests) {
            requestFromLoader(number, *record, request);
            RETURN_IF_EXCEPTION(scope, ModuleVisit::Threw);
        }
        return ModuleVisit::IsOver;
    }

    Vector<ModuleID, 16> targets;
    if (hasRequests(module))
        targets.appendVector(m_requests.find(module)->value);
    else {
        countEvent(vm, RuntimeCounterID::CompiledModulesWalkedByLoader);
        bool comesInOrderOfRequests = false;
        for (const ModuleRequestData& request : m_modules.m_table.imports(module)) {
            ModuleID target = request.targetModule();
            if (request.isHoisted || m_modules.wasLoadedWithEarlierGraph(target))
                continue;
            if (m_modules.isCommonJSModuleOrFacade(target)) {
                m_modules.noteRequestOfCommonJSFile(target, comesInOrderOfRequests);
                RETURN_IF_EXCEPTION(scope, ModuleVisit::Threw);
            } else if (m_modules.data(target).kind != ModuleKind::Data && !m_modules.isFileOfProgram(target) && !m_modules.isBuiltinModuleNewToLoader(target))
                continue;
            if (!targets.contains(target))
                targets.append(target);
        }
        m_requests.set(module, Vector<ModuleID>(targets.span()));
    }
    load.pending += targets.size();
    for (ModuleID target : targets) {
        this->request(number, module, target);
        RETURN_IF_EXCEPTION(scope, ModuleVisit::Threw);
    }
    return ModuleVisit::IsOver;
}

void LoadsWithoutCells::request(uint32_t number, ModuleID importer, ModuleID target)
{
    LoadedModule* loaded = find(target);
    if (loaded && !loaded->hasCells) {
        if (loaded->hasRecord)
            return continueLoad(number, target);
        loaded->laterImporters.append({ number, importer });
        return;
    }
    if (doesLoaderHaveRecord(target))
        return continueLoad(number, target);
    if (loaded || m_isLeftToLoader || m_modules.m_instance.vm->synchronousModuleQueue() || m_modules.m_levelsOfLoads.contains(target) || m_modules.recordIfExists(target) || !m_modules.isNotLoaded(target) || !isLoadedWithoutCells(target))
        return requestFromLoader(number, importer, target);

    m_modules.noteThatGraphBegins(target);
    auto added = makeUnique<LoadedModule>();
    added->module = target;
    added->importer = { number, importer };
    if (m_numbers.isEmpty())
        m_modules.loader()->setRealmWithLoadsWithoutCells(m_modules.m_instance.globalObject);
    m_numbers.add(target, m_loaded.size());
    added->number = m_loaded.size();
    m_loaded.append(WTF::move(added));
    if (!m_modules.tryDeferFetchWithoutCells(target, importer))
        queue(*m_loaded.last(), Step::PipeFetch);
    m_modules.countLoaderStep();
}

void LoadsWithoutCells::requestFromLoader(uint32_t number, ModuleRecord& record, const AbstractModuleRecord::ModuleRequest& request)
{
    VM& vm = *m_modules.m_instance.vm;
    auto scope = DECLARE_THROW_SCOPE(vm);
    ModuleGraphLoadingState* payload = payloadOf(number);
    uint8_t flagsBefore = record.willLoadImportedModule(request.m_specifier);
    JSPromise* promise = m_modules.loader()->hostLoadImportedModule(m_modules.m_instance.globalObject, static_cast<CyclicModuleRecord*>(&record), request, payload, nullptr, false);
    record.didLoadImportedModule(flagsBefore);
    RETURN_IF_EXCEPTION(scope, void());
    if (!record.loadedModules().contains(ModuleMapKey { request.m_specifier.impl(), request.type() }))
        promise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleGraphLoadingError, nullptr, payload);
}

void LoadsWithoutCells::requestFromLoader(uint32_t number, ModuleID importer, ModuleID target)
{
    ModuleRecord* record = recordOf(importer);
    Identifier key = m_modules.keyOfRequest(target);
    record->didRequestCompiledModule(key, target);
    requestFromLoader(number, *record, { key, nullptr, AbstractModuleRecord::ModulePhase::Evaluation });
}

void LoadsWithoutCells::continueLoad(uint32_t number, ModuleID target)
{
    Load& load = *m_loads[number];
    if (load.isOver || (load.state && !load.state->isLoading()))
        return;
    if (!load.containsVisited(target))
        walk(number, target);
    else if (!load.takePendingModule())
        endLoad(number);
}

void LoadsWithoutCells::endLoad(uint32_t number)
{
    Load& load = *m_loads[number];
    load.isOver = true;
    if (!load.mayQueueEnd)
        return;
    if (ModuleGraphLoadingState* state = load.state.get())
        m_modules.loader()->continueModuleLoading(m_modules.m_instance.globalObject, state, static_cast<AbstractModuleRecord*>(load.record.get()));
    else
        queue(*find(load.module), Step::Finish);
}

void LoadsWithoutCells::finish(LoadedModule& loaded)
{
    auto scope = DECLARE_THROW_SCOPE(*m_modules.m_instance.vm);
    continueLoad(loaded.importer.load, loaded.module);
    RETURN_IF_EXCEPTION(scope, void());
    loaded.isLoaded = true;
    for (const Importer& importer : std::exchange(loaded.laterImporters, { }))
        queueJob(Step::FinishForLaterImporter, jsNumber(m_firstLoad + importer.load), jsNumber(loaded.module.index()));
}

void LoadsWithoutCells::queue(LoadedModule& loaded, Step step)
{
    loaded.queued = step;
    queueJob(step, jsNumber(m_firstModule + loaded.number), jsUndefined());
}

void LoadsWithoutCells::queueJob(Step step, JSValue first, JSValue second)
{
    VM& vm = *m_modules.m_instance.vm;
    if (vm.synchronousModuleQueue()) [[unlikely]]
        vm.m_synchronousModuleQueue->tasks.append({ InternalMicrotask::CompiledModuleLoadStep, static_cast<uint8_t>(step), first, second, jsUndefined() });
    else
        m_modules.m_instance.globalObject->queueMicrotask(vm, InternalMicrotask::CompiledModuleLoadStep, static_cast<uint8_t>(step), first, second, jsUndefined());
}

void LoadsWithoutCells::runStep(uint8_t jobStep, JSValue first, JSValue second)
{
    SetForScope stepsUnderWay(m_stepsUnderWay, m_stepsUnderWay + 1);
    Step step = static_cast<Step>(jobStep);
    uint64_t number = static_cast<uint64_t>(first.asNumber());
    if (step == Step::FinishForLaterImporter) {
        if (number >= m_firstLoad)
            continueLoad(number - m_firstLoad, ModuleID(second.asUInt32AsAnyInt()));
        return;
    }
    if (number < m_firstModule)
        return;
    LoadedModule& loaded = *m_loaded[number - m_firstModule];
    if (m_random) [[unlikely]]
        giveCellsAtRandom(loaded);
    if (step == Step::LoadRequests && m_modules.m_levelsOfLoads.contains(loaded.module))
        giveCells(loaded);
    loaded.queued = std::nullopt;
    if (loaded.hasCells)
        return runStepOfLoader(loaded, step);
    switch (step) {
    case Step::PipeFetch:
        loaded.isFetched = true;
        return queue(loaded, Step::SettleFetch);
    case Step::SettleFetch:
        return queue(loaded, Step::StoreRecord);
    case Step::StoreRecord:
        loaded.hasRecord = true;
        return queue(loaded, Step::LoadRequests);
    case Step::LoadRequests: {
        uint32_t own = addLoad(loaded.module, m_loads[loaded.importer.load]->graph);
        loaded.load = own;
        auto scope = DECLARE_THROW_SCOPE(*m_modules.m_instance.vm);
        walk(own, loaded.module);
        RETURN_IF_EXCEPTION(scope, void());
        m_loads[own]->mayQueueEnd = true;
        if (m_loads[own]->isOver)
            queue(loaded, Step::Finish);
        return;
    }
    case Step::Finish:
        return finish(loaded);
    case Step::FinishForLaterImporter:
        break;
    }
    RELEASE_ASSERT_NOT_REACHED();
}

void LoadsWithoutCells::didFetch(ModuleID module)
{
    if (LoadedModule* loaded = find(module))
        queue(*loaded, Step::PipeFetch);
}

void LoadsWithoutCells::didLoadRequest(ModuleGraphLoadingState& payload, AbstractModuleRecord* record)
{
    SetForScope stepsUnderWay(m_stepsUnderWay, m_stepsUnderWay + 1);
    uint64_t number = payload.loadWithoutCells();
    if (number >= m_firstLoad)
        continueLoad(number - m_firstLoad, uncheckedDowncast<ModuleRecord>(record)->module());
}

void LoadsWithoutCells::didEndLoad(const ModuleGraphLoadingState& state)
{
    for (const auto& graph : m_graphs) {
        if (graph->root.get() != &state)
            continue;
        for (const auto& loaded : m_loaded) {
            if (!graph->visited.get(loaded->module.index()))
                continue;
            loaded->isUnlinked = true;
            if (ModuleRecord* record = m_modules.recordIfExists(loaded->module); record && record->status() == CyclicModuleRecord::Status::New)
                record->setStatus(CyclicModuleRecord::Status::Unlinked);
        }
    }
}

ModuleRecord* LoadsWithoutCells::recordOf(ModuleID module)
{
    // Making the record of a module that a load without cells came to runs no code, see isLoadedWithoutCells().
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(*m_modules.m_instance.vm);
    SetForScope isWalkingRequests(m_modules.m_isWalkingRequests, true);
    ModuleRecord* record = m_modules.exposeRecord(module, Modules::RecordHolder::Loader);
    scope.assertNoExceptionExceptTermination();
    return record;
}

void LoadsWithoutCells::didMakeRecord(ModuleID module, ModuleRecord& record)
{
    LoadedModule* loaded = find(module);
    if (!loaded || record.status() != CyclicModuleRecord::Status::New)
        return;
    record.setIsRequestedByWalkedModule();
    if (loaded->isUnlinked)
        record.setStatus(CyclicModuleRecord::Status::Unlinked);
    for (const auto& graph : m_graphs) {
        if (graph->visited.get(module.index()) && !graph->root->containsVisited(&record))
            graph->root->appendVisited(*m_modules.m_instance.vm, &record);
    }
}

static JSPromise* createHandledPromise(VM& vm, JSGlobalObject* realm)
{
    JSPromise* promise = JSPromise::create(vm, realm->promiseStructure());
    promise->markAsHandled();
    return promise;
}

ModuleGraphLoadingState* LoadsWithoutCells::payloadOf(uint32_t number)
{
    Load& load = *m_loads[number];
    if (!load.payload) {
        VM& vm = *m_modules.m_instance.vm;
        auto* payload = ModuleGraphLoadingState::create(vm, createHandledPromise(vm, m_modules.m_instance.globalObject), nullptr);
        payload->setRootState(vm, m_graphs[load.graph]->root.get());
        payload->setLoadWithoutCells(m_firstLoad + number);
        load.payload.set(vm, payload);
    }
    return load.payload.get();
}

ModuleGraphLoadingState* LoadsWithoutCells::giveCellsToAll(ModuleGraphLoadingState& payload)
{
    m_isLeftToLoader = true;
    for (size_t index = 0; index < m_loaded.size(); ++index)
        giveCells(*m_loaded[index]);
    uint64_t number = payload.loadWithoutCells();
    ModuleGraphLoadingState* state = nullptr;
    if (number >= m_firstLoad) {
        const Load& load = *m_loads[number - m_firstLoad];
        state = load.state.get();
        for (ModuleID module : load.visited) {
            if (ModuleRecord* record = state ? m_modules.recordIfExists(module) : nullptr; record && !state->containsVisited(record))
                state->appendVisited(*m_modules.m_instance.vm, record);
        }
    }
    return state ? state : &payload;
}

void LoadsWithoutCells::giveCells(const Identifier& key)
{
    std::optional<ModuleID> module = m_modules.findByKey(key);
    if (LoadedModule* loaded = module ? find(*module) : nullptr)
        giveCells(*loaded);
}

void LoadsWithoutCells::giveCellsAtRandom(LoadedModule& loaded)
{
    if (!m_random->getUint32(4))
        giveCells(loaded);
    if (!m_random->getUint32(16))
        giveCells(*m_loaded[m_random->getUint32(m_loaded.size())]);
    if (m_random->getUint32(256))
        return;
    m_isLeftToLoader = true;
    for (size_t index = 0; index < m_loaded.size(); ++index)
        giveCells(*m_loaded[index]);
}

void LoadsWithoutCells::giveCells(LoadedModule& loaded)
{
    if (std::exchange(loaded.hasCells, true))
        return;
    VM& vm = *m_modules.m_instance.vm;
    JSGlobalObject* realm = m_modules.m_instance.globalObject;
    JSModuleLoader* loader = m_modules.loader();

    ModuleRecord* record = recordOf(loaded.module);
    ModuleRegistryEntry* entry = loader->ensureRegistered(realm, record->moduleKey(), ScriptFetchParameters::Type::JavaScript);
    loaded.record.set(vm, record);
    loaded.entry.set(vm, entry);
    entry->setStatus(ModuleRegistryEntry::Status::Fetching);
    JSPromise* fetched = entry->ensureFetchPromise(realm);
    JSPromise* modulePromise;
    if (!loaded.isFetched)
        modulePromise = entry->ensureModulePromise(realm);
    else {
        fetched->fulfill(vm, record);
        modulePromise = createHandledPromise(vm, realm);
        entry->setModulePromise(vm, modulePromise);
    }
    loaded.modulePromise.set(vm, modulePromise);
    if (loaded.hasRecord) {
        entry->fetchComplete(realm, record);
        modulePromise->fulfill(vm, record);
    }
    JSPromise* loadPromise = createHandledPromise(vm, realm);
    loaded.loadPromise.set(vm, loadPromise);
    entry->setLoadPromise(vm, loadPromise);
    if (loaded.isLoaded) {
        loadPromise->fulfill(vm, record);
        return;
    }

    auto createContext = [&](const Importer& importer, ModuleLoadingContext::Step step) {
        AbstractModuleRecord::ModuleRequest request { record->moduleKey(), nullptr, AbstractModuleRecord::ModulePhase::Evaluation };
        return ModuleLoadingContext::create(vm, loader, step, static_cast<CyclicModuleRecord*>(recordOf(importer.module)), request, payloadOf(importer.load), entry, nullptr);
    };
    ModuleLoadingContext* context = createContext(loaded.importer, ModuleLoadingContext::Step::Main);
    loaded.context.set(vm, context);
    if (!loaded.hasRecord)
        modulePromise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleLoadStep, loadPromise, context);
    else if (loaded.queued != Step::LoadRequests) {
        context->module(vm, record);
        context->setStep(ModuleLoadingContext::Step::Requested);
        if (!loaded.queued) {
            Load& load = *m_loads[*loaded.load];
            JSPromise* requested = createHandledPromise(vm, realm);
            auto* state = ModuleGraphLoadingState::create(vm, requested, nullptr);
            state->setRootState(vm, m_graphs[load.graph]->root.get());
            state->appendVisited(vm, record);
            load.state.set(vm, state);
            load.record.set(vm, record);
            requested->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleLoadStep, loadPromise, context);
        }
    }
    loadPromise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleGraphLoadingError, nullptr, payloadOf(loaded.importer.load));
    for (const Importer& importer : std::exchange(loaded.laterImporters, { })) {
        JSPromise* result = createHandledPromise(vm, realm);
        loadPromise->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleLoadStep, result, createContext(importer, ModuleLoadingContext::Step::Cached));
        result->performPromiseThenWithInternalMicrotask(vm, InternalMicrotask::ModuleGraphLoadingError, nullptr, payloadOf(importer.load));
    }
}

// The job was queued for the module when it had no cells.
void LoadsWithoutCells::runStepOfLoader(LoadedModule& loaded, Step step)
{
    VM& vm = *m_modules.m_instance.vm;
    JSGlobalObject* realm = m_modules.m_instance.globalObject;
    ModuleRecord* record = loaded.record.get();
    if (step == Step::PipeFetch) {
        if (JSPromise* fetched = loaded.entry->ensureFetchPromise(realm); fetched->status() == JSPromise::Status::Pending)
            fetched->fulfill(vm, record);
        return;
    }
    InternalMicrotask job = InternalMicrotask::ModuleLoadStep;
    JSValue settled = loaded.loadPromise.get();
    JSValue context = loaded.context.get();
    if (step == Step::SettleFetch || step == Step::StoreRecord) {
        job = step == Step::SettleFetch ? InternalMicrotask::ModuleRegistryFetchSettled : InternalMicrotask::ModuleRegistryModuleSettled;
        settled = loaded.modulePromise.get();
        context = loaded.entry.get();
    }
    runInternalMicrotask(realm, vm, job, static_cast<uint8_t>(JSPromise::Status::Fulfilled), settled, record, context, JSValue());
}

void runCompiledModuleLoadStep(JSGlobalObject* realm, uint8_t step, JSValue first, JSValue second)
{
    if (Modules* modules = modulesOf(realm))
        modules->loadsWithoutCells().runStep(step, first, second);
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
