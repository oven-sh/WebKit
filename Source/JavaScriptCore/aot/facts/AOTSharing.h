/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(AOT)

#include "AOTID.h"
#include "AOTLayout.h"
#include <memory>

namespace JSC { namespace AOT {

class BuildContext;

namespace Wire {
struct SharingRemarkRecord;
}

namespace Typed {

class BodyIndex;
class BodyValue;
class Facts;
class Program;
struct SharingTables;

// What other threads can do to an object, a field or a variable.
enum class Sharing : uint8_t {
    // No two threads use it at once. The result of a thread can go on to be used by the main thread.
    Confined,
    // Several threads may read it at once, and the program does not write to it while they can. Code that assumes one thread
    // is right for it, as long as a read stores nothing in it, and a header whose lock bits are set is not misread.
    ReadOnly,
    // It may be written while another thread uses it.
    Shared,
};

enum class SharedKind : uint8_t {
    Promise, // Also a resolving function or an async generator.
    Generator,
    AsyncGenerator,
    Array,
    Collection,
    RegExp,
    Object, // Of any kind.
};
constexpr size_t numberOfSharedKinds = static_cast<size_t>(SharedKind::Object) + 1;

// Whether the analysis has followed an operation into a function, in all activations of the caller.
enum class FollowedCall : uint8_t { NotAlways, ForSomeReceivers, Always };
// The operand in which the operation looks for a method or an accessor, if any.
ValueID receiverOfFollowedCall(const BodyValue&);

// Everything is Confined in a program that starts no thread. Whatever the analysis knows nothing of is Shared.
// Strings are not followed: in a program with threads any string may be in use by several.
// Nor are the bytes of buffers: any of them may change under a thread, as those of a SharedArrayBuffer do.
class SharingFacts {
public:
    SharingFacts();
    explicit SharingFacts(std::unique_ptr<SharingTables>&&);
    SharingFacts(SharingFacts&&);
    SharingFacts& operator=(SharingFacts&&);
    ~SharingFacts();

    bool hasThreads() const { return !!m_tables; }

    // Any part of any object that a value of the function's body, as it was read, may be. Not what those objects refer to.
    Sharing ofValue(FunctionID function, const BodyIndex& body, ValueID value) const { return m_tables ? lookUpValue(function, body, value) : Sharing::Confined; }
    // What an operation of the body touches itself: its operands, its variable, the prototypes that it asks, the list behind its
    // iterator, the promise that it awaits. For an access by name, that name only. Not what a function of the program does that it calls.
    Sharing ofOperation(FunctionID function, const BodyIndex& body, ValueID operation) const { return m_tables ? lookUpOperation(function, body, operation) : Sharing::Confined; }
    // The most that ofOperation() says of any operation of the function.
    Sharing ofFunction(FunctionID function) const { return m_tables ? lookUpFunction(function) : Sharing::Confined; }

    // The same, with everything that the function can call.
    Sharing ofCall(FunctionID function) const { return m_tables ? lookUpCall(function) : Sharing::Confined; }
    // What is said of the callee holds for the objects and the threads of the calls that were followed, and for no others.
    FollowedCall hasFollowed(FunctionID caller, const BodyIndex&, ValueID call, FunctionID callee) const;
    // In some activation the value is never an object, so what is stored in it or passed to it was not followed.
    bool lacksObjectsSomewhere(FunctionID, const BodyIndex&, ValueID) const;
    // A function of the library that is the code of a built-in, or a part of it. What is said of its operations holds for all of
    // its callers together. Where it is inlined, what is said of the operation that it is inlined for holds too.
    bool standsForBuiltin(FunctionID function) const { return m_tables && lookUpStandsForBuiltin(function); }

    // Confined only if no other thread can get any closure of the function, be it just to call it.
    Sharing ofClosures(FunctionID function) const { return m_tables ? lookUpClosures(function) : Sharing::Confined; }
    Sharing ofVariable(VariableID variable) const { return m_tables ? lookUpVariable(variable) : Sharing::Confined; }
    // In every object or environment of the layout, and of the layouts that extend it.
    Sharing ofField(FieldReference field) const { return m_tables ? lookUpField(field) : Sharing::Confined; }
    Sharing ofLayout(LayoutID layout) const { return m_tables ? lookUpLayout(layout) : Sharing::Confined; }

    // Some object of the layout has a name that is Shared, while accesses under its other names are not.
    bool sharesSingleNames(LayoutID) const;

