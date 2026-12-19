/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTRealmStartup.h"
#include "MarkedVector.h"
#include <atomic>

namespace JSC {

class CallFrame;
class InlineWatchpointSet;
class JSArray;
class JSCell;
class InternalFunction;
class JSFunction;
class JSValue;
class ObjectPropertyCondition;
class PropertyDescriptor;
class PropertyName;
struct CallerFrameAndPC;

namespace AOT {

enum class RejectedWrite : uint8_t { Store, Definition, Deletion, Prototype };

void didChangeChainObject(VM&, JSObject* changed, UniquedStringImpl* uidOrNull);
void didSetPrototypeOfChainObject(VM&, JSObject* changed);
// False if it has thrown. It sees no fill(), splice() or other locked change of an array half done, but may see some of several single stores.
bool appendArrayLike(JSGlobalObject*, VM&, MarkedArgumentBuffer&, JSValue list);

} // namespace AOT

namespace AOT::RuntimeHooks {

using AOT::appendArrayLike;
using AOT::didCreateClass;
using AOT::didCreateStaticProperty;
using AOT::didRejectWrite;
using AOT::isReportedAsReadOnly;
using AOT::lockedObjectErrorMessage;
using AOT::reflectThrowsOnLockedProperty;
using AOT::takePreallocatedStaticProperty;

void willInitializeRealm(JSGlobalObject*);
Structure* structureForHostFunctions(JSGlobalObject*, Structure*);
bool rejectsNativeConstructorProperty(JSGlobalObject*, PropertyName);
bool definesInheritedValue(JSObject* function, PropertyName, const PropertyDescriptor&);
bool closeNamesOfFunction(VM&, JSObject* function, PropertyName);
bool acceptsHasInstanceOfHost(InternalFunction*, PropertyName, JSValue method);
inline bool locksNativeConstructorPrototypes(JSGlobalObject* realm) { return locksBuiltins(realm); }
String lockedBuiltinPropertyErrorMessage(PropertyName);
String lockedBuiltinPrototypeErrorMessage();
void didCreateRealm(JSGlobalObject*);
enum class DeferredWatchpointKind : bool { Structure, PropertyChange };
void willWatchBuiltins(JSGlobalObject*);
void didWatchBuiltins(JSGlobalObject*);
bool defersWatchpoints(JSGlobalObject*);
struct DeferredWatchpoints;
DeferredWatchpoints*& watchpointsOfRealmBeingCreated();
bool deferWatchpoint(JSGlobalObject*, const ObjectPropertyCondition&, InlineWatchpointSet&, DeferredWatchpointKind);
void installDeferredWatchpoints(JSGlobalObject*);
[[noreturn]] void crashOnHavingABadTime();
[[noreturn]] void stopAtHostResult(Instance&, CallerFrameAndPC* operationFrameRecord, JSValue found, JSCell* function, uint32_t kinds);
inline void didChangePrototypeChain(VM& vm, JSObject* changed, UniquedStringImpl* nameOrNull) { didChangeChainObject(vm, changed, nameOrNull); }
inline void didSetPrototypeOfPrototype(VM& vm, JSObject* changed) { didSetPrototypeOfChainObject(vm, changed); }
// With threads, under the lock of the object. Caches read the new value without that lock, so the guards have to end before it is stored.
void willReplaceMemberOfPrototypeWithThreads(VM&, JSObject* changed, UniquedStringImpl*);
void didReplaceMemberOfPrototype(VM&, JSObject* changed, UniquedStringImpl*);
// Asked under the object's lock. If so, a property may be deleted, or turn into or from an accessor, only while they are stopped.
bool isReadInPlaceByOtherThreads(VM&, JSObject*);
// Likewise for another accessor, or another value with other attributes: it would be read in place by threads that have cached what the old one does.
bool redefinitionStopsOtherThreads(VM&, JSObject*, const PropertyDescriptor& current, const PropertyDescriptor&);
void willStartFirstThread(VM&);
void willAddElementsToPrototype(VM&);
void willInterceptIndexedAccesses(VM&);
bool shouldUseDictionaryForAddition(VM&, JSObject*, Structure*, UniquedStringImpl*);
void didCreateAdditionTransition(VM&, Structure* made);
Structure* addBrandForSuperCall(VM&, JSFunction* newTarget, Structure*);
void finishFillingObjects(VM&);
void transferEagerLoadsToLoader(VM&);
void didStartWatchingReplacements(VM&);
void didChangeMicrotaskQueueing(VM&);
void didChangeHasOwnLastIndices(VM&);
void didMoveStorageOf(VM&, JSCell* view);
void willRecompileRegExp(VM&);
void didChangeGlobalLexicalBindings(JSGlobalObject*);
void setLoopPollsEnabled(VM&, bool);
JSObject* proxyDefinePropertyTarget(VM&, JSValue receiver);
JSObject* proxyOwnKeysTarget(VM&, JSObject* proxy, bool asksDescriptors);

JSArray* tryCreateArrayOfPairs(JSGlobalObject*, JSCell* items);
JSObject* tryMakeSetOfIterable(JSGlobalObject*, CallFrame* constructor, Structure*, JSValue iterable);
JSObject* tryMakeMapOfIterable(JSGlobalObject*, CallFrame* constructor, Structure*, JSValue iterable);

JSObject* tryCopyObject(JSGlobalObject*, JSObject* compiledObject);

class NoHelperThreadsScope {
    WTF_MAKE_NONCOPYABLE(NoHelperThreadsScope);
public:
    NoHelperThreadsScope();
    ~NoHelperThreadsScope();
};
extern std::atomic<bool> wasNoHelperThreadsScopeEntered;
bool isThreadInNoHelperThreadsScope();
ALWAYS_INLINE bool isInNoHelperThreadsScope() { return wasNoHelperThreadsScopeEntered.load(std::memory_order_relaxed) && isThreadInNoHelperThreadsScope(); }

} } // namespace JSC::AOT::RuntimeHooks

#endif // ENABLE(AOT)
