/*
 *  Copyright (C) 1999-2002 Harri Porten (porten@kde.org)
 *  Copyright (C) 2001 Peter Kelly (pmk@post.com)
 *  Copyright (C) 2004-2021 Apple Inc. All rights reserved.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public License
 *  along with this library; see the file COPYING.LIB.  If not, write to
 *  the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 *  Boston, MA 02110-1301, USA.
 *
 */

#include "config.h"
#include "JSString.h"

#if ENABLE(AOT)
#include "AOTPropertyCachesStringKeys.h"
#endif
#include "JSGlobalObjectFunctions.h"
#include "JSGlobalObjectInlines.h"
#include "JSObjectInlines.h"
#include "JSStringVisitInlines.h"
#include "RetainedStrings.h"
#include "StringObject.h"
#include "StrongInlines.h"
#include "StructureCreateInlines.h"
#include <wtf/NeverDestroyed.h>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC {

const ClassInfo JSString::s_info = { "string"_s, nullptr, nullptr, nullptr, CREATE_METHOD_TABLE(JSString) };

Structure* JSString::createStructure(VM& vm, JSGlobalObject* globalObject, JSValue proto)
{
    return Structure::create(vm, globalObject, proto, defaultTypeInfo(), info());
}

JSString* JSString::createEmptyString(VM& vm)
{
    JSString* newString = new (NotNull, allocateCell<JSString>(vm)) JSString(vm, *StringImpl::empty());
    newString->finishCreation(vm);
    return newString;
}

template<>
void JSRopeString::RopeBuilder<RecordOverflow>::expand()
{
    RELEASE_ASSERT(!this->hasOverflowed());
    ASSERT(m_index == JSRopeString::s_maxInternalRopeLength);
    static_assert(3 == JSRopeString::s_maxInternalRopeLength);
    ASSERT(m_length);
    ASSERT(m_strings[0]->length());
    ASSERT(m_strings[1]->length());
    ASSERT(m_strings[2]->length());

    JSString* string = JSRopeString::create(m_vm, m_strings[0], m_strings[1], m_strings[2]);
    ASSERT(string->length() == m_length);
    m_strings[0] = string;
    m_index = 1;
}

void JSString::dumpToStream(const JSCell* cell, PrintStream& out)
{
    const JSString* thisObject = uncheckedDowncast<JSString>(cell);
    out.printf("<%p, %s, [%u], ", thisObject, thisObject->className().characters(), thisObject->length());
    uintptr_t pointer = thisObject->fiberConcurrently();
    if (pointer & isRopeInPointer) {
        if (pointer & JSRopeString::isSubstringInPointer)
            out.printf("[substring]");
        else
            out.printf("[rope]");
    } else {
        if (WTF::StringImpl* ourImpl = std::bit_cast<StringImpl*>(pointer)) {
            if (ourImpl->is8Bit())
                out.printf("[8 %p]", ourImpl->span8().data());
            else
                out.printf("[16 %p]", ourImpl->span16().data());
        }
    }
    out.printf(">");
}

bool JSString::equalSlowCase(JSGlobalObject* globalObject, JSString* other) const
{
    return equalInline(globalObject, other);
}

#if USE(BUN_JSC_ADDITIONS)
bool JSString::equalResolvingRopes(JSString* other) const
{
    if (length() != other->length())
        return false;
    const JSString* operands[2] { this, other };
    if (isNonSubstringRope() && other->isNonSubstringRope())
        static_cast<const JSRopeString*>(this)->resolveRope(nullptr);
    if (!equalWithoutResolvingRopes(other)) {
        for (auto* operand : operands) {
            if (operand->isNonSubstringRope())
                static_cast<const JSRopeString*>(operand)->resolveRope(nullptr);
        }
        return false;
    }
    if (isNonSubstringRope() && other->isRope())
        static_cast<const JSRopeString*>(this)->resolveRope(nullptr);
    else if (isRope() && other->isNonSubstringRope())
        static_cast<const JSRopeString*>(other)->resolveRope(nullptr);
    // A piece of another string takes the characters of its equal as well, where they are stored as wide as its own: whoever compares it again finds them in one piece.
    for (unsigned i = 0; i < 2; ++i) {
        const JSString* flat = operands[1 - i];
        if (!operands[i]->isRope() || flat->isRope())
            continue;
        StringImpl* impl = flat->valueInternal().get();
        if (impl && impl->is8Bit() == operands[i]->is8Bit())
            static_cast<const JSRopeString*>(operands[i])->convertToNonRope(RefPtr<StringImpl> { impl });
    }
    return true;
}

