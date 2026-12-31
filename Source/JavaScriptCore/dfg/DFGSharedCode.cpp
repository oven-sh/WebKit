/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "DFGSharedCode.h"

#if ENABLE(DFG_JIT)

#include "AccessCase.h"
#include "BaselineJITCode.h"
#include "CodeBlock.h"
#include "DFGJITCode.h"
#include "FTLForOSREntryJITCode.h"
#include "HasOwnPropertyCache.h"
#include "InlineCallFrameSet.h"
#include "JSCInlines.h"
#include "VMGroup.h"
#include <wtf/TZoneMallocInlines.h>

namespace JSC::DFG {

WTF_MAKE_TZONE_ALLOCATED_IMPL(SharedCode);

// A claim has to run out by itself: its plan can die with its VM or its copy, and only its own thread, which may be waiting, can finalize it.
static constexpr Seconds timeToCompileSharedCode = 2_s;
static constexpr Seconds timeToFinalizeSharedCode = 10_ms;
// Then a VM goes by its own profiles.
static constexpr unsigned maxMisfitsOfSharedCode = 3;

namespace {

// Of one function and tier, or of one loop.
class LockedOffer {
public:
    LockedOffer(CodeBlock& codeBlock, JITCompilationMode mode, BytecodeIndex entry)
        : m_owner(*codeBlock.baselineAlternative()->firstCopy())
        , m_locker(m_owner.m_lock)
        , m_offer(m_owner.offerOfOptimizedCode(m_locker, mode == JITCompilationMode::FTLForOSREntry ? 2 + entry.offset() : isFTL(mode)))
    {
    }

