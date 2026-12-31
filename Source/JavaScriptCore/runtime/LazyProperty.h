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

#pragma once

#include "Heap.h"
#include "ThreadLocks.h"
#include <wtf/Atomics.h>

namespace JSC {

class JSCell;

JS_EXPORT_PRIVATE uintptr_t initializeLazyProperty(const JSCell* owner, uintptr_t& property);
JS_EXPORT_PRIVATE void setLazyProperty(VM&, const JSCell* owner, uintptr_t& property, JSCell* value);

// With useJSThreads. One thread runs the initializer, and the others see its value only when the initializer has returned.
uintptr_t initializeLazyPropertyOnce(VM&, const JSCell* owner, uintptr_t& property, void (*initializer)(const void*), const void* argument);
void setLazyPropertyWithThreads(VM&, uintptr_t& property, uintptr_t value);
JS_EXPORT_PRIVATE JSC_THREADS_CALL PURE_FUNCTION uintptr_t valueSetByInitializerOnCurrentThread(const uintptr_t& property);

// Note that if all you're doing is calling LazyProperty::get(), it's completely safe to bitcast
// this LazyProperty<JSCell, JSCell>.
template<typename OwnerType, typename ElementType>
class LazyProperty {
public:
    struct Initializer {
        Initializer(OwnerType* owner, LazyProperty& property)
            : vm(Heap::heap(owner)->vm())
            , owner(owner)
            , property(property)
        {
        }
        
        void set(ElementType* value) const;

        VM& vm;
        OwnerType* owner;
        LazyProperty& property;
    };

private:
    friend uintptr_t initializeLazyProperty(const JSCell*, uintptr_t&);
    friend void setLazyProperty(VM&, const JSCell*, uintptr_t&, JSCell*);

    typedef void (*FuncType)(const void* initializer);

public:
    LazyProperty()
    {
    }

    // Tell the property to run the given callback next time someone tries to get the value
    // using get(). The passed callback must be stateless. For example:
    //
    //     property.initLater(
    //         [] (const LazyProperty<Foo, Bar>::Initializer& init) {
    //             init.set(...things...);
    //         });
    //
    // This method is always inlineable and should always compile to a store of a constant
    // pointer no matter how complicated the callback is.
    template<typename Func>
    void initLater(const Func&);

    // This lazily initializes the property. Note that this gracefully supports recursive calls.
    // If this gets called while the property is being initialized, it will simply return null.
    ElementType* get(const OwnerType* owner) const
    {
        ASSERT(!isCompilationThread());
        return getInitializedOnMainThread(owner);
    }
    
    ElementType* getConcurrently() const
    {
        uintptr_t pointer = m_pointer;
        if (pointer & lazyTag) {
            if (pointer & initializingTag) [[unlikely]]
                return std::bit_cast<ElementType*>(valueSetByInitializerOnCurrentThread(m_pointer));
            return nullptr;
        }
        return std::bit_cast<ElementType*>(pointer);
    }

    bool isInitialized() const { return !(m_pointer & lazyTag); }

    ElementType* getInitializedOnMainThread(const OwnerType* owner) const
    {
        uintptr_t pointer = WTF::atomicLoad<MemoryOrder::Relaxed>(const_cast<uintptr_t*>(&m_pointer));
        if (pointer & lazyTag) [[unlikely]] {
            ASSERT(!isCompilationThread());
            return std::bit_cast<ElementType*>(initializeLazyProperty(owner, const_cast<uintptr_t&>(m_pointer)));
        }
        return std::bit_cast<ElementType*>(pointer);
    }
    
    void setMayBeNull(VM&, const OwnerType* owner, ElementType*);
    void set(VM&, const OwnerType* owner, ElementType*);
    
    template<typename Visitor> void visit(Visitor&);
    
    void dump(PrintStream&) const;
    
private:
    template<typename Func>
    static void callFunc(const void* initializer);
    
    static const uintptr_t lazyTag = 1;
    static const uintptr_t initializingTag = 2;
    
    uintptr_t m_pointer { 0 };
};

// It's valid to bitcast any LazyProperty to LazyCellProperty if you're just going to call get()
// or getConcurrently().
typedef LazyProperty<JSCell, JSCell> LazyCellProperty;

} // namespace JSC
