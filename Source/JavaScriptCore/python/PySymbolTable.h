#pragma once

#include "PyAST.h"
#include <wtf/SegmentedVector.h>

namespace JSC::Py {

// Interned name -> int, in insertion order.
class NameMap {
public:
    struct Entry {
        JSString* name;
        int value;
    };

    int* find(JSString* name)
    {
        if (m_entries.size() <= linearLimit) {
            for (auto& entry : m_entries) {
                if (entry.name == name)
                    return &entry.value;
            }
            return nullptr;
        }
        if (m_index.isEmpty()) {
            for (unsigned i = 0; i < m_entries.size(); ++i)
                m_index.add(m_entries[i].name, i);
        }
        auto iterator = m_index.find(name);
        return iterator == m_index.end() ? nullptr : &m_entries[iterator->value].value;
    }
    bool contains(JSString* name) { return find(name); }
    int get(JSString* name, int otherwise = 0)
    {
        int* value = find(name);
        return value ? *value : otherwise;
    }
    int& add(JSString* name, int initial = 0)
    {
        if (int* value = find(name))
            return *value;
        if (!m_index.isEmpty())
            m_index.add(name, m_entries.size());
        m_entries.append({ name, initial });
        return m_entries.last().value;
    }
    int indexOf(JSString* name) { return add(name, size()); }
    void addAll(const NameMap& other)
    {
        for (auto& entry : other.m_entries)
            add(entry.name, entry.value);
    }
    bool remove(JSString* name)
    {
        if (!contains(name))
            return false;
        m_entries.removeFirstMatching([&](auto& entry) { return entry.name == name; });
        m_index.clear();
        return true;
    }
    int size() const { return m_entries.size(); }
    bool isEmpty() const { return m_entries.isEmpty(); }
    Entry* begin() { return m_entries.begin(); }
    Entry* end() { return m_entries.end(); }

private:
    static constexpr size_t linearLimit = 12;
    Vector<Entry, 6> m_entries;
    UncheckedKeyHashMap<JSString*, unsigned> m_index;
};

enum SymbolFlag {
    DefGlobal = 1,
    DefLocal = 2,
    DefParam = 4,
    DefNonlocal = 8,
    Use = 16,
    DefFreeClass = 64,
    DefImport = 128,
    DefAnnotated = 256,
    DefComprehensionIterator = 512,
    DefTypeParam = 1024,
    DefComprehensionCell = 2048,
    DefBound = DefLocal | DefParam | DefImport,
};
enum Scope { Unresolved, Local, GlobalExplicit, GlobalImplicit, Free, Cell };
constexpr int scopeOffset = 12;
constexpr int scopeMask = 15;
inline Scope scopeOf(int symbol) { return static_cast<Scope>((symbol >> scopeOffset) & scopeMask); }

struct Block {
    enum Type : uint8_t { Function, Class, Module, Annotation, TypeAlias, TypeParameters, TypeVariable };

    bool isFunctionLike() const { return type != Class && type != Module; }
    Scope scope(JSString* symbol) { return scopeOf(symbols.get(symbol)); }

    const void* key;
    JSString* name;
    Type type;
    AST::Location location;
    NameMap symbols { };
    Vector<JSString*> varnames { };
    Vector<Block*> children { };
    Vector<std::pair<JSString*, AST::Location>> directives { };
    NameMap* mangledNames { nullptr };
    JSString* functionName { nullptr };
    Block* annotationBlock { nullptr };
    const char* scopeInfo { nullptr };
    const char* comprehension { nullptr };
    int comprehensionIterableDepth { 0 };
    bool nested { false };
    bool generator { false };
    bool coroutine { false };
    bool annotationsUsed { false };
    bool varargs { false };
    bool varkeywords { false };
    bool needsClassClosure { false };
    bool needsClassDict { false };
    bool inlined { false };
    bool inComprehensionTarget { false };
    bool canSeeClassScope { false };
    bool hasDocstring { false };
    bool method { false };
    bool hasConditionalAnnotations { false };
    bool inConditionalBlock { false };
    bool inTryBlock { false };
    bool inUnevaluatedAnnotation { false };
};

struct FutureFeatures {
    int flags { 0 };
    AST::Location location { -1, -1, -1, -1 };
};
std::optional<FutureFeatures> futureFeatures(AST::Root*, JSValue filename);

struct SymbolTable {
    bool build(AST::Root*, AST::Arena&, JSValue filename, const FutureFeatures&);
    Block* lookup(const void* key) { return blocksByKey.get(key); }

    Block* top { nullptr };
    SegmentedVector<Block, 16> blocks;
    SegmentedVector<NameMap, 4> mangledNameSets;
    UncheckedKeyHashMap<const void*, Block*> blocksByKey;
};

inline const void* secondKey(const void* key) { return static_cast<const uint8_t*>(key) + 1; }
JSString* maybeMangle(AST::Arena&, JSString* privateName, Block*, JSString* name);
Failure raiseSyntaxError(JSString* message, JSValue filename, const AST::Location&);

} // namespace JSC::Py