StringView JSRopeString::LeafIterator::next()
{
    while (true) {
        const JSString* string = m_pending.takeLast();
        if (!string->isRope())
            return StringView { string->valueInternal().get() };
        auto* rope = static_cast<const JSRopeString*>(string);
        if (rope->isSubstring())
            return StringView { rope->substringBase()->valueInternal().get() }.substring(rope->substringOffset(), rope->length());
        auto fibers = rope->fibers();
        for (unsigned i = JSRopeString::s_maxInternalRopeLength; i--;) {
            if (const JSString* fiber = fibers[i])
                m_pending.append(fiber);
        }
    }
}

bool JSString::equalWithoutResolvingRopes(JSString* other) const
{
    // A rope beside characters that lie in one piece, all of 8 bits: `type + "; charset=" + charset` beside the text that was there the last time. Each piece of the rope is compared where it
    // would lie. Nothing is answered for a rope that is deeper than the room here, or that holds a piece of 16 bits.
    auto ropeEqualsCharacters = [](const JSRopeString* rope, std::span<const Latin1Character> characters) -> std::optional<bool> {
        constexpr unsigned room = 24;
        std::array<const JSString*, room> pending;
        unsigned count = 0;
        pending[count++] = rope;
        size_t position = 0;
        while (count) {
            const JSString* string = pending[--count];
            std::span<const Latin1Character> piece;
            if (!string->isRope()) {
                const StringImpl* impl = string->tryGetValueImpl();
                if (!impl)
                    continue;
                if (!impl->is8Bit())
                    return std::nullopt;
                piece = impl->span8();
            } else if (auto* part = static_cast<const JSRopeString*>(string); part->isSubstring()) {
                const StringImpl* impl = part->substringBase()->tryGetValueImpl();
                if (!impl->is8Bit())
                    return std::nullopt;
                piece = impl->span8().subspan(part->substringOffset(), part->length());
            } else {
                if (count + JSRopeString::s_maxInternalRopeLength > room)
                    return std::nullopt;
                auto fibers = part->fibers();
                for (unsigned i = JSRopeString::s_maxInternalRopeLength; i--;) {
                    if (const JSString* fiber = fibers[i])
                        pending[count++] = fiber;
                }
                continue;
            }
            if (!equalSpans(piece, characters.subspan(position, piece.size())))
                return false;
            position += piece.size();
        }
        return true;
    };
    for (auto [rope, flat] : { std::pair { this, static_cast<const JSString*>(other) }, std::pair { static_cast<const JSString*>(other), this } }) {
        if (!rope->isNonSubstringRope() || flat->isRope())
            continue;
        const StringImpl* impl = flat->tryGetValueImpl();
        if (!impl || !impl->is8Bit())
            break;
        if (std::optional<bool> answer = ropeEqualsCharacters(static_cast<const JSRopeString*>(rope), impl->span8()))
            return *answer;
        break;
    }

    auto runOf = [](const JSString* string) -> StringView {
        if (!string->isRope())
            return StringView { string->valueInternal().get() };
        auto* part = static_cast<const JSRopeString*>(string);
        return StringView { part->substringBase()->valueInternal().get() }.substring(part->substringOffset(), part->length());
    };
    if (!isNonSubstringRope() && !other->isNonSubstringRope())
        return runOf(this) == runOf(other);

    unsigned remaining = length();
    ASSERT(remaining == other->length());
    JSRopeString::LeafIterator left { this };
    JSRopeString::LeafIterator right { other };
    StringView a;
    StringView b;
    while (remaining) {
        while (a.isEmpty())
            a = left.next();
        while (b.isEmpty())
            b = right.next();
        unsigned common = std::min(a.length(), b.length());
        bool isSameMemory = a.rawCharacters() == b.rawCharacters() && a.is8Bit() == b.is8Bit();
        if (!isSameMemory && a.left(common) != b.left(common))
            return false;
        a = a.substring(common);
        b = b.substring(common);
        remaining -= common;
    }
    return true;
}
#endif