    // Shared if any object of the kind is, and otherwise Confined. For what an image has one of.
    Sharing ofKind(SharedKind kind) const { return m_tables ? lookUpKind(kind) : Sharing::Confined; }

    // Whether a RegExp that is made there has to be RegExpObject::isSharedByThreads(). It goes by the position so that the plan,
    // the walk and both code generators get the same answer.
    bool sharesRegExpMadeAt(FunctionID, uint32_t position) const;

    // Whether a buffer can be detached or resized, or a view be given another `length`, while another thread uses it.
    bool mayChangeStorageOfSharedViews() const { return m_tables && lookUpMayChangeStorageOfSharedViews(); }

    // The program names Thread.restrict. Only then does a shared read of an array's length, or of a compiled object's prototype, have to be ready to throw.
    bool mayRestrictObjects() const;
    // What the program is expected to do to the objects of a Shared layout again and again. A wrong answer only costs time: see AOTSharedFields.h.
    bool expectsFreezing(LayoutID) const;
    bool expectsDeletion(LayoutID, PropertyKeyID) const;
    bool expectsRedefinition(LayoutID, PropertyKeyID, OptionSet<FieldForm>) const;

    // Also if only the part behind an await or a yield may.
    bool mayRunOffMainThread(FunctionID function) const { return m_tables && lookUpMayRunOffMainThread(function); }

    // Where the run time enters code of the program that is taken to run on the main thread, that code makes sure of it.
    bool checksThreadAtStart(FunctionID function) const { return m_tables && lookUpChecksThreadAtStart(function); }
    bool checksThreadWhenResumed(FunctionID function) const { return m_tables && lookUpChecksThreadWhenResumed(function); }
    // Likewise for the body of a module that is taken to start before any thread does.
    bool checksThatItStartsAlone(FunctionID function) const { return m_tables && lookUpChecksThatItStartsAlone(function); }

    // For a function of the program. What is said of the others leaves out what it does.
    bool isTakenNeverToRun(FunctionID) const;

    // The analysis knows where the closures of the function go, and nothing calls them. The other answers still say the worst of it.
    bool isNeverCalled(FunctionID) const;

    // The analysis did not run or did not finish, so the answers rest on no fact of Link.
    bool sharesEverything() const;
    // The answers are those of the second attempt, which count on ThreadScheduler::willPrintFatalError().
    bool tellsLibraryApart() const;

    // The answers hold only if the executable refuses to start a thread with any other function. Null if it need not.
    const Vector<FunctionID>* onlyEntriesOfThreads() const;
    // They also need Thread.current to be a stand-in that holds nothing. Only if there is such a list.
    bool mustHideCurrentThread() const;
    // And these members of built-ins to be locked, beside Facts::builtinMembersLockedAtStartUp().
    BitVector membersToLock() const;

    // Empty unless the build asks for ReportSet::Sharing.
    std::span<const Wire::SharingRemarkRecord> remarks() const;

private:
    Sharing lookUpValue(FunctionID, const BodyIndex&, ValueID) const;
    Sharing lookUpOperation(FunctionID, const BodyIndex&, ValueID) const;
    Sharing lookUpFunction(FunctionID) const;
    Sharing lookUpCall(FunctionID) const;
    Sharing lookUpClosures(FunctionID) const;
    bool lookUpStandsForBuiltin(FunctionID) const;
    bool lookUpMayChangeStorageOfSharedViews() const;
    Sharing lookUpVariable(VariableID) const;
    Sharing lookUpField(FieldReference) const;
    Sharing lookUpLayout(LayoutID) const;
    Sharing lookUpKind(SharedKind) const;
    bool lookUpMayRunOffMainThread(FunctionID) const;
    bool lookUpChecksThatItStartsAlone(FunctionID) const;
    bool lookUpChecksThreadAtStart(FunctionID) const;
    bool lookUpChecksThreadWhenResumed(FunctionID) const;

    std::unique_ptr<SharingTables> m_tables;
};

// Whether the layout is Shared, and a field can move out of its slot beside any access to its object.
bool mayGuessTypesOfSharedLayout(const Program&, const SharingFacts&, LayoutID);

// For a program that may start a thread.
SharingFacts analyzeSharing(const Facts&, BuildContext&);

} } } // namespace JSC::AOT::Typed

#endif // ENABLE(AOT)
