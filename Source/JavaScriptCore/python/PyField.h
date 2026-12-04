#pragma once

#include "WriteBarrier.h"
#include <string_view>

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC::Py {

struct PyException;
struct PyTraceback;
struct PyTuple;

// A reference that is handed over.
struct Owned {
    JSValue value;
};
struct FieldOffset {
    static constexpr bool isReference = true;
    static inline void writeBarrier(JSCell*, JSValue);
    static inline void didReplace(JSCell*, JSValue old, JSValue);
    static inline void didTake(JSValue);
    static inline void didInitialize(JSValue);
    static inline void didAdopt(JSCell*, JSValue old, JSValue);
};
template<typename T> constexpr bool mayCountReferences = true;

// A reference from a cell. It knows its offset, so assignment does the barriers.
template<typename T, typename Offset>
class Field {
public:
    static constexpr bool isCounted = Offset::isReference && mayCountReferences<T>;
    static constexpr bool isVisible = isCounted || (Offset::isReference && std::same_as<T, JSString*>);
    Field() = default;
    Field(const Field&) = delete;
    Field& operator=(const Field& other) { return *this = other.get(); }
    Field& operator=(T value)
    {
        replace(value);
        Offset::writeBarrier(owner(), bits());
        return *this;
    }
    template<typename U, typename V> Field& operator=(const Field<U, V>& other) { return *this = T(other.get()); }
    void operator=(Owned owned) requires(isCounted) { Offset::didAdopt(owner(), std::bit_cast<JSValue>(std::exchange(m_value, std::bit_cast<T>(owned.value))), owned.value), Offset::writeBarrier(owner(), owned.value); }
    ALWAYS_INLINE void initialize(T value) // See the function.
    {
        if constexpr (m_value = value; isCounted)
            Offset::didInitialize(bits());
    }
    void clear() { replace({ }); }
    T take()
    {
        if constexpr (isCounted)
            Offset::didTake(bits());
        return replace({ });
    }
    T exchange(T value)
    {
        T old = m_value;
        if constexpr (isCounted)
            Offset::didTake(bits());
        *this = value;
        return old;
    }
    T leak() { return std::exchange(m_value, { }); } // These two move the reference.
    void adopt(T value) { m_value = value, Offset::writeBarrier(owner(), bits()); }
    T get() const { return m_value; }
    operator T() const { return m_value; }
    operator JSValue() const requires(std::is_pointer_v<T>) { return visible(); }
    explicit operator bool() const { return !!m_value; }
    bool operator!() const { return !m_value; }
    T operator->() const requires(std::is_pointer_v<T>) { return m_value; }
    const T* operator->() const requires(!std::is_pointer_v<T>) { return &m_value; }
    auto& operator*() const requires(std::is_pointer_v<T>) { return *m_value; }
    bool operator==(JSValue other) const { return visible() == other; }
    template<typename U> bool operator==(U* other) const { return bits() == std::bit_cast<JSValue>(other); }
    template<std::same_as<PyType> U> bool operator==(U* other) const requires(std::same_as<T, JSValue>) { return m_value == other; }
    template<typename U, typename V> bool operator==(const Field<U, V>& other) const { return bits() == other.bits(); }
    JSValue bits() const { return std::bit_cast<JSValue>(m_value); }

private:
    JSValue visible() const
    {
        if constexpr (std::same_as<T, PyType*>)
            return m_value;
        else
            return bits();
    }
    JSCell* owner() { return reinterpret_cast<JSCell*>(reinterpret_cast<uint8_t*>(this) - Offset::get()); }
    T replace(T value)
    {
        T old = std::exchange(m_value, value);
        if constexpr (isCounted)
            Offset::didReplace(owner(), std::bit_cast<JSValue>(old), bits());
        return old;
    }
    T m_value { };
};

// Keeps the memory of a cell, but does not delay its death: caches and pointers back to the owner.
template<typename> struct Unowned;
template<typename Offset> struct UnownedOffset : Offset { static constexpr bool isReference = false; };
template<typename T, typename Offset> struct Field<Unowned<T>, Offset> : Field<T, UnownedOffset<Offset>> {
    using Field<T, UnownedOffset<Offset>>::operator=;
};

// What the reference implementation keeps from its collector.
template<typename> struct Untraversed;
template<typename T, typename Offset> struct Field<Untraversed<T>, Offset> : Field<T, Offset> {
    using Field<T, Offset>::operator=, Field<T, Offset>::operator==;
    bool operator==(const Field& other) const { return this->bits() == other.bits(); }
    static constexpr bool isUntraversed = true;
};

#define PY_PARENS ()
#define PY_EXPAND(...) PY_EXPAND3(PY_EXPAND3(PY_EXPAND3(PY_EXPAND3(__VA_ARGS__))))
#define PY_EXPAND3(...) PY_EXPAND2(PY_EXPAND2(PY_EXPAND2(PY_EXPAND2(__VA_ARGS__))))
#define PY_EXPAND2(...) PY_EXPAND1(PY_EXPAND1(__VA_ARGS__))
#define PY_EXPAND1(...) __VA_ARGS__
#define PY_EACH_FIELD(type, name, ...) \
    struct name##Offset : ::JSC::Py::FieldOffset { static constexpr size_t get() { return __builtin_offsetof(Self, name); } }; \
    ::JSC::Py::Field<type, name##Offset> name; \
    __VA_OPT__(PY_EACH_FIELD_AGAIN PY_PARENS(__VA_ARGS__))
#define PY_EACH_FIELD_AGAIN() PY_EACH_FIELD
#define PY_VISIT_FIELD(type, name, ...) function(cell->name); __VA_OPT__(PY_VISIT_FIELD_AGAIN PY_PARENS(__VA_ARGS__))
#define PY_VISIT_FIELD_AGAIN() PY_VISIT_FIELD

// PY_FIELDS(type, name, type, name, ...): the references the collector visits.
#define PY_FIELDS(firstType, firstName, ...) \
    PY_EXPAND(PY_EACH_FIELD(firstType, firstName, __VA_ARGS__)) \
    static constexpr size_t fieldCount(Self*) { return 1 + (std::ranges::count(std::string_view(#__VA_ARGS__), ',') + 1) / 2; } \
    static WriteBarrier<Unknown>* firstField(Self* cell) { return reinterpret_cast<WriteBarrier<Unknown>*>(&cell->firstName); } \
    static void forEachField(Self* cell, const auto& function) { PY_EXPAND(PY_VISIT_FIELD(firstType, firstName, __VA_ARGS__)) } \
    using FieldOwner = Self;

} // namespace JSC::Py

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END