size_t JSString::estimatedSize(JSCell* cell, VM& vm)
{
    JSString* thisObject = asString(cell);
    uintptr_t pointer = thisObject->fiberConcurrently();
    if (pointer & isRopeInPointer)
        return Base::estimatedSize(cell, vm);
    return Base::estimatedSize(cell, vm) + std::bit_cast<StringImpl*>(pointer)->costDuringGC();
}

template<typename Visitor>
void JSString::visitChildrenImpl(JSCell* cell, Visitor& visitor)
{
    JSString* thisObject = asString(cell);
    ASSERT_GC_OBJECT_INHERITS(thisObject, info());
    Base::visitChildren(thisObject, visitor);

    visitFields(thisObject, visitor);
}

DEFINE_VISIT_CHILDREN(JSString);

template<typename CharacterType>
void JSRopeString::resolveRopeInternalNoSubstring(std::span<CharacterType> buffer, uint8_t* stackLimit) const
{
    auto [fiber0, fiber1, fiber2] = fibers();
    resolveToBuffer(fiber0, fiber1, fiber2, buffer, stackLimit);
}

// Threads that resolve one rope each do all of the work, and the first to be done wins.
void JSRopeString::convertToNonRopeWithThreads(StringImpl* adoptedImpl) const
{
    // Another thread can be between is8Bit() and span8() of value().
    if (adoptedImpl->isAtom() && !adoptedImpl->is8Bit() && is8Bit())
        tryGetValueWithoutGC();

    for (uintptr_t word = fiberConcurrently(); word & isRopeInPointer;) {
        uintptr_t found = WTF::atomicCompareExchangeStrong(&m_fiber, word, std::bit_cast<uintptr_t>(adoptedImpl));
        if (std::exchange(word, found) != found)
            continue;
        if (adoptedImpl->isAtom()) {
            WTF::storeStoreFence();
            const_cast<JSRopeString*>(this)->setPerCellBit(true);
        }
        notifyNeedsDestruction();
        return;
    }
    Ref impl = adoptRef(*adoptedImpl);
    if (impl->isAtom())
        adoptAtomWithThreads(vm(), static_cast<AtomStringImpl&>(impl.get()));
}

void JSString::adoptAtomWithThreads(VM& vm, AtomStringImpl& atom) const
{
    SUPPRESS_UNCOUNTED_LOCAL StringImpl* impl = tryGetValueImpl();
    // Another thread can be between is8Bit() and span8() of what value() gave it.
    if (impl->is8Bit() != atom.is8Bit()) {
        vm.retainedStrings().addAtomOfOtherWidth(this, atom);
        return;
    }
    // There is one atom for a text, so whoever is faster stores the same.
    uintptr_t word = std::bit_cast<uintptr_t>(impl);
    if (impl != &atom && WTF::atomicCompareExchangeStrong(&m_fiber, word, std::bit_cast<uintptr_t>(static_cast<StringImpl*>(&atom))) == word) {
        atom.ref();
        vm.retainedStrings().addReplacedImpl(this, adoptRef(*impl));
    }
    WTF::storeStoreFence();
    const_cast<JSString*>(this)->setPerCellBit(true);
}

