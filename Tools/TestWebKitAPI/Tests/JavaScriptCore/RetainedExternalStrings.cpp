/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#include <JavaScriptCore/Heap.h>
#include <JavaScriptCore/IdentifierInlines.h>
#include <JavaScriptCore/InitializeThreading.h>
#include <JavaScriptCore/JSCJSValueInlines.h>
#include <JavaScriptCore/JSGlobalObject.h>
#include <JavaScriptCore/JSGlobalObjectInlines.h>
#include <JavaScriptCore/JSLock.h>
#include <JavaScriptCore/JSString.h>
#include <JavaScriptCore/VM.h>
#include <atomic>
#include <wtf/MainThread.h>
#include <wtf/Threading.h>
#include <wtf/text/AtomString.h>
#include <wtf/text/ExternalStringImpl.h>
#include <wtf/text/WTFString.h>

namespace TestWebKitAPI {

using JSC::HeapType;
using JSC::JSGlobalObject;
using JSC::JSLockHolder;
using JSC::JSString;
using JSC::VM;
using JSC::jsNull;
using JSC::jsString;

struct ExternalStringReleases {
    std::atomic<unsigned> total { 0 };
    std::atomic<unsigned> onMarkingHelpers { 0 };
};

static void didReleaseExternalString(void* context, void*, unsigned)
{
    auto& releases = *static_cast<ExternalStringReleases*>(context);
    ++releases.total;
    if (Thread::currentSingleton().gcThreadType() == GCThreadType::Helper)
        ++releases.onMarkingHelpers;
}

// Atomizes a new JSString of the string. True if the JSString has the atom now: then JSString::swapToAtomString() left the
// string with the heap.
static bool retainInHeap(VM& vm, JSGlobalObject* globalObject, const AtomString& atom, RefPtr<StringImpl>&& impl)
{
    JSString* string = jsString(vm, WTF::move(impl));
    string->toIdentifier(globalObject);
    return string->getValueImpl() == atom.impl();
}

// Heap::destroyRetainedStringsInParallel() shares the strings that the heap retained among the marking helpers. The free
// function of an external string is the embedder's and is not written for several threads at once, so no helper may run it.
TEST(JavaScriptCore_RetainedExternalStrings, NotReleasedOnMarkingHelpers)
{
    WTF::initializeMainThread();
    JSC::initialize();

    // Many times the 256 strings that a marker takes at once, so that the helpers get some before the conductor has them all.
    static constexpr unsigned count = 64 * 256;
    // Longer than a pointer, or StringImpl::createSubstringSharingImpl() would copy the characters of the substring.
    auto characters = "the characters of an external string"_span8;

    ExternalStringReleases externalStrings;
    ExternalStringReleases basesOfSubstrings;

    RefPtr<VM> vm = VM::create(HeapType::Large);
    {
        JSLockHolder locker(*vm);
        auto* globalObject = JSGlobalObject::create(*vm, JSGlobalObject::createStructure(*vm, jsNull()));

        // The atoms exist first. Atomizing a string whose characters have no atom turns that string into the atom, and then
        // the heap has nothing to retain.
        AtomString atom { characters };
        AtomString substringAtom { characters.subspan(1) };

        unsigned retained = 0;
        for (unsigned i = 0; i < count; ++i) {
            retained += retainInHeap(*vm, globalObject, atom, ExternalStringImpl::create(characters, &externalStrings, didReleaseExternalString));

            // A substring can hold the last reference to an external string.
            String base { ExternalStringImpl::create(characters, &basesOfSubstrings, didReleaseExternalString) };
            retained += retainInHeap(*vm, globalObject, substringAtom, base.substringSharingImpl(1).releaseImpl());
        }
        EXPECT_EQ(retained, 2 * count);
        EXPECT_EQ(externalStrings.total.load(), 0u);
        EXPECT_EQ(basesOfSubstrings.total.load(), 0u);

        vm->heap.collectNow(JSC::Sync, JSC::CollectionScope::Full);

        EXPECT_GT(externalStrings.total.load(), 0u);
        EXPECT_EQ(externalStrings.onMarkingHelpers.load(), 0u);
        EXPECT_GT(basesOfSubstrings.total.load(), 0u);
        EXPECT_EQ(basesOfSubstrings.onMarkingHelpers.load(), 0u);

        vm = nullptr;
    }
}

} // namespace TestWebKitAPI
