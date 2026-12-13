/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTModuleTable.h"
#include "AOTVector.h"
#include "AbstractModuleRecord.h"
#include "ModuleGraphWalk.h"
#include "Strong.h"
#include <wtf/BitVector.h>
#include <wtf/HashMap.h>
#include <wtf/TZoneMalloc.h>
#include <wtf/WeakRandom.h>

namespace JSC {

class JSPromise;
class ModuleGraphLoadingState;
class ModuleLoadingContext;
class ModuleRegistryEntry;

namespace AOT {

class ModuleRecord;
class Modules;

// The module loader goes step by step through a graph that another load is already going through. Here it does so without a record, a registry
// entry and promises for each module: a step is the same job in the same queue, so it runs when the loader's would. A module gets its cells when
// somebody else asks for it, and from then on its jobs run the loader's own steps.
class LoadsWithoutCells {
    WTF_MAKE_NONCOPYABLE(LoadsWithoutCells);
    WTF_MAKE_TZONE_ALLOCATED(LoadsWithoutCells);
public:
    explicit LoadsWithoutCells(Modules&);
    ~LoadsWithoutCells();

    bool isEmpty() const { return m_numbers.isEmpty(); }
    bool contains(ModuleID module) const { return m_numbers.contains(module); }
    bool hasRequests(ModuleID) const;
    bool isNewWithoutRecord(ModuleID) const;
    bool isUnlinkedWithoutRecord(ModuleID) const;
    void forgetLoadsIfDone();
    void clear();

    bool tryLoadRequests(ModuleID, ModuleRecord*, ModuleGraphLoadingState&);
    void runStep(uint8_t step, JSValue, JSValue);
    void didFetch(ModuleID);
    void didLoadRequest(ModuleGraphLoadingState& payload, AbstractModuleRecord*);
    ModuleGraphLoadingState* giveCellsToAll(ModuleGraphLoadingState& payload);
    void giveCells(const Identifier& key);
    void didEndLoad(const ModuleGraphLoadingState&);
    void didMakeRecord(ModuleID, ModuleRecord&);

    enum class Step : uint8_t { PipeFetch, SettleFetch, StoreRecord, LoadRequests, Finish, FinishForLaterImporter };
    static bool isPipeOfFetch(uint8_t step) { return step == static_cast<uint8_t>(Step::PipeFetch); }

private:
    struct Graph {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Graph);

        Strong<ModuleGraphLoadingState> root;
        BitVector visited;
    };

    // What the loader keeps in a ModuleGraphLoadingState.
    struct Load {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(Load);

        void enqueueInnerLoad(ModuleID module) { toVisit.append(module); }
        ModuleID takeInnerLoad() { return toVisit.isEmpty() ? ModuleID() : toVisit.takeLast(); }
        bool drainingInnerLoad() const { return isVisiting; }
        void setDrainingInnerLoad(bool draining) { isVisiting = draining; }
        bool containsVisited(ModuleID module) const { return visited.contains(module); }
        unsigned takePendingModule() { return --pending; }

        ModuleID module;
        uint32_t graph { 0 };
        uint32_t pending { 0 };
        bool isVisiting { false };
        bool isOver { false };
        bool mayQueueEnd { true };
        bool isEnteredByLoader { false };
        Vector<ModuleID, 1> visited;
        Vector<ModuleID, 1> toVisit;
        Strong<ModuleGraphLoadingState> state;
        Strong<ModuleRecord> record;
        Strong<ModuleGraphLoadingState> payload;
    };

    struct Importer {
        uint32_t load;
        ModuleID module;
    };

    // What the loader keeps in a ModuleRegistryEntry.
    struct LoadedModule {
        WTF_DEPRECATED_MAKE_STRUCT_FAST_ALLOCATED(LoadedModule);

        ModuleID module;
        uint32_t number { 0 };
        Importer importer;
        Vector<Importer, 1> laterImporters;
        std::optional<uint32_t> load;
        std::optional<Step> queued;
        bool isFetched { false };
        bool hasRecord { false };
        bool isLoaded { false };
        bool isUnlinked { false };
        bool hasCells { false };
        Strong<ModuleRecord> record;
        Strong<ModuleRegistryEntry> entry;
        Strong<ModuleLoadingContext> context;
        Strong<JSPromise> modulePromise;
        Strong<JSPromise> loadPromise;
    };

    bool isDone() const;
    bool mayLoadWithoutCells() const;
    bool isLoadedWithoutCells(ModuleID);
    bool doesLoaderHaveRecord(ModuleID);
    uint32_t graphOf(ModuleGraphLoadingState&);
    uint32_t addLoad(ModuleID, uint32_t graph);
    LoadedModule* find(ModuleID) const;
    bool isNew(ModuleID);
    ModuleVisit visit(uint32_t load, ModuleID);
    void request(uint32_t load, ModuleID importer, ModuleID target);
    void requestFromLoader(uint32_t load, ModuleID importer, ModuleID target);
    void requestFromLoader(uint32_t load, ModuleRecord& importer, const AbstractModuleRecord::ModuleRequest&);
    void walk(uint32_t load, ModuleID start);
    void continueLoad(uint32_t load, ModuleID target);
    void endLoad(uint32_t load);
    void finish(LoadedModule&);
    void queue(LoadedModule&, Step);
    void queueJob(Step, JSValue, JSValue);
    void giveCells(LoadedModule&);
    void runStepOfLoader(LoadedModule&, Step);
    ModuleRecord* recordOf(ModuleID);
    ModuleGraphLoadingState* payloadOf(uint32_t load);
    void giveCellsAtRandom(LoadedModule&);

    Modules& m_modules;
    Vector<std::unique_ptr<Graph>, 1> m_graphs;
    Vector<std::unique_ptr<Load>> m_loads;
    Vector<std::unique_ptr<LoadedModule>> m_loaded;
    HashMap<ModuleID, uint32_t> m_numbers;
    // A module's requests are those of its first walk, also for a load that comes to it after some of them have run.
    HashMap<ModuleID, Vector<ModuleID>> m_requests;
    uint64_t m_firstModule { 0 };
    uint64_t m_firstLoad { 0 };
    unsigned m_stepsUnderWay { 0 };
    bool m_isAskingLoader { false };
    bool m_isLeftToLoader { false };
    std::optional<WeakRandom> m_random;
};

} // namespace AOT
} // namespace JSC

#endif // ENABLE(AOT)