AtomStringImpl* JSString::atomizeWithThreads(VM& vm, bool onlyIfExisting) const
{
    if (SUPPRESS_UNCOUNTED_LOCAL AtomStringImpl* atom = vm.retainedStrings().atomOfOtherWidth(this))
        return atom;
    SUPPRESS_UNCOUNTED_LOCAL StringImpl* impl = tryGetValueImpl();
    // The lookup hashes it, unless it is empty.
    bool isFirstUse = !impl->hasHash() && impl->length();
    RefPtr atom = onlyIfExisting ? AtomStringImpl::lookUp(impl) : AtomStringImpl::add(impl);
    if (!atom)
        return nullptr;
    if (impl->is8Bit() != atom->is8Bit() && isFirstUse) {
        ASSERT(impl->hasHash());
        return vm.retainedStrings().addAtomOfOtherWidthAtFirstUse(this, atom.releaseNonNull());
    }
    adoptAtomWithThreads(vm, *atom);
    if (impl = tryGetValueImpl(); impl == atom.get()) [[likely]]
        return static_cast<AtomStringImpl*>(impl);
    return vm.retainedStrings().atomOfOtherWidth(this);
}

#if ENABLE(AOT)
static NEVER_INLINE AtomString atomStringOfWideSubstring(std::span<const char16_t> characters)
{
    std::array<Latin1Character, AOT::SharedPart::maxLength> buffer;
    if (std::optional latin1 = AOT::latin1CharactersOf(characters, buffer))
        return *latin1;
    return characters;
}

static NEVER_INLINE RefPtr<StringImpl> tryMakeCharactersOfWideSubstring(AOT::Instance& instance, const JSRopeString& string, std::span<const char16_t> characters)
{
    if (characters.size() < AOT::SharedPart::minLength || characters.size() > AOT::SharedPart::maxLength)
        return nullptr;
    return AOT::makeCharactersOfShortPart(instance, string, characters);
}
#endif

// The characters of a substring that becomes flat. It is shorter than its base.
template<bool withThreads>
static NEVER_INLINE Ref<StringImpl> makeCharactersOfSubstringImpl(const JSRopeString& string, StringImpl& base, unsigned offset, unsigned length)
{
    assumeThreadsEnabledIs<withThreads>();
#if ENABLE(AOT)
    // The end of a collection names stack frames by strings that are dead, and has already swept the cache of short parts.
    if (!base.is8Bit() && !string.vm().heap.worldIsStopped()) {
        if (AOT::Instance* instance = string.vm().aotState().onlyInstance) [[unlikely]] {
            if (RefPtr impl = tryMakeCharactersOfWideSubstring(*instance, string, base.span16().subspan(offset, length)))
                return impl.releaseNonNull();
        }
    }
#else
    UNUSED_PARAM(string);
#endif
    // Threads that cut up one text would all be writing to its reference count. A longer copy would have to be reported to the heap.
    if (threadsEnabled() && length <= (base.is8Bit() ? 256 : 128)) [[unlikely]] {
        if (base.is8Bit())
            return StringImpl::create(base.span8().subspan(offset, length));
        // This is the last chance of a word to get the width of its atom. Longer strings of different widths are slow to compare.
        constexpr unsigned maxLengthOfWord = 16;
        auto characters = base.span16().subspan(offset, length);
        return length <= maxLengthOfWord && WTF::charactersAreAllLatin1(characters) ? StringImpl::create8BitUnconditionally(characters) : StringImpl::create(characters);
    }
    return StringImpl::createSubstringSharingImpl(base, offset, length);
}

