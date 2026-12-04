#pragma once

#include "PyCode.h"
#include <map>

namespace JSC::Py {

// A signal handler brings its own memory.
struct MallocOfInspector : FastMalloc {
    static void* malloc(size_t size) { return arena.data() ? consumeSpan(arena, roundUpToMultipleOf<16>(size)).data() : fastMalloc(size); }
    static void* realloc(void* memory, size_t size) { return arena.data() ? memmove(malloc(size), memory, size) : fastRealloc(memory, size); }
    static void free(void* memory) { arena.data() ? void() : fastFree(memory); }
    static inline constinit thread_local std::span<uint8_t> arena;
};
template<typename T> struct AllocatorOfInspector {
    using value_type = T;
    AllocatorOfInspector() = default;
    template<typename U> AllocatorOfInspector(const AllocatorOfInspector<U>&) { }
    T* allocate(size_t count) { return static_cast<T*>(MallocOfInspector::malloc(count * sizeof(T))); }
    void deallocate(T* memory, size_t) { MallocOfInspector::free(memory); }
    friend bool operator==(AllocatorOfInspector, AllocatorOfInspector) = default;
};
template<typename T, size_t capacity = 0> using Copies = Vector<T, capacity, CrashOnOverflow, 16, MallocOfInspector>;
template<typename K, typename V> using Findings = std::map<K, V, std::less<K>, AllocatorOfInspector<std::pair<const K, V>>>;

// A process whose memory is read. What cannot be read is zero, and the first failure is remembered.
struct Process {
    void copy(const void* from, std::span<uint8_t>);
    template<typename T> T read(const void* address)
    {
        std::array<uint8_t, sizeof(T)> bytes;
        return copy(address, bytes), std::bit_cast<T>(bytes);
    }
    void operator()(const auto&&) = delete;
    template<typename T> auto operator()(const T& field)
    {
        if constexpr (requires { field.ptr(); })
            return read<decltype(field.ptr())>(&field);
        else if constexpr (requires { field.get(); })
            return read<decltype(field.get())>(&field);
        else if constexpr (requires { field.load(); })
            return read<decltype(field.load())>(&field);
        else
            return read<T>(&field);
    }
    template<typename T> Copies<T> items(const T* start, size_t count)
    {
        Copies<T> result(isPlausible(count < MB) * count);
        return copy(start, asMutableByteSpan(result.mutableSpan())), result;
    }
    template<typename V> std::span<const typename V::ValueType> spanOf(const V& vector)
    {
        return { read<typename V::ValueType*>(reinterpret_cast<const char*>(&vector) + V::dataMemoryOffset()), read<unsigned>(reinterpret_cast<const char*>(&vector) + V::sizeMemoryOffset()) };
    }
    template<typename T> Copies<T> items(const Vector<T>& vector) { return items(spanOf(vector).data(), spanOf(vector).size()); }
    bool isPlausible(bool condition) { return error = error ?: condition ? 0 : corrupted, condition; }
    JSType typeOf(JSValue value) { return value && value.isCell() ? read<JSType>(std::bit_cast<char*>(value.asCell()) + JSCell::typeInfoTypeOffset()) : CellType; }

    static constexpr int corrupted = -1;
    static constexpr size_t pageSize = 4 * KB;
    int pid { 0 }, error { 0 };
    uintptr_t handle { 0 }, unreadable { 0 };
    Findings<uintptr_t, std::pair<unsigned, bool>> pages;
    Copies<std::array<uint8_t, pageSize>> contents;
    uint64_t readCount { 0 }, byteCount { 0 };
};

struct RemoteLock {
    friend bool operator==(const RemoteLock&, const RemoteLock&) = default;
    uint64_t switchCount, lastHolder;
    bool isHeld;
};
RemoteLock lockOf(Process&, Runtime*);
int64_t holderOfLock(Runtime&);
struct RemoteThread {
    uint64_t nativeID, serialNumber, ident;
    ThreadState* state;
    CallFrame* topCallFrame;
    EntryFrame* topEntryFrame;
    bool isRunning, holdsLock, wantsLock, isMain, hasException;
};
std::optional<Copies<RemoteThread>> threadsOf(Process&, Runtime*, bool wantsOnlyStacks = false); // Unless they are changing places.
struct RemoteTask {
    JSValue coroutine, name, awaitedBy;
    PyTask* next;
    uint64_t creator;
};
RemoteTask taskAt(Process&, PyTask*);
const ClassInfo* classOfTasks();
PyGenerator* generatorOfAwaitable(Process&, JSCell*);
const ClassInfo* classOfAwaitables();

inline void appendVarint(Vector<uint8_t>& bytes, uint64_t value)
{
    for (; value >= 0x80; value >>= 7)
        bytes.append(value | 0x80);
    bytes.append(value);
}
inline void appendSignedVarint(Vector<uint8_t>& bytes, int32_t value) { appendVarint(bytes, static_cast<uint32_t>(value) << 1 ^ static_cast<uint32_t>(value >> 31)); }

void whileRegistered(Runtime*, const ScopedLambda<void()>&);
void publishInterpreters(const Vector<Runtime*>&);
void runScriptOfDebugger();
bool isStopForInspection(int pid, int signalAndEvent);

} // namespace JSC::Py
