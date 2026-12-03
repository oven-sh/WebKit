/*
 * Copyright (C) 2026 Apple Inc. All rights reserved.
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

#pragma once

#include "AbstractModuleRecord.h"
#include "JSCell.h"
#include "JSModuleLoader.h"
#include <wtf/RefPtr.h>

namespace JSC {

class ModuleRegistryEntry;
class ScriptFetcher;

class ModuleLoadingContext final : public JSCell {
public:
    using Base = JSCell;
    static constexpr unsigned StructureFlags = Base::StructureFlags | StructureIsImmortal;

    static constexpr DestructionMode needsDestruction = NeedsDestruction;
    static void destroy(JSCell*);

    template<typename CellType, SubspaceAccess mode>
    static GCClient::IsoSubspace* subspaceFor(VM& vm)
    {
        return vm.moduleLoadingContextSpace<mode>();
    }

    DECLARE_INFO;
    DECLARE_VISIT_CHILDREN;

    inline static Structure* createStructure(VM&, JSGlobalObject*, JSValue);

    enum class Step : uint8_t {
        Main, // modulePromise settled -> loadRequestedModules
        Requested, // loadRequestedModules settled -> finishLoading + setEntryRecord
        Cached, // cached loadPromise settled -> finishLoading or evaluationError
#if USE(BUN_JSC_ADDITIONS)
        // Of a top-level load.
        WaitsForImport, // See ImportOrderWalk.
        FailedToLoad,
        LoadsAgain,
#endif
    };

    static ModuleLoadingContext* create(VM&, JSModuleLoader*, Step, const JSModuleLoader::ModuleReferrer&, const AbstractModuleRecord::ModuleRequest&, JSCell* payload, ModuleRegistryEntry*, RefPtr<ScriptFetcher>);
    static ModuleLoadingContext* create(VM&, JSModuleLoader*, const AbstractModuleRecord::ModuleRequest&, RefPtr<ScriptFetcher>, OptionSet<ModuleLoadFlag>, int64_t referrerAsyncOrder = -1);

    Step step() const { return m_step; }
    void setStep(Step s) { m_step = s; }

    JSModuleLoader::ModuleReferrer referrer() const;
    const AbstractModuleRecord::ModuleRequest& moduleRequest() const { return m_moduleRequest; }
    JSCell* payload() const { return m_payload.get(); }
    ModuleRegistryEntry* entry() const { return m_entry.get(); }
    ScriptFetcher* scriptFetcher() const { return m_scriptFetcher.get(); }
    AbstractModuleRecord* module() const { return m_module.get(); }
    void module(VM& vm, AbstractModuleRecord* mod) { m_module.set(vm, this, mod); }
    JSModuleLoader* loader() const { return m_loader.get(); }

    bool evaluate() const { return m_flags.contains(ModuleLoadFlag::Evaluate); }
    bool dynamic() const { return m_flags.contains(ModuleLoadFlag::Dynamic); }
    bool useImportMap() const { return m_flags.contains(ModuleLoadFlag::UseImportMap); }
    bool deferred() const { return m_flags.contains(ModuleLoadFlag::Deferred); }
#if USE(BUN_JSC_ADDITIONS)
    // Of a top-level load: the one that it is a load of. The key may have been given to another since.
    void setEntry(VM& vm, ModuleRegistryEntry* entry) { m_entry.setMayBeNull(vm, this, entry); }
    void setKeyOfTopLevelLoad(const Identifier& key) { m_moduleRequest.m_specifier = key; }
    OptionSet<ModuleLoadFlag> flags() const { return m_flags; }
    // Of a top-level load: the VM::numberOfSynchronousModuleQueue() that it began in.
    uint32_t queueOfLoad() const { return m_queueOfLoad; }
    void setQueueOfLoad(uint32_t queue) { m_queueOfLoad = queue; }
    // Of a top-level load: VM::ImportOrderState::numberOfReplacedSources as it began.
    uint32_t beganAt() const { return m_beganAt; }
    void setBeganAt(uint32_t beganAt) { m_beganAt = beganAt; }
    bool isTrackedUntilSourceComes() const { return m_isTrackedUntilSourceComes; }
    void setIsTrackedUntilSourceComes() { m_isTrackedUntilSourceComes = true; }
    // JSModuleLoader::loadModuleSync() has returned without it, so it runs nothing any more.
    bool isAbandoned(VM&) const;
    // Of an import(). See JSModuleLoader::asyncContextOfImport().
    JSValue asyncContext() const { return m_asyncContext.get(); }
    void setAsyncContext(VM& vm, JSValue asyncContext) { m_asyncContext.set(vm, this, asyncContext); }
    int64_t referrerAsyncOrder() const { return m_referrerAsyncOrder; }
    // See JSModuleLoader::didEndLoad().
    bool standsForLoadInProgress() const { return m_standsForLoadInProgress; }
    void setStandsForLoadInProgress() { m_standsForLoadInProgress = true; }
    // False if the referrer is a module that asks for its request again. See ImportOrderWalk.
    bool answersRequest() const;
    void setNumberOfRequest(uint32_t number) { m_numberOfRequest = number; }
#endif

private:
    ModuleLoadingContext(VM&, Structure*, JSModuleLoader*, Step, const JSModuleLoader::ModuleReferrer&, AbstractModuleRecord::ModuleRequest&&, JSCell* payload, ModuleRegistryEntry*, RefPtr<ScriptFetcher>);
    ModuleLoadingContext(VM&, Structure*, JSModuleLoader*, AbstractModuleRecord::ModuleRequest&&, RefPtr<ScriptFetcher>, OptionSet<ModuleLoadFlag>, int64_t referrerAsyncOrder);

    Step m_step { Step::Main };
#if USE(BUN_JSC_ADDITIONS)
    bool m_standsForLoadInProgress { false };
    bool m_isTrackedUntilSourceComes { false };
    uint32_t m_queueOfLoad { 0 };
    uint32_t m_beganAt { 0 };
#endif
    AbstractModuleRecord::ModuleRequest m_moduleRequest;
    const RefPtr<ScriptFetcher> m_scriptFetcher;
    WriteBarrier<JSCell> m_payload;
    WriteBarrier<ModuleRegistryEntry> m_entry;
    WriteBarrier<Unknown> m_referrer;
    WriteBarrier<AbstractModuleRecord> m_module;
    WriteBarrier<JSModuleLoader> m_loader;
#if USE(BUN_JSC_ADDITIONS)
    WriteBarrier<Unknown> m_asyncContext;
    int64_t m_referrerAsyncOrder { -1 };
#endif
    OptionSet<ModuleLoadFlag> m_flags;
#if USE(BUN_JSC_ADDITIONS)
    uint32_t m_numberOfRequest { 0 };
#endif
};

} // namespace JSC