ALWAYS_INLINE GCOwnedDataScope<AtomStringImpl*> JSRopeString::resolveRopeToAtomStringImpl(JSGlobalObject* globalObject) const
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    auto convertToAtomString = [&](StringImpl* string) -> GCOwnedDataScope<AtomStringImpl*> {
        // Another thread may have resolved it first.
        if (threadsEnabled() && string && !string->isAtom()) [[unlikely]]
            return { this, atomizeWithThreads(vm, false) };
        ASSERT(!string || string->isAtom());
        return { this, static_cast<AtomStringImpl*>(string) };
    };

    if (length() > maxLengthForOnStackResolve) {
        scope.release();
        constexpr bool reportAllocation = true;
        return convertToAtomString(resolveRopeWithFunction<reportAllocation>(globalObject, [&](Ref<StringImpl>&& newImpl) {
            return AtomStringImpl::add(Ref { WTF::move(newImpl) }.ptr());
        }));
    }

    RefPtr<AtomStringImpl> atomString;
    uint8_t* stackLimit = std::bit_cast<uint8_t*>(vm.softStackLimit());
    if (!isSubstring()) {
        if (is8Bit()) {
            std::array<Latin1Character, maxLengthForOnStackResolve> buffer;
            resolveRopeInternalNoSubstring(std::span { buffer }.first(length()), stackLimit);
            atomString = AtomStringImpl::add(std::span<const Latin1Character> { buffer }.first(length()));
        } else {
            std::array<char16_t, maxLengthForOnStackResolve> buffer;
            resolveRopeInternalNoSubstring(std::span { buffer }.first(length()), stackLimit);
            atomString = AtomStringImpl::add(std::span<const char16_t> { buffer }.first(length()));
        }
    } else {
        const StringImpl& base = *substringBase()->valueInternal().get();
        if (base.is8Bit())
            atomString = AtomStringImpl::add(base.span8().subspan(substringOffset(), length()));
        else {
            std::span<const char16_t> characters = base.span16().subspan(substringOffset(), length());
#if ENABLE(AOT)
            if (vm.hasCompiledCode()) [[unlikely]]
                atomString = atomStringOfWideSubstring(characters).releaseImpl();
            else
#endif
                atomString = AtomStringImpl::add(characters);
        }
    }

    size_t sizeToReport = atomString->hasOneRef() ? atomString->cost() : 0;
    convertToNonRope(RefPtr<StringImpl> { WTF::move(atomString) });
    // If we resolved a string that didn't previously exist, notify the heap that we've grown.
    vm.heap.reportExtraMemoryAllocated(this, sizeToReport);
    return convertToAtomString(valueInternal());
}

GCOwnedDataScope<AtomStringImpl*> JSRopeString::resolveRopeToAtomString(JSGlobalObject* globalObject) const
{
    return JSC_CALL_MEMBER_WITH_COPY_FOR_THREADS(resolveRopeToAtomStringImpl, globalObject);
}

GCOwnedDataScope<AtomStringImpl*> JSRopeString::resolveRopeToExistingAtomString(JSGlobalObject* globalObject) const
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);

    if (length() > maxLengthForOnStackResolve) {
        RefPtr<AtomStringImpl> existingAtomString;
        constexpr bool reportAllocation = true;
        resolveRopeWithFunction<reportAllocation>(globalObject, [&](Ref<StringImpl>&& newImplMoveIn) -> Ref<StringImpl> {
            Ref newImpl = WTF::move(newImplMoveIn);
            existingAtomString = AtomStringImpl::lookUp(newImpl.ptr());
            if (existingAtomString)
                return Ref { *existingAtomString };
            return WTF::move(newImpl);
        });
        RETURN_IF_EXCEPTION(scope, { });
        if (threadsEnabled()) [[unlikely]]
            return { this, atomizeWithThreads(vm, true) };
        return { this, existingAtomString.get() };
    }

    RefPtr<AtomStringImpl> existingAtomString;
    if (!isSubstring()) {
        uint8_t* stackLimit = std::bit_cast<uint8_t*>(vm.softStackLimit());
        if (is8Bit()) {
            std::array<Latin1Character, maxLengthForOnStackResolve> buffer;
            resolveRopeInternalNoSubstring(std::span { buffer }.first(length()), stackLimit);
            existingAtomString = AtomStringImpl::lookUp(std::span { buffer }.first(length()));
        } else {
            std::array<char16_t, maxLengthForOnStackResolve> buffer;
            resolveRopeInternalNoSubstring(std::span { buffer }.first(length()), stackLimit);
            existingAtomString = AtomStringImpl::lookUp(std::span { buffer }.first(length()));
        }
    } else
        existingAtomString = StringView { substringBase()->valueInternal() }.substring(substringOffset(), length()).toExistingAtomString().releaseImpl();

    if (existingAtomString)
        convertToNonRope(existingAtomString.get());
    return { this, existingAtomString.get() };
}

