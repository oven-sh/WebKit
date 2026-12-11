/*
 * Copyright (C) 2016-2021 Apple Inc. All rights reserved.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. AND ITS CONTRIBUTORS ``AS IS''
 * AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO,
 * THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL APPLE INC. OR ITS CONTRIBUTORS
 * BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR
 * CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF
 * SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS
 * INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN
 * CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE)
 * ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF
 * THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include "LazyClassStructure.h"

#include "JSCInlines.h"
#include "LazyPropertyInlines.h"

#include "AOTRuntimeHooks.h"

namespace JSC {

NEVER_INLINE uintptr_t initializeLazyProperty(const JSCell* owner, uintptr_t& property)
{
    constexpr uintptr_t lazyTag = LazyCellProperty::lazyTag;
    constexpr uintptr_t initializingTag = LazyCellProperty::initializingTag;
    static_assert(lazyTag == 1 && initializingTag == 2);

    uintptr_t pointer = WTF::atomicLoad<MemoryOrder::Relaxed>(&property);
    if (!(pointer & lazyTag)) // Another thread has initialized it since the caller looked.
        return pointer;

    auto function = *std::bit_cast<LazyCellProperty::FuncType*>(pointer & ~(lazyTag | initializingTag));
    LazyCellProperty::Initializer initializer { const_cast<JSCell*>(owner), *std::bit_cast<LazyCellProperty*>(&property) };
    if (threadsEnabled()) [[unlikely]]
        return initializeLazyPropertyOnce(initializer.vm, owner, property, function, &initializer);

    if (pointer & initializingTag)
        return 0;

    DeferTerminationForAWhile deferTerminationForAWhile { initializer.vm };
    property |= initializingTag;
    function(&initializer);
    RELEASE_ASSERT(!(property & lazyTag));
    RELEASE_ASSERT(!(property & initializingTag));
    return property;
}

NEVER_INLINE void setLazyProperty(VM& vm, const JSCell* owner, uintptr_t& property, JSCell* value)
{
    RELEASE_ASSERT(!(std::bit_cast<uintptr_t>(value) & LazyCellProperty::lazyTag));
    Publication::willStoreCell(vm, owner, value);
    if (threadsEnabled()) [[unlikely]]
        setLazyPropertyWithThreads(vm, property, std::bit_cast<uintptr_t>(value));
    else
        property = std::bit_cast<uintptr_t>(value);
    vm.writeBarrier(owner, value);
}

LazyClassStructure::Initializer::Initializer(VM& vm, JSGlobalObject* global, LazyClassStructure& classStructure, const StructureInitializer& structureInit)
    : vm(vm)
    , global(global)
    , classStructure(classStructure)
    , structureInit(structureInit)
{
}

void LazyClassStructure::Initializer::setPrototype(JSObject* prototype)
{
    RELEASE_ASSERT(!this->prototype);
    RELEASE_ASSERT(!structure);
    RELEASE_ASSERT(!constructor);
    
    this->prototype = prototype;
}

void LazyClassStructure::Initializer::setStructure(Structure* structure)
{
    RELEASE_ASSERT(!this->structure);
    RELEASE_ASSERT(!constructor);

    this->structure = structure;
    structureInit.set(structure);
    
    if (!prototype)
        prototype = structure->storedPrototypeObject();

#if ENABLE(AOT)
    if (vm.hasCompiledCode()) [[unlikely]]
        AOT::RuntimeHooks::didCreateClass(global, classStructure, structure, prototype, nullptr);
#endif
}

void LazyClassStructure::Initializer::setConstructor(JSObject* constructor)
{
    RELEASE_ASSERT(structure);
    RELEASE_ASSERT(prototype);
    RELEASE_ASSERT(!this->constructor);
    
    this->constructor = constructor;

    if (threadsEnabled()) [[unlikely]]
        LazyConstructors::markAsPrototype(vm, constructor);

    prototype->putDirectWithoutTransition(vm, vm.propertyNames->constructor, constructor, static_cast<unsigned>(PropertyAttribute::DontEnum));
    classStructure.m_constructor.set(vm, global, constructor);

#if ENABLE(AOT)
    if (vm.hasCompiledCode()) [[unlikely]]
        AOT::RuntimeHooks::didCreateClass(global, classStructure, structure, prototype, constructor);
#endif
}

template<typename Visitor>
void LazyClassStructure::visit(Visitor& visitor)
{
    m_structure.visit(visitor);
    visitor.append(m_constructor);
}

template void LazyClassStructure::visit(AbstractSlotVisitor&);
template void LazyClassStructure::visit(SlotVisitor&);

void LazyClassStructure::dump(PrintStream& out) const
{
    out.print("<structure = ", m_structure, ", constructor = ", RawPointer(m_constructor.get()), ">");
}

namespace LazyConstructors {

static constinit Lock s_lock;

// The entry of a dead constructor is true of whatever takes its place too, until that gets an heir.
static HashSet<JSObject*>& withoutHeirs() WTF_REQUIRES_LOCK(s_lock)
{
    static NeverDestroyed<HashSet<JSObject*>> constructors;
    return constructors;
}

void markAsPrototype(VM& vm, JSObject* constructor)
{
    if (constructor->mayBePrototype())
        return;
    constructor->didBecomePrototype(vm);
    if (!Options::runsCompiledImage())
        return;
    Locker locker { s_lock };
    withoutHeirs().add(constructor);
}

static bool mayBeListed(JSObject* function)
{
    return Options::runsCompiledImage() && (function->type() == InternalFunctionType || function->type() == JSFunctionType);
}

void didGetHeir(JSObject* function)
{
    if (!mayBeListed(function))
        return;
    Locker locker { s_lock };
    withoutHeirs().remove(function);
}

bool isMarkedWithoutHeir(JSObject* function)
{
    if (!mayBeListed(function))
        return false;
    Locker locker { s_lock };
    return withoutHeirs().contains(function);
}

} // namespace LazyConstructors

} // namespace JSC

