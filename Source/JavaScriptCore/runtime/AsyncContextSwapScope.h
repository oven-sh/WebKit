/*
 * Copyright (C) 2026 Codeblog Corp. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDER ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL THE COPYRIGHT HOLDER OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#pragma once

#if USE(BUN_JSC_ADDITIONS)

#include "InternalFieldTuple.h"
#include "JSCast.h"
#include "JSGlobalObject.h"
#include "VM.h"
#include <wtf/ForbidHeapAllocation.h>
#include <wtf/Noncopyable.h>

namespace JSC {

#if ENABLE(AOT)
namespace AOT {
class SuspendModuleLoaderAsyncContextScope;
}
#endif

// RAII helper for Bun's AsyncLocalStorage. A job (microtask, timer, ...)
// captures the value of JSGlobalObject::m_asyncContextData field 0 when it is
// scheduled; constructing this scope with that captured value installs it for
// the lifetime of the scope and restores the previous value on destruction.
//
// A job that captured "no context" (undefined, or an empty JSValue for callers
// that never capture) runs with no context: whatever an earlier job left in the
// slot via AsyncLocalStorage.enterWith() is not inherited, and whatever the job
// itself leaves there does not outlive it. Until the VM has enabled tracking
// (VM::isAsyncContextTrackingEnabled) nothing can have been captured, so every
// entry point here reduces to that flag test.
class AsyncContextSwapScope {
    WTF_MAKE_NONCOPYABLE(AsyncContextSwapScope);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    ALWAYS_INLINE AsyncContextSwapScope(VM& vm, JSGlobalObject* globalObject, JSValue asyncContext)
        : m_vm(vm)
    {
        if (!vm.isAsyncContextTrackingEnabled())
            return;
        enter(globalObject, asyncContext);
    }

    // For internal microtasks: the captured context is in the dedicated argument
    // when the fast paths filled it, otherwise in an InternalFieldTuple
    // [context, asyncContext] that contextArg is unwrapped from (see wrap()).
    ALWAYS_INLINE AsyncContextSwapScope(VM& vm, JSGlobalObject* globalObject, JSValue asyncContextArg, JSValue& contextArg)
        : m_vm(vm)
    {
        if (!vm.isAsyncContextTrackingEnabled()) {
            ASSERT(!isContextTuple(contextArg));
            return;
        }
        JSValue asyncContext = asyncContextArg;
        if (asyncContext.isEmpty() || asyncContext.isUndefined()) {
            if (isContextTuple(contextArg)) [[unlikely]]
                asyncContext = unwrapContextTuple(contextArg);
        }
        enter(globalObject, asyncContext);
    }

    ALWAYS_INLINE ~AsyncContextSwapScope()
    {
        restoreEarly();
    }

    // Restore the previous async context before the scope's natural end. Later
    // destruction becomes a no-op. Use this when the tail of a case must run
    // with the caller's context restored (e.g. resolving a promise whose
    // resolution may itself capture the current async context).
    ALWAYS_INLINE void restoreEarly()
    {
        if (m_asyncContextData) {
            m_asyncContextData->putInternalField(m_vm, 0, m_restoreAsyncContext);
            m_asyncContextData = nullptr;
        }
    }

    static ALWAYS_INLINE bool isContextTuple(JSValue contextArg)
    {
        // JSType test first: rejects the usual non-tuple cells (generators,
        // iterators, module records) without the ClassInfo walk.
        return !contextArg.isEmpty() && contextArg.isCell() && contextArg.asCell()->type() == InternalFieldTupleType && contextArg.asCell()->inherits<InternalFieldTuple>();
    }

    // If contextArg is an InternalFieldTuple [userContext, asyncContext],
    // overwrite contextArg with field 0 and return field 1. Otherwise leave
    // contextArg untouched and return jsUndefined(). Empty contextArg is
    // tolerated.
    static ALWAYS_INLINE JSValue unwrapContextTuple(JSValue& contextArg)
    {
        if (!isContextTuple(contextArg))
            return jsUndefined();
        auto* tuple = uncheckedDowncast<InternalFieldTuple>(contextArg.asCell());
        contextArg = tuple->getInternalField(0);
        return tuple->getInternalField(1);
    }

    // The async context to capture for a job being scheduled now: field 0 of
    // m_asyncContextData, or jsUndefined() when there is none.
    static ALWAYS_INLINE JSValue current(VM& vm, JSGlobalObject* globalObject)
    {
        if (!vm.isAsyncContextTrackingEnabled())
            return jsUndefined();
        ASSERT(globalObject->m_asyncContextData);
        return globalObject->m_asyncContextData->getInternalField(0);
    }

    // Pair userContext with asyncContext in an InternalFieldTuple
    // [userContext, asyncContext] for the paths that only have one slot to
    // carry both. When asyncContext is none, returns userContext unchanged.
    static ALWAYS_INLINE JSValue wrap(VM& vm, JSGlobalObject* globalObject, JSValue userContext, JSValue asyncContext)
    {
        if (asyncContext.isEmpty() || asyncContext.isUndefined())
            return userContext;
        ASSERT(vm.isAsyncContextTrackingEnabled());
        return InternalFieldTuple::create(vm, globalObject->internalFieldTupleStructure(), userContext, asyncContext);
    }

    static ALWAYS_INLINE JSValue wrapWithCurrent(VM& vm, JSGlobalObject* globalObject, JSValue userContext)
    {
        return wrap(vm, globalObject, userContext, current(vm, globalObject));
    }

    // Whether this scope saved the previous context and will restore it on destruction.
    bool didEnter() const { return m_asyncContextData; }

    // For callers that decide later whether to call enter().
    enum DoNotEnterTag { DoNotEnter };
    ALWAYS_INLINE AsyncContextSwapScope(VM& vm, DoNotEnterTag)
        : m_vm(vm)
    {
    }

    // The previous value is put back on exit even when nothing had to be
    // installed, so whatever the job itself leaves in the slot (enterWith())
    // ends with the job.
    ALWAYS_INLINE void enter(JSGlobalObject* globalObject, JSValue asyncContext)
    {
        ASSERT(m_vm.isAsyncContextTrackingEnabled());
        ASSERT(globalObject->m_asyncContextData);
        if (asyncContext.isEmpty())
            asyncContext = jsUndefined();
        m_asyncContextData = globalObject->m_asyncContextData.get();
        m_restoreAsyncContext = m_asyncContextData->getInternalField(0);
        if (m_restoreAsyncContext != asyncContext)
            m_asyncContextData->putInternalField(m_vm, 0, asyncContext);
    }

#if ENABLE(AOT)
protected:
    VM& vm() const { return m_vm; }
#endif

private:
#if ENABLE(AOT)
    // It temporarily reinstates the context that a scope saved, for unrelated jobs that run inside that scope.
    friend class AOT::SuspendModuleLoaderAsyncContextScope;
#endif

    VM& m_vm;
    InternalFieldTuple* m_asyncContextData { nullptr };
    JSValue m_restoreAsyncContext;
};

// Enters the async context of a module load around something the loader calls: a host hook, or a CommonJS file that the
// AOT runtime evaluates ahead of the loader. Loader jobs themselves use ModuleLoaderJobAsyncContextScope.
//
// A load captures the async context that was current at the import() call. It is stored in the load's cells
// (ModuleLoadingContext, ModuleLoaderPayload, ModuleGraphLoadingState, and ModuleRegistryEntry until the record is
// created), and every request of the load reads it from there: JSModuleLoader::moduleLoadAsyncContext().
//
// Below, "the slot" is field 0 of JSGlobalObject::m_asyncContextData, and a "store" is any value in it other than
// undefined: an AsyncLocalStorage frame, or another frame that the host keeps there. If a load captured a store, its jobs
// are continuations of the import(): they run under that store, and their changes to the slot are undone when they end.
//
// If a load captured no store, this scope does nothing. Its jobs run under whatever the slot holds at the time, and their
// changes persist until the host resets the slot. That is how a store entered by one module reaches the modules evaluated
// after it in the same turn. Two kinds of load capture no store:
// - A load that starts outside any store: such an import(), or a load that the host starts with no script on the stack
//   (the entry point, a preload, a test file, a Worker's entry point). The loader does not check who starts a load, so the
//   host decides what the slot holds while no script runs. Bun resets it before starting such a load.
// - A synchronous load (JSModuleLoader::loadModuleSync()). Its modules run in the context of the caller of require(), and
//   a store that they enter stays current for that caller, as with a CommonJS module.
//
// While a synchronous load drains its queue, no loader job enters the context of its load (except RestartedImport, see
// ModuleEvaluationAsyncContextScope). The drain also runs jobs of other loads that become ready: those of a pending
// import(), or of an import() that a module calls during the drain. They run inside require(), so they see its caller's
// context too. The job that resumes a module after its own await is not a loader job: like any await, it restores the
// context that was current at the await.
//
// Entering is out of line, so for a load with no store each loader job (JSMicrotask.cpp) only pays for one check.
class ModuleLoaderAsyncContextScope : public AsyncContextSwapScope {
public:
    ALWAYS_INLINE ModuleLoaderAsyncContextScope(VM& vm, JSGlobalObject* globalObject, JSValue asyncContext)
        : AsyncContextSwapScope(vm, DoNotEnter)
    {
        if (asyncContext.isEmpty() || asyncContext.isUndefined()) [[likely]]
            return;
        enterOutsideSynchronousDrain(vm, globalObject, asyncContext);
    }

    static ALWAYS_INLINE bool wouldEnter(VM& vm, JSValue asyncContext)
    {
        if (asyncContext.isEmpty() || asyncContext.isUndefined()) [[likely]]
            return false;
        return !vm.synchronousModuleQueue();
    }

protected:
    ALWAYS_INLINE ModuleLoaderAsyncContextScope(VM& vm, DoNotEnterTag)
        : AsyncContextSwapScope(vm, DoNotEnter)
    {
    }

private:
    NEVER_INLINE void enterOutsideSynchronousDrain(VM&, JSGlobalObject*, JSValue asyncContext);
};

// The scope of a module loader job: a job function in JSMicrotask.cpp, or an import() that the AOT runtime restarts once
// the source of its module has arrived (ModuleEvaluationAsyncContextScope::RestartedImport). The context that it saves on
// entry is either what the microtask queue has in the slot between jobs, or what an enclosing job entered.
//
// With ENABLE(AOT), the scopes that entered a context form a stack: VM::m_moduleLoaderJobAsyncContextScope is the
// innermost, and outerJob() links each to the enclosing one. The stack is needed because the AOT runtime runs queued jobs
// from inside a loader job. After evaluating a CommonJS file ahead of the loader, it runs the jobs that were queued before
// that file's step (AOT::Modules::transferGraphToLoader()). Those jobs may belong to other loads and are unrelated to the
// enclosing job. Normally they would run with no job below them. A job of a load with no store enters nothing, so inside
// the enclosing job it would see the context of another import().
//
// AOT::SuspendModuleLoaderAsyncContextScope prevents that. It puts the context saved by the outermost suspended job back
// in the slot, and whatever the nested jobs leave there becomes the context that this job restores when it ends, as if
// they had run before it. AOT::Modules::recordEnclosingJobs() determines which enclosing jobs to suspend when a load starts
// evaluating files ahead of the loader: if the load has a store, its job evaluates the files, so the steps that precede
// the files are not part of that job. A job can be suspended twice in sequence, but never recursively. The second
// suspension sees what the first left.
//
// A file evaluated ahead of the loader can wait on the event loop, and an import() can be restarted during that wait. The
// restarted import() is a job that began after the file did, so the work that it hands to the loader on behalf of the file
// is not part of it: resuming the file's load, and running the steps that precede the file, including those of a
// synchronous load (AOT::Modules::transferSynchronousLoad()). This describes a single transfer. A transfer nested in
// another transfer of the same load takes the jobs as it finds them.
//
// A plain ModuleLoaderAsyncContextScope is not a job and is never on the stack. It can enter the context of its load on
// top of another value: when its job entered nothing, or inside the nested jobs above. Suspension ignores it, because it
// reinstates the context that a job saved and not the current value of the slot.
//
// m_outerJob is deliberately left uninitialized, so that a scope that enters nothing does not write it. It is written on
// entry and only read from scopes that entered. (-ftrivial-auto-var-init=zero zeroes it along with the rest of the scope.)
class ModuleLoaderJobAsyncContextScope : public ModuleLoaderAsyncContextScope {
public:
    ALWAYS_INLINE ModuleLoaderJobAsyncContextScope(VM& vm, JSGlobalObject* globalObject, JSValue asyncContext)
        : ModuleLoaderAsyncContextScope(vm, globalObject, asyncContext)
    {
#if ENABLE(AOT)
        if (didEnter()) [[unlikely]]
            didEnterAsJob();
#endif
    }

#if ENABLE(AOT)
    ALWAYS_INLINE ~ModuleLoaderJobAsyncContextScope()
    {
        if (didEnter()) [[unlikely]] {
            ASSERT(vm().m_moduleLoaderJobAsyncContextScope == this);
            vm().m_moduleLoaderJobAsyncContextScope = m_outerJob;
        }
    }

    // Restoring early would leave this scope on the VM's stack of jobs.
    void restoreEarly() = delete;

    // The nearest enclosing job that entered a context.
    ModuleLoaderJobAsyncContextScope* outerJob() const
    {
        ASSERT(didEnter());
        return m_outerJob;
    }
#endif

protected:
    ALWAYS_INLINE ModuleLoaderJobAsyncContextScope(VM& vm, DoNotEnterTag)
        : ModuleLoaderAsyncContextScope(vm, DoNotEnter)
    {
    }

#if ENABLE(AOT)
    // Pushes this scope on the stack of jobs. A subclass that calls enter() itself (RestartedImport) must call this too.
    ALWAYS_INLINE void didEnterAsJob()
    {
        ASSERT(didEnter());
        m_outerJob = std::exchange(vm().m_moduleLoaderJobAsyncContextScope, this);
    }

private:
    ModuleLoaderJobAsyncContextScope* m_outerJob;
#endif
};

// The scope of a loader job that evaluates modules. A module with a top-level await schedules a follow-up job that
// evaluates its async parent modules (CyclicModuleRecord::executeAsync()). The follow-up job is a continuation of the job
// that started the evaluation, and JSModuleLoader::asyncContextForAsyncParentModules() chooses its context:
// - If the job entered the context of its load, it owns the slot. The follow-up job gets the context that is current when
//   the awaiting module starts, like any continuation.
// - If the job did not enter it (while a synchronous load drains), the follow-up job gets the context of the load.
// - If the load has no store, the follow-up job gets none. A job that entered nothing must not propagate the slot, which
//   may hold the context of whoever is running the job.
//
// CalledByScript is for a host function that evaluates a module on behalf of its caller: SourceTextModule#evaluate() in
// node:vm. The call starts the evaluation, much as import() starts a load, and the slot belongs to the caller. The
// follow-up job gets the context that is current when the awaiting module starts, regardless of any loader job on the
// stack. This scope neither enters nor restores a context, so the module's changes to the slot stay visible to the caller,
// as after any call. If no store is current at the call, the follow-up job gets none and runs under whatever the slot
// holds at the time, as in a load with no store.
//
// RestartedImport is for an import() that the AOT runtime restarts once the source of its module has arrived
// (AOT::Modules::startImportWhoseTextHasCome(), AOT::Modules::makeCallAgain()). The AOT runtime reads the context for the
// load and for the continuations of the call from the slot, so this scope always enters the context of the original call:
// - If the call had no context, it enters undefined, hiding whatever is current when the source arrives: a store that the
//   caller entered after the call, or the store of a file that is waiting on the event loop. One kind of restart has no
//   source to wait for and happens in a loader job in the caller's own turn: an import() of an already evaluated module
//   after a mock was registered again. An ordinary job of the load would see there what a module left in the slot earlier
//   in that turn; this scope hides it.
// - Unlike other loader jobs, it also enters while a synchronous load drains, only so that the slot holds the right value.
//   Code that the call runs immediately there (a mock factory) therefore sees the context of the call, where an ordinary
//   job of the load would run it in the context of the caller of require().
class ModuleEvaluationAsyncContextScope final : public ModuleLoaderJobAsyncContextScope {
public:
    enum CalledByScriptTag { CalledByScript };

    NEVER_INLINE ModuleEvaluationAsyncContextScope(VM&, JSGlobalObject*, JSValue asyncContext);
    JS_EXPORT_PRIVATE ModuleEvaluationAsyncContextScope(VM&, CalledByScriptTag);
#if ENABLE(AOT)
    enum RestartedImportTag { RestartedImport };
    ModuleEvaluationAsyncContextScope(VM&, JSGlobalObject*, JSValue asyncContext, RestartedImportTag);
#endif
    JS_EXPORT_PRIVATE NEVER_INLINE ~ModuleEvaluationAsyncContextScope();

    // Whether this evaluation owns the slot, so that async parent modules inherit the current context.
    bool propagatesCurrentAsyncContext() const { return m_calledByScript || didEnter(); }
    JSValue moduleLoadAsyncContext() const { return m_moduleLoadAsyncContext; }

private:
    VM& m_vm;
    JSValue m_moduleLoadAsyncContext;
    ModuleEvaluationAsyncContextScope* m_outer;
    bool m_calledByScript { false };
};

} // namespace JSC

#endif // USE(BUN_JSC_ADDITIONS)