static const RefPtr<StringImpl>& nullStringImpl()
{
    static NeverDestroyed<const RefPtr<StringImpl>> null;
    return null.get();
}

static uint8_t* stackLimitOfCurrentThread(VM& vm)
{
    const StackBounds& stack = Thread::currentSingleton().stack();
    void* limit = vm.softStackLimit();
    return static_cast<uint8_t*>(stack.contains(limit) ? limit : stack.recursionLimit());
}

// So that N threads do not make N copies of a long rope. No other lock is taken under this one.
static NEVER_INLINE bool tryResolveRopeOnce(VM& vm, const JSRopeString& rope)
{
    {
        CellLocker locker { &rope };
        if (!rope.isRope())
            return true;
        if (!rope.resolveRopeWithoutGC())
            return false;
    }
    vm.heap.reportExtraMemoryAllocated(&rope, rope.getValueImpl()->sizeInBytes());
    return true;
}

template<bool reportAllocation, typename Function>
ALWAYS_INLINE const RefPtr<StringImpl>& JSRopeString::resolveRopeWithFunction(JSGlobalObject* nullOrGlobalObjectForOOM, NOESCAPE const Function& function) const
{
    ASSERT(wasRope());

    VM& vm = this->vm();
    if constexpr (validateDFGDoesGC)
        vm.verifyCanGC();

    if (isSubstring()) {
        ASSERT(!substringBase()->isRope());
        StringImpl& base = *substringBase()->valueInternal().get();
        convertToNonRope(function(threadsEnabled()
            ? makeCharactersOfSubstringImpl<true>(*this, base, substringOffset(), length())
            : makeCharactersOfSubstringImpl<false>(*this, base, substringOffset(), length())));
        return valueInternal();
    }

    auto stackLimit = [&] {
        if constexpr (reportAllocation)
            return std::bit_cast<uint8_t*>(vm.softStackLimit());
        else
            return stackLimitOfCurrentThread(vm);
    };

    if (reportAllocation && length() >= 64 * KB && threadsEnabled() && tryResolveRopeOnce(vm, *this)) [[unlikely]]
        return valueInternal();

    if (is8Bit()) {
        std::span<Latin1Character> buffer;
        auto newImpl = StringImpl::tryCreateUninitialized(length(), buffer);
        if (!newImpl) {
            outOfMemory(nullOrGlobalObjectForOOM);
            return nullStringImpl();
        }

        size_t sizeToReport = Heap::shouldReportExtraMemory(buffer.size_bytes()) ? newImpl->costForHolder() : 0;
        resolveRopeInternalNoSubstring(buffer, stackLimit());
        convertToNonRope(function(newImpl.releaseNonNull()));
        if constexpr (reportAllocation)
            vm.heap.reportExtraMemoryAllocated(this, sizeToReport);
        return valueInternal();
    }
    
    std::span<char16_t> buffer;
    auto newImpl = StringImpl::tryCreateUninitialized(length(), buffer);
    if (!newImpl) {
        outOfMemory(nullOrGlobalObjectForOOM);
        return nullStringImpl();
    }

    size_t sizeToReport = Heap::shouldReportExtraMemory(buffer.size_bytes()) ? newImpl->costForHolder() : 0;
    resolveRopeInternalNoSubstring(buffer, stackLimit());
    convertToNonRope(function(newImpl.releaseNonNull()));
    if constexpr (reportAllocation)
        vm.heap.reportExtraMemoryAllocated(this, sizeToReport);
    return valueInternal();
}

const RefPtr<StringImpl>& JSRopeString::resolveRope(JSGlobalObject* nullOrGlobalObjectForOOM) const
{
    return *callWithCopyForThreads([](const JSRopeString* rope, JSGlobalObject* globalObject) ALWAYS_INLINE_LAMBDA {
        constexpr bool reportAllocation = true;
        return &rope->resolveRopeWithFunction<reportAllocation>(globalObject, [](Ref<StringImpl>&& newImpl) {
            return WTF::move(newImpl);
        });
    }, this, nullOrGlobalObjectForOOM);
}

