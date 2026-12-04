#pragma once

#include "Py.h"

namespace JSC::Py::AST {

struct Location {
    int lineno;
    int col_offset;
    int end_lineno;
    int end_col_offset;
    friend bool operator==(const Location&, const Location&) = default;
};

struct SeqData {
    size_t size;
    void** items() { return reinterpret_cast<void**>(this + 1); }
    std::span<void*> span() { return { items(), size }; }
};

// Null is the empty sequence.
template<typename T>
class Seq {
public:
    static_assert(sizeof(T) == sizeof(void*));
    Seq() = default;
    Seq(SeqData* data) : m_data(data) { }
    Seq(std::nullptr_t) : m_data(nullptr) { }
    ssize size() const { return m_data ? m_data->size : 0; }
    bool isEmpty() const { return !size(); }
    T* begin() const { return m_data ? reinterpret_cast<T*>(m_data->items()) : nullptr; }
    T* end() const { return begin() + size(); }
    T& operator[](ssize i) const { ASSERT(i >= 0 && i < size()); return begin()[i]; }
    T& last() const { return (*this)[size() - 1]; }
    SeqData* data() const { return m_data; }

private:
    SeqData* m_data;
};

class Arena {
    WTF_MAKE_NONCOPYABLE(Arena);
    WTF_FORBID_HEAP_ALLOCATION;
public:
    Arena() = default;
    ~Arena()
    {
        for (void* chunk : m_chunks)
            fastFree(chunk);
    }

    void* allocateBytes(size_t size)
    {
        size = roundUpToMultipleOf<8>(size);
        if (static_cast<size_t>(m_end - m_cursor) < size) [[unlikely]]
            grow(size);
        return std::exchange(m_cursor, m_cursor + size);
    }
    template<typename T> T* allocate()
    {
        static_assert(std::is_trivially_destructible_v<T>);
        return static_cast<T*>(allocateBytes(sizeof(T)));
    }
    template<typename T> T* make(T&& value) { return new (allocate<T>()) T(WTF::move(value)); }
    SeqData* sequence(size_t size)
    {
        auto* result = static_cast<SeqData*>(allocateBytes(sizeof(SeqData) + size * sizeof(void*)));
        result->size = size;
        return result;
    }
    template<typename T> SeqData* sequence(std::span<T> items)
    {
        static_assert(sizeof(T) == sizeof(void*));
        auto* result = sequence(items.size());
        if (!items.empty())
            memcpy(static_cast<void*>(result->items()), items.data(), items.size_bytes());
        return result;
    }

    // Every cell stored in the arena goes through here.
    JSValue keep(JSValue value)
    {
        if (value && value.isCell())
            m_roots.appendWithCrashOnOverflow(value);
        return value;
    }
    template<typename T> T* keep(T* cell)
    {
        if (cell)
            m_roots.appendWithCrashOnOverflow(cell);
        return cell;
    }

private:
    void grow(size_t size)
    {
        size_t chunkSize = std::max<size_t>(size, std::min<size_t>(4 * KB << m_chunks.size(), 256 * KB));
        m_cursor = static_cast<uint8_t*>(fastMalloc(chunkSize));
        m_end = m_cursor + chunkSize;
        m_chunks.append(m_cursor);
    }

    uint8_t* m_cursor { nullptr };
    uint8_t* m_end { nullptr };
    Vector<void*, 8> m_chunks;
    MarkedArgumentBuffer m_roots;
};

} // namespace JSC::Py::AST

#include "PyASTNodes.h"

namespace JSC::Py::AST {

inline const NodeInfo& infoOf(Node* node) { return nodeInfos[static_cast<unsigned>(node->kind)]; }
template<typename T> T& fieldOf(Node* node, const FieldInfo& field) { return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(node) + field.offset); }

// In field order, until the function returns false.
bool forEachChild(Node* node, const auto& function)
{
    for (auto& field : infoOf(node).fields) {
        if (!field.isNode)
            continue;
        if (!field.isSequence) {
            if (Node* child = fieldOf<Node*>(node, field); child && !function(child))
                return false;
            continue;
        }
        for (Node* child : fieldOf<Seq<Node*>>(node, field)) {
            if (child && !function(child))
                return false;
        }
    }
    return true;
}

inline JSString* docString(Seq<Stmt*> body)
{
    if (body.isEmpty() || !body[0]->is<ExprStmt>())
        return nullptr;
    auto* constant = body[0]->as<ExprStmt>().value->tryAs<Constant>();
    return constant && constant->value.isString() ? asString(constant->value) : nullptr;
}

// The async and star variants have the layout of the plain ones.
template<typename T> T& viewAs(Node* node) { return *static_cast<T*>(node); }

bool preprocess(Root*, Arena&, JSValue filename, int optimize, int futureFeatures, bool syntaxCheckOnly, bool enableWarnings, JSValue module);
PyCode* compile(Root*, Arena&, JSValue filename, int& flags, int optimize, JSValue module, PyTuple* stages = nullptr);
Truth isNode(JSValue);
bool validate(Root*);
JSString* unparse(Expr*);
JSValue toObject(Root*);
Root* fromObject(JSValue, Arena&, char mode);

} // namespace JSC::Py::AST
