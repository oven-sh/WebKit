#pragma once

#include "VM.h"

namespace JSC {

// Python threads leave and enter the VM in any order, and take these along.
class ScopeOfThread {
    WTF_MAKE_NONCOPYABLE(ScopeOfThread);
public:
    static ScopeOfThread*& innermost() { return s_innermost; }
    // Returns the last one, from which the next call goes the other way.
    static ScopeOfThread* swapAll(ScopeOfThread* scope)
    {
        ScopeOfThread* previous = nullptr;
        for (; scope; previous = std::exchange(scope, std::exchange(scope->m_next, previous)))
            scope->m_swap(*scope);
        return previous;
    }

protected:
    ScopeOfThread(void (*swap)(ScopeOfThread&))
        : m_next(std::exchange(s_innermost, this))
        , m_swap(swap)
    {
    }
    ~ScopeOfThread()
    {
        ScopeOfThread** link = &s_innermost;
        while (*link != this)
            link = &(*link)->m_next;
        *link = m_next;
    }

private:
    ScopeOfThread* m_next;
    void (*m_swap)(ScopeOfThread&);
    JS_EXPORT_PRIVATE static constinit thread_local ScopeOfThread* s_innermost;
};

template<typename T> class SetForScopeOfThread : ScopeOfThread {
public:
    template<typename U> SetForScopeOfThread(T& variable, U&& value)
        : ScopeOfThread([](ScopeOfThread& scope) { std::swap(static_cast<SetForScopeOfThread&>(scope).m_variable, static_cast<SetForScopeOfThread&>(scope).m_otherValue); })
        , m_variable(variable)
        , m_otherValue(variable)
    {
        variable = std::forward<U>(value);
    }
    ~SetForScopeOfThread() { m_variable = WTF::move(m_otherValue); }

private:
    T& m_variable;
    T m_otherValue;
};

// For what they cannot take along.
class OrderedScope {
    WTF_MAKE_NONCOPYABLE(OrderedScope);
public:
    OrderedScope(VM& vm)
        : m_vm(vm)
        , m_outer(vm.enterOrderedScope())
    {
    }
    ~OrderedScope() { m_vm.leaveOrderedScope(m_outer); }

private:
    VM& m_vm;
    unsigned m_outer;
};

} // namespace JSC