const RefPtr<StringImpl>& JSRopeString::resolveRopeWithoutGC() const
{
    constexpr bool reportAllocation = false;
    return resolveRopeWithFunction<reportAllocation>(nullptr, [](Ref<StringImpl>&& newImpl) {
        return WTF::move(newImpl);
    });
}

void JSRopeString::outOfMemory(JSGlobalObject* nullOrGlobalObjectForOOM) const
{
    ASSERT(wasRope());
    if (nullOrGlobalObjectForOOM) {
        VM& vm = nullOrGlobalObjectForOOM->vm();
        auto scope = DECLARE_THROW_SCOPE(vm);
        throwOutOfMemoryError(nullOrGlobalObjectForOOM, scope);
    }
}

JSValue JSString::toPrimitive(JSGlobalObject*, PreferredPrimitiveType) const
{
    return const_cast<JSString*>(this);
}

double JSString::toNumber(JSGlobalObject* globalObject) const
{
    VM& vm = globalObject->vm();
    auto scope = DECLARE_THROW_SCOPE(vm);
    auto view = this->view(globalObject);
    RETURN_IF_EXCEPTION(scope, 0);
    return jsToNumber(view);
}

inline StringObject* StringObject::create(VM& vm, JSGlobalObject* globalObject, JSString* string)
{
    StringObject* object = new (NotNull, allocateCell<StringObject>(vm)) StringObject(vm, globalObject->stringObjectStructure());
    object->finishCreation(vm, string);
    return object;
}

JSObject* JSString::toObject(JSGlobalObject* globalObject) const
{
    return StringObject::create(globalObject->vm(), globalObject, const_cast<JSString*>(this));
}

bool JSString::getStringPropertyDescriptor(JSGlobalObject* globalObject, PropertyName propertyName, PropertyDescriptor& descriptor)
{
    if (propertyName == Identifiers::lengthAtom()) {
        descriptor.setDescriptor(jsNumber(length()), PropertyAttribute::DontEnum | PropertyAttribute::DontDelete | PropertyAttribute::ReadOnly);
        return true;
    }

    std::optional<uint32_t> index = parseIndex(propertyName);
    if (index && index.value() < length()) {
        descriptor.setDescriptor(getIndex(globalObject, index.value()), PropertyAttribute::DontDelete | PropertyAttribute::ReadOnly);
        return true;
    }

    return false;
}

GCOwnedDataScope<const RefPtr<StringImpl>&> JSString::tryGetValueWithoutGC() const
{
    if (isRope()) {
        // Pass nullptr for the JSGlobalObject so that resolveRope does not throw in the event of an OOM error.
        return { this, static_cast<const JSRopeString*>(this)->resolveRopeWithoutGC() };
    }
    return { this, valueInternal() };
}

JSString* jsStringWithCacheSlowCase(VM& vm, StringImpl& stringImpl)
{
    ASSERT(stringImpl.length() > 1 || (stringImpl.length() == 1 && stringImpl[0] > maxSingleCharacterString));
    JSString* string = JSString::create(vm, stringImpl);
    vm.lastCachedString.setWithoutWriteBarrier(string);
    return string;
}

JSString* NonLatin1SingleCharacterStringCache::make(VM& vm, GCDeferralContext* deferralContext, char16_t c)
{
    ASSERT(c > maxSingleCharacterString);
    auto& entry = m_cache[c % capacity];
    if (entry.character == c)
        return entry.string;
    JSString* string = JSString::create(vm, deferralContext, StringImpl::create(std::span { &c, 1 }));
    entry = { string, c };
    return string;
}

#if USE(BUN_JSC_ADDITIONS)

void JSRopeString::iterRopeInternalNoSubstring(jsstring_iterator* iter) const
{
    auto fibers = this->fibers();
    for (size_t i = 0; i < s_maxInternalRopeLength && fibers[i] && !iter->stop; ++i) {
        if (fibers[i]->isRope()) {
            iterRopeSlowCase(iter);
            return;
        }
    }

    size_t position = 0;

    for (size_t i = 0; i < s_maxInternalRopeLength && fibers[i] && !iter->stop; ++i) {
        const StringImpl& fiberString = *fibers[i]->valueInternal().get();
        unsigned length = fiberString.length();
        if (fiberString.is8Bit())
            StringImpl::iterCharacters(iter, position, fiberString.span8().data(), length);
        else
            StringImpl::iterCharacters(iter, position, fiberString.span16().data(), length);
        position += length;
    }

    ASSERT(iter->stop || length() == position);
}

