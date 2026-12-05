/*
 * Copyright (C) 2017-2025 Apple Inc. All rights reserved.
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

#include <wtf/Platform.h>

#if ENABLE(WEBASSEMBLY)

#include <wtf/Compiler.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

#include "WasmCalleeGroup.h"
#include "WasmInstanceAnchor.h"
#include "WasmJS.h"
#include "WasmMemory.h"
#include "WasmOps.h"
#include <wtf/Lock.h>
#include <wtf/SharedTask.h>
#include <wtf/ThreadSafeWeakPtr.h>

namespace JSC {

class VM;
class JSWebAssemblyInstance;
class WebAssemblyCompileOptions;

namespace Wasm {

class IPIntCallee;
class IPIntPlan;
class MergedProfile;
struct ModuleInformation;
enum class BindingFailure;

class Module : public ThreadSafeRefCountedAndCanMakeThreadSafeWeakPtr<Module> {
public:
    using ValidationResult = std::expected<Ref<Module>, String>;
    typedef void CallbackType(ValidationResult&&);
    using AsyncValidationCallback = RefPtr<SharedTask<CallbackType>>;

    // The same bytes give the same Module while one is alive, in any VM of the process: the code that the tiers above
    // IPInt compiled for it is the larger part of what a module costs (Options::useWasmModuleSharing()). Bytes that
    // the process sees for the first time are compiled as if there was no cache, and nothing of them is kept. From
    // the second time on the Module can tell whether some bytes are its own, and whoever has the same bytes later
    // gets that Module.
    //   Shared: the default.
    //   FindOnly: for a caller that throws the Module away.
    //   Unshared: for a caller that changes the Module afterwards (applyCompileOptions).
    enum class Sharing : uint8_t { Shared, FindOnly, Unshared };

    static ValidationResult validateSync(VM&, Vector<uint8_t>&& source, Sharing = Sharing::Shared);
    static ValidationResult validateSync(VM&, std::span<const uint8_t> source, Sharing = Sharing::Shared);
    static void validateAsync(VM&, Vector<uint8_t>&& source, Module::AsyncValidationCallback&&, Sharing = Sharing::Shared);
    // A module with a source URL is never shared.
    static void validateAsync(VM&, Vector<uint8_t>&& source, Name&& sourceURL, Module::AsyncValidationCallback&&, Sharing = Sharing::Shared);

    // The bytes of a module that arrives in pieces. What decides whether they are worth keeping is known when the code
    // section starts; until then they are kept.
    class StreamedSource {
    public:
        explicit StreamedSource(Sharing);
        // Returns the bytes to parse: the copy, if one is kept, so that what is compiled is what is compared later.
        std::span<const uint8_t> addBytes(std::span<const uint8_t> bytes LIFETIME_BOUND) LIFETIME_BOUND
        {
            return m_keeps == Keeps::Nothing ? bytes : keepBytes(bytes);
        }
        // The stream does not end in a Module.
        void stop()
        {
            m_bytes = { };
            m_keeps = Keeps::Nothing;
        }

    private:
        friend class Module;
        enum class Keeps : uint8_t { Nothing, UntilCodeSection, Everything };
        JS_EXPORT_PRIVATE std::span<const uint8_t> keepBytes(std::span<const uint8_t>);

        Vector<uint8_t> m_bytes;
        uint64_t m_key { 0 };
        Keeps m_keeps;
    };
    // The plan is the one that compiled what the source returned.
    static ValidationResult createFromStreaming(IPIntPlan&, StreamedSource&&);

    // A Module that no other caller gets. validateSync(), validateAsync() and createFromStreaming() are what a
    // caller with bytes wants.
    static Ref<Module> createUnshared(IPIntPlan& plan, Name&& sourceURL = { })
    {
        return adoptRef(*new Module(plan, WTF::move(sourceURL)));
    }

    // For a process that drops its modules and then loads the same bytes again, as a test runner that gives each
    // file a realm of its own does. Without this a Module is shared only while something else keeps it alive. With
    // it, the Modules that were handed out last stay alive, up to this many bytes of source in total, and a Module
    // is shared from the first time its bytes are compiled. 0, the default, turns it off again.
    JS_EXPORT_PRIVATE static void keepRecentlySharedModules(size_t maxSourceBytes);

    // If another caller with the same bytes can get this Module: the size of the bytes it was compiled from, and how
    // many of them it keeps to compare with. If not, zeros.
    struct SharedSource {
        size_t size { 0 };
        size_t sizeKept { 0 };
    };
    SharedSource sharedSource() const { return m_cacheKey ? SharedSource { m_sourceSize, m_sourceOutsideFunctions.size() } : SharedSource { }; }

    // For tests.
    struct SharingStatistics {
        bool isEnabled { false };
        size_t sharedModules { 0 };
        size_t recentModules { 0 };
        size_t recentSourceBytes { 0 };
        size_t bytesKeptForComparing { 0 };
    };
    JS_EXPORT_PRIVATE static SharingStatistics sharingStatistics();

    const Wasm::RTT& rttFromFunctionIndexSpace(FunctionSpaceIndex functionIndexSpace) const;
    const Wasm::ModuleInformation& moduleInformation() const { return m_moduleInformation.get(); }

    void applyCompileOptions(const WebAssemblyCompileOptions&);

    Ref<CalleeGroup> compileSync(VM&, MemoryMode);
    void compileAsync(VM&, MemoryMode, CalleeGroup::AsyncCompilationCallback&&);

    JS_EXPORT_PRIVATE ~Module();

    CalleeGroup* calleeGroupFor(MemoryMode mode) { return m_calleeGroups[static_cast<uint8_t>(mode)].get(); }

    void copyInitialCalleeGroupToAllMemoryModes(MemoryMode);
    void createInterpreterMetadataIfNeeded(const CalleeGroup&);

    CodePtr<WasmEntryPtrTag> importFunctionStub(FunctionSpaceIndex importFunctionNum) { return m_wasmToJSExitStubs[importFunctionNum].code(); }

    IPIntCallees& ipintCallees() const { return m_ipintCallees.get(); }

    Ref<Wasm::InstanceAnchor> registerAnchor(JSWebAssemblyInstance*);

    std::unique_ptr<MergedProfile> createMergedProfile(const IPIntCallee&);

    // For tests: the compiles of each kind that a function has asked for and does not have yet.
    struct TierUpsInFlight {
        unsigned bbq { 0 };
        unsigned omg { 0 };
        unsigned osrEntry { 0 };
    };
    JS_EXPORT_PRIVATE TierUpsInFlight tierUpsInFlight();

private:
    class Cache;
    // The key under which the Module of a compile goes into the cache. 0: it does not.
    using CacheTicket = uint64_t;

    static ValidationResult makeValidationResult(IPIntPlan&, Name&& sourceURL = { }, CacheTicket = 0);
    [[nodiscard]] bool rememberSource(std::span<const uint8_t>);
    bool hasSource(std::span<const uint8_t>) const;
    bool hasSameSourceAs(const Module&) const;

    Ref<CalleeGroup> getOrCreateCalleeGroup(VM&, MemoryMode);

    Module(IPIntPlan&, Name&& sourceURL);
    const Ref<ModuleInformation> m_moduleInformation;
    RefPtr<CalleeGroup> m_calleeGroups[numberOfMemoryModes];
    const Ref<IPIntCallees> m_ipintCallees;
    FixedVector<MacroAssemblerCodeRef<WasmEntryPtrTag>> m_wasmToJSExitStubs;
    ThreadSafeWeakHashSet<InstanceAnchor> m_anchors;
    Lock m_lock;
    // What rememberSource() keeps of the bytes this Module was compiled from: their size, and the ones that are not a
    // function body. ModuleInformation has the bodies. Set before the Module is put in the cache, and not changed
    // while it is there.
    Vector<uint8_t> m_sourceOutsideFunctions;
    size_t m_sourceSize { 0 };
    uint64_t m_cacheKey { 0 };
};

} } // namespace JSC::Wasm

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#endif // ENABLE(WEBASSEMBLY)