    CodeBlock::OfferOfOptimizedCode* operator->() { return &m_offer; }
    CodeBlock& owner() { return m_owner; }

private:
    CodeBlock& m_owner;
    ConcurrentJSLocker m_locker;
    CodeBlock::OfferOfOptimizedCode& m_offer;
};

} // anonymous namespace

SharedCode::SharedCode(JITCompilationMode mode, BytecodeIndex entry)
    : m_entry(entry)
    , m_mode(mode)
{
}

SharedCode::~SharedCode() = default;

static bool isWorthSharing(CodeBlock& baseline)
{
    // The last four give a copy functions or counters of its own.
    return Options::useSharedOptimizedCode() && baseline.codeType() == FunctionCode && (baseline.firstCopy()->hasCopies() || Options::forceSharedOptimizedCode())
        && !Options::forceUnlinkedDFG() && !Options::alwaysUseShadowChicken() && baseline.unlinkedCodeBlock()->codeGenerationMode().isEmpty() && Options::useLazyFunctionExecutables()
        && !Options::returnEarlyFromInfiniteLoopsForFuzzing() && !baseline.vm().m_perBytecodeProfiler;
}

// Threads that each make the same classes have a structure each for the same objects. Code for those of another would exit,
// and what the compiler learns from exits would make the code of all of them generic.
bool SharedCode::isForOtherClassesThan(CodeBlock& baseline) const
{
    CommonData& common = *m_original->jitCode()->dfgCommon();
    auto isTwin = [&](AccessCase* accessCase) {
        Structure* own = accessCase->structure();
        return own && own->hasRareData() && !common.m_weakStructureReferences.contains(own->id()) && std::ranges::any_of(common.m_weakStructureReferences, [&](StructureID other) {
            return Structure::shouldConvertToPolyProto(own, other.decode());
        });
    };
    auto hasSeenTwin = [&](CodeBlock& copy) {
        BaselineJITData* data = copy.isRunBy(baseline.vm()) ? copy.baselineJITData() : nullptr;
        if (!data)
            return false;
        ConcurrentJSLocker locker(copy.m_lock);
        return std::ranges::any_of(data->propertyInlineCaches(), [&](PropertyInlineCache& cache) {
            return std::ranges::any_of(cache.listedAccessCases(locker), isTwin);
        });
    };
    if (common.inlineCallFrames) {
        for (InlineCallFrame* frame : *common.inlineCallFrames) {
            if (hasSeenTwin(*baselineCodeBlockForInlineCallFrame(frame)))
                return true;
        }
    }
    return hasSeenTwin(baseline);
}

static SharedCode::Advice adviseOnSharing(CodeBlock& baseline, JITCompilationMode mode, BytecodeIndex entry, CodeBlock*& codeToTake, bool shouldClaim)
{
    using enum SharedCode::Advice;
    if (!threadsEnabled()) [[likely]]
        return CompileForOneVM;

    // Threads leave half of the pool to the root, and to the code that all share.
    auto withoutSharing = [&] {
        return baseline.vm().isThreadVM() && ExecutableAllocator::underMemoryPressure() ? Wait : CompileForOneVM;
    };
    if (!isWorthSharing(baseline))
        return withoutSharing();
    if (baseline.numberOfMisfits() >= maxMisfitsOfSharedCode && withoutSharing() != Wait)
        return CompileForOneVM;

    MonotonicTime now = MonotonicTime::now();
    LockedOffer offer { baseline, mode, entry };
    if (offer->isForOneVM)
        return withoutSharing();

    CodeBlock* code = offer->code.get();
    if (code && !code->jitCode()->dfgCommon()->shouldExit()) {
        codeToTake = code;
        return Take;
    }
    if (now < offer->endOfClaim)
        return Wait;
    if (shouldClaim)
        offer->endOfClaim = now + timeToCompileSharedCode;
    return CompileForAll;
}

auto SharedCode::adviceFor(CodeBlock& baseline, JITCompilationMode mode, BytecodeIndex entry) -> Advice
{
    CodeBlock* original = nullptr;
    Advice advice = adviseOnSharing(baseline, mode, entry, original, false);
    if (!original || !original->sharedOptimizedCode()->isForOtherClassesThan(baseline))
        return advice;
    baseline.numberOfMisfits() = maxMisfitsOfSharedCode;
    return adviseOnSharing(baseline, mode, entry, original, false);
}

auto SharedCode::takeOrClaim(CodeBlock& replacement, JITCompilationMode mode, BytecodeIndex entry) -> Advice
{
    CodeBlock* original = nullptr;
    Advice advice = adviseOnSharing(*replacement.alternative(), mode, entry, original, true);
    if (original && !original->jitCode()->dfgCommon()->shared->tryTake(replacement))
        return Advice::Wait;
    return advice;
}

bool SharedCode::tryTake(CodeBlock& instance)
{
    VM& vm = instance.vm();
    ASSERT(vm.heap.isDeferred());
    Ref<JSC::JITCode> code = *m_original->jitCode();
    CommonData& common = *code->dfgCommon();

    // An exit goes on in this VM's copies, also of the functions that it has never called.
    if (common.inlineCallFrames) {
        for (InlineCallFrame* frame : *common.inlineCallFrames)
            frame->baselineCodeBlock->firstCopy()->ensureVersionFor(vm, nullptr)->baselineAlternative()->prepareLazyStateForConcurrentCompilation();
    }

    // From here on a change posts the instance to this VM, which finds that once it is installed.
    {
        EngineLocker locker { EngineLock::Watchpoints };
        if (common.shouldExit())
            return false;
        m_instances.append(&instance);
    }

    // Always, since finalization writes into the code after its scope has ended.
    WTF::crossModifyingCodeFence();
    instance.becomeInstanceOf(*m_original);
    instance.setDFGJITData(JITData::createWithThreads(instance));
#if ENABLE(FTL_JIT)
    if (isFTL(m_mode))
        instance.alternative()->m_hasBeenCompiledWithFTL = true;
    else if (!m_triesToTierUp)
        instance.alternative()->m_didFailFTLCompilation = true;
    else if (adviceFor(*instance.alternative(), JITCompilationMode::FTL, { }) == Advice::Take)
        code->dfg()->optimizeSoon(&instance);
    else
        code->dfg()->optimizeAfterWarmUp(&instance);
#endif
    vm.writeBarrier(&instance);
    dataLogLnIf(Options::verboseOSR() || Options::reportCompileTimes(), "Took ", instance, " from another VM.");
    return true;
}

void SharedCode::addSlot(Kind kind, void* model)
{
    if (m_indicesOfSlots.add(model, m_slots.size()).isNewEntry)
        m_slots.append({ kind, model });
}

std::optional<VMRelativeAddress> SharedCode::addressOf(const void* pointer) const
{
    auto index = m_indicesOfSlots.isValidKey(pointer) ? m_indicesOfSlots.getOptional(pointer) : std::nullopt;
    if (!index)
        return std::nullopt;
    int32_t slot = JITData::offsetOfTrailingData() + *index * sizeof(void*);
    if (isFTL(m_mode))
        return VMRelativeAddress { GPRInfo::callFrameRegister, { CCallHelpers::addressFor(CallFrameSlot::codeBlock).offset, CodeBlock::offsetOfJITData(), slot } };
    return VMRelativeAddress { GPRInfo::jitDataRegister, { slot } };
}

void SharedCode::setOriginal(CodeBlock& original, CommonData& common)
{
    m_original = &original;
    m_instances.append(&original);
    m_modelsOfCalls = std::exchange(common.m_callLinkInfos, { });
    m_modelsOfDirectCalls = std::exchange(common.m_directCallLinkInfos, { });
    m_indicesOfSlots.clear();
    m_slots.shrinkToFit();
    m_isForOneVM |= !common.m_concatKeyAtomStringCaches.isEmpty();
}

void SharedCode::instantiate(CodeBlock& instance, JITData& data)
{
    VM& vm = instance.vm();
    vm.growScratchBufferOfSharedCode(m_sizeOfScratchBuffer);
    if (usesHasOwnPropertyCache)
        vm.ensureHasOwnPropertyCache();

    auto& own = data.createInstanceData();
    data.callLinkInfos() = FixedVector<OptimizingCallLinkInfo>(std::ranges::count(m_slots, Kind::Call, &Slot::kind));
#if ENABLE(FTL_JIT)
    if (!isFTL(m_mode))
        own.entryState.tierUpEntryTriggers = instance.jitCode()->dfg()->m_entryState.tierUpEntryTriggers;
#endif

    unsigned numberOfCalls = 0;
    for (unsigned i = 0; i < m_slots.size(); ++i) {
        void*& pointer = data.trailingSpan()[i];
        switch (m_slots[i].kind) {
        case Kind::Call: {
            auto& model = *static_cast<OptimizingCallLinkInfo*>(m_slots[i].model);
            auto& call = data.callLinkInfos()[numberOfCalls++];
            UnlinkedCallLinkInfo unlinked;
            unlinked.codeOrigin = model.codeOrigin();
            unlinked.callType = model.callType();
            call.initializeFromDFGUnlinkedCallLinkInfo(vm, unlinked, &instance);
            pointer = &call;
            break;
        }
        case Kind::DirectCall: {
            auto& model = *static_cast<DirectCallLinkInfo*>(m_slots[i].model);
            RELEASE_ASSERT(model.isDataIC());
            auto* call = own.directCallLinkInfos.add(model.codeOrigin(), CallLinkInfo::UseDataIC::Yes, &instance, model.executable());
            call->setCallType(model.callType());
            call->setMaxArgumentCountIncludingThis(model.maxArgumentCountIncludingThis());
            pointer = call;
            break;
        }
        case Kind::Trigger:
#if ENABLE(FTL_JIT)
            for (auto& [index, trigger] : instance.jitCode()->dfg()->m_entryState.tierUpEntryTriggers) {
                if (&trigger == m_slots[i].model)
                    pointer = &own.entryState.tierUpEntryTriggers.find(index)->value;
            }
#endif
            break;
        }
    }
}

void SharedCode::didCompile(CodeBlock& original)
{
    MonotonicTime now = MonotonicTime::now();
    LockedOffer { original, m_mode, m_entry }->endOfClaim = now + timeToFinalizeSharedCode;
}

// A collection cancels an FTL plan whose DFG code has died, while the function may still be hot. Only a live copy leads to the offer.
// The caller has the lock of the worklist. That of the offer is free, since no thread is stopped while it holds one.
void SharedCode::willCancel(CodeBlock& original)
{
    if (auto& heap = original.vmThatRunsIt().heap; heap.worldIsStopped() && heap.isMarked(original.alternative()))
        LockedOffer { original, m_mode, m_entry }->endOfClaim = { };
}

void SharedCode::didFinalize(CodeBlock& original, CompilationResult result)
{
    m_triesToTierUp = !original.alternative()->m_didFailFTLCompilation;
    LockedOffer offer { original, m_mode, m_entry };
    offer->endOfClaim = { };
    if (result == CompilationResult::CompilationFailed && ExecutableAllocator::underMemoryPressure()) {
        // A VM that fails does not try again, so the others wait for room.
        offer->endOfClaim = MonotonicTime::now() + timeToCompileSharedCode;
    } else if (m_isForOneVM || result == CompilationResult::CompilationFailed) {
        // Or the VMs would wait for each other in vain.
        offer->isForOneVM = true;
    } else if (result == CompilationResult::CompilationSuccessful)
        offer->code.set(original.vm(), &offer.owner(), &original);
}

bool SharedCode::withdraw()
{
    LockedOffer offer { *m_original, m_mode, m_entry };
    if (offer->code.get() != m_original)
        return false;
    offer->code.clear();
    return true;
}

// Whether it has met a type, structure or path that is new to the code, and not just its own closure or key in place of another Thread's.
static bool needsMoreProfiling(CodeBlock& instance)
{
    auto isNew = [](ExitKind kind) { return exitKindMayJettison(kind) && kind != BadConstantValue && kind != BadIdent; };
#if ENABLE(FTL_JIT)
    if (instance.jitType() == JITType::FTLJIT) {
        auto* code = instance.jitCode()->ftl();
        return std::ranges::any_of(code->osrExitStubsOf(&instance), [&](auto& stub) {
            // That may be from exitIfOnlyOtherVMsCall().
            ExitKind kind = code->osrExit(stub.exitIndex).m_kind;
            return isNew(kind) && kind != InadequateCoverage;
        });
    }
#endif
    return std::ranges::any_of(instance.dfgJITData()->exitStubs(), [&](auto& stub) { return isNew(instance.jitCode()->dfg()->m_osrExits.at(stub.exitIndex).m_kind); });
}

void SharedCode::willJettison(CodeBlock& instance, Profiler::JettisonReason reason, ReoptimizationMode& mode)
{
    // Other VMs may still use the code. Its offer ends when the original dies.
    if (reason == Profiler::JettisonDueToOldAge)
        return;
    bool isFirstToLeave = withdraw();

    // The code is still right, and may suit the other VMs.
    if (reason == Profiler::JettisonDueToOSRExit || reason == Profiler::JettisonDueToBaselineLoopReoptimizationTrigger
        || reason == Profiler::JettisonDueToBaselineLoopReoptimizationTriggerOnOSREntryFail) {
        if (instance.dfgJITData()->isInvalidated() || instance.jitCode()->dfgCommon()->shouldExit())
            return;
#if ENABLE(FTL_JIT)
        // From now on this tells how long its frames go on.
        if (!isFTL(m_mode))
            instance.jitCode()->dfg()->optimizeAfterWarmUp(&instance);
#endif
        if (CodeBlock* baseline = instance.baselineAlternative(); &instance != m_original && baseline->numberOfMisfits() < maxMisfitsOfSharedCode) {
            ++baseline->numberOfMisfits();
            if (!ExecutableAllocator::underMemoryPressure() && !needsMoreProfiling(instance) && std::exchange(mode, DontCountReoptimization) == CountReoptimization)
                baseline->noteUncountedReoptimization();
        }
        // The function's other code would exit for the same reason.
        if (isFirstToLeave)
            instance.baselineAlternative()->firstCopy()->withdrawOffersOfOptimizedCode();
        return;
    }
    invalidate(instance, reason, mode);
}

void SharedCode::invalidate(CodeBlock& instance, Profiler::JettisonReason reason, ReoptimizationMode mode)
{
    EngineLocker locker { EngineLock::Watchpoints };
    CodeInvalidation::invalidate(instance, reason, mode, StringFireDetail("An instance is jettisoned"));
    // Later changes will fence nobody.
    CodeInvalidation::publishFlags();
    instance.jitCode()->dfgCommon()->clearWatchpoints();
}

void SharedCode::willDestroy(CodeBlock& instance)
{
    EngineLocker locker { EngineLock::Watchpoints };
    m_instances.removeFirst(&instance);
    // A change may have posted it after it had died.
    instance.vmThatRunsIt().groupMember()->codeToJettison.forget(&instance);
}

} // namespace JSC::DFG

#endif // ENABLE(DFG_JIT)