void JSRopeString::iterRope(jsstring_iterator *iter) const
{
     ASSERT(wasRope());

    if (isSubstring()) {
        ASSERT(!substringBase()->isRope());
        StringImpl *impl = substringBase()->valueInternal().get();

        if (impl->is8Bit()) {
            auto ptr = impl->span8().data() + substringOffset();
            size_t end = length();
            iter->append8(iter, (void*)ptr, end);
        } else {
            auto ptr = impl->span16().data() + substringOffset();
            size_t end = length();
            iter->append16(iter, (void*)ptr, end);
        }

        return;
    }


    iterRopeInternalNoSubstring(iter);
}

void JSRopeString::iterRopeSlowCase(jsstring_iterator* iter) const
{
    auto fibers = this->fibers();
    size_t position = length(); // We will be working backwards over the rope.
    Vector<JSString*, 32, UnsafeVectorOverflow> workQueue; // These strings are kept alive by the parent rope, so using a Vector is OK.

    for (size_t i = 0; i < s_maxInternalRopeLength && fibers[i]; ++i)
        workQueue.append(fibers[i]);

    while (!workQueue.isEmpty() && !iter->stop) {
        JSString* currentFiber = workQueue.last();
        workQueue.removeLast();

        if (currentFiber->isRope()) {
            JSRopeString* currentFiberAsRope = static_cast<JSRopeString*>(currentFiber);
            if (currentFiberAsRope->isSubstring()) {
                ASSERT(!currentFiberAsRope->substringBase()->isRope());
                StringImpl* string = static_cast<StringImpl*>(
                    currentFiberAsRope->substringBase()->valueInternal().get());
                unsigned offset = currentFiberAsRope->substringOffset();
                unsigned length = currentFiberAsRope->length();
                position -= length;
                if (string->is8Bit())
                    StringImpl::iterCharacters(iter, position, string->span8().data() + offset, length);
                else
                    StringImpl::iterCharacters(iter, position, string->span16().data() + offset, length);
                continue;
            }
            auto innerFibers = currentFiberAsRope->fibers();
            for (size_t i = 0; i < s_maxInternalRopeLength && innerFibers[i] && !iter->stop; ++i)
                workQueue.append(innerFibers[i]);
            continue;
        }

        StringImpl* string = static_cast<StringImpl*>(currentFiber->valueInternal().get());
        unsigned length = string->length();
        position -= length;
        if (string->is8Bit())
            StringImpl::iterCharacters(iter, position, string->span8().data(), length);
        else
            StringImpl::iterCharacters(iter, position, string->span16().data(), length);
    }

    ASSERT(position == 0 || iter->stop);
}

#endif


NEVER_INLINE AtomStringImpl& JSString::atomizeForIdentifier(JSGlobalObject* globalObject) const
{
    VM& vm = globalObject->vm();
    if (threadsEnabled()) [[unlikely]]
        return *atomizeWithThreads(vm, false);
    if (vm.lastAtomizedIdentifierStringImpl.ptr() != valueInternal().get()) {
        vm.lastAtomizedIdentifierStringImpl = *valueInternal().get();
        vm.lastAtomizedIdentifierAtomStringImpl = AtomStringImpl::add(protect(valueInternal())).releaseNonNull();
        // It is possible that AtomStringImpl::add converts existing valueInternal()'s StringImpl to AtomicStringImpl,
        // thus we need to recheck atomicity status here.
        if (!existingAtomOrNull())
            swapToAtomString(vm, RefPtr { vm.lastAtomizedIdentifierAtomStringImpl.ptr() });
    }
    return vm.lastAtomizedIdentifierAtomStringImpl.get();
}

} // namespace JSC

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END