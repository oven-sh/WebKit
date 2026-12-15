#pragma once

#include <atomic>
#include <span>
#include <wtf/Atomics.h>
#include <wtf/Noncopyable.h>
#include <wtf/StdLibExtras.h>
#include <wtf/text/StringView.h>

namespace JSC {

class JSString;
class RegExp;

namespace Yarr {

class LinearFallbackClient;

struct LinearFallbackClientDeleter {
    void operator()(LinearFallbackClient*) const;
};

// The last argument of the machine code of a pattern.
class MatchingContext {
    WTF_MAKE_NONCOPYABLE(MatchingContext);
public:
    static constexpr ptrdiff_t offsetOfStackLimit() { return OBJECT_OFFSETOF(MatchingContext, m_stackLimit); }
    static constexpr ptrdiff_t offsetOfFreeList() { return OBJECT_OFFSETOF(MatchingContext, m_freeList); }

    void setStackLimit(void* limit) { m_stackLimit = limit; }

protected:
    MatchingContext() = default;

    std::atomic<RegExp*> m_regExp { nullptr };
    void* m_stackLimit { nullptr };
    void* m_freeList { nullptr };
    const void* m_characters { nullptr };
};

// The match that a thread is in, for whoever stops the thread and looks: LinearFallback and SamplingProfiler.
class RunningMatch final : public MatchingContext {
public:
    enum class Goal : bool { Bounds, Captures };

    RunningMatch() = default;

    // That of the current thread for MatchFrom::CompilerThread.
    JS_EXPORT_PRIVATE static RunningMatch& outsideVM();

    // What the subjects of the next matches may be a part of, until the next collection. It saves copying them.
    void setString(JSString* string) { m_string = string; }
    JSString* string() const { return m_string; }

    // Until end(), nothing but the machine code of the pattern may run: a sample can allocate.
    template<typename CharacterType>
    ALWAYS_INLINE void beginInMachineCode(RegExp* regExp, std::span<const CharacterType> subject, unsigned start, Goal goal)
    {
        begin(regExp, subject.data(), subject.size(), isInMachineCodeFlag | (sizeof(CharacterType) == 1 ? is8BitFlag : 0), start, goal);
    }

    ALWAYS_INLINE void beginInInterpreter(RegExp* regExp, StringView subject, unsigned start, Goal goal)
    {
        begin(regExp, subject.rawCharacters(), subject.length(), subject.is8Bit() ? is8BitFlag : 0, start, goal);
    }

    // For beginNext(), with Goal::Captures.
    ALWAYS_INLINE void prepareForMachineCode(StringView subject)
    {
        ASSERT(!regExp() && !isNoticed());
        m_characters = subject.rawCharacters();
        m_length = subject.length();
        m_kind = isInMachineCodeFlag | (subject.is8Bit() ? is8BitFlag : 0);
    }

    // Like the last, from another position.
    ALWAYS_INLINE void beginNext(RegExp* regExp, unsigned start)
    {
        m_start = start;
        announce(regExp);
    }

    // The same match, after its machine code has failed.
    ALWAYS_INLINE void resumeInInterpreter(RegExp* regExp)
    {
        m_kind &= ~isInMachineCodeFlag;
        announce(regExp);
    }

    // If true, what the engine has returned means nothing until LinearFallback::finish() has been asked.
    [[nodiscard]] ALWAYS_INLINE bool end()
    {
        announce(nullptr);
        return isNoticed();
    }

    // Also true if the result is neither a position nor "no match".
    [[nodiscard]] ALWAYS_INLINE bool end(int resultOfMachineCode)
    {
        announce(nullptr);
        return resultOfMachineCode <= m_greatestUnfinishedResult;
    }

    // To announce a match would cost a stub of compiled code time. While it runs a flat program it only tells where its frame is, and a sample does the rest.
    uintptr_t framePointerOfStub() const { return m_framePointerOfStub; }
    static constexpr ptrdiff_t offsetOfFramePointerOfStub() { return OBJECT_OFFSETOF(RunningMatch, m_framePointerOfStub); }
    static constexpr ptrdiff_t offsetOfRegExp() { return OBJECT_OFFSETOF(RunningMatch, m_regExp); }

    // Null between matches. The rest stays as it was.
    RegExp* regExp() const { return m_regExp.load(std::memory_order_relaxed); }
    StringView subject() const { return { m_characters, m_length, !!(m_kind & is8BitFlag) }; }
    unsigned start() const { return m_start; }
    Goal goal() const { return m_kind & needsOnlyBoundsFlag ? Goal::Bounds : Goal::Captures; }
    bool isInMachineCode() const { return m_kind & isInMachineCodeFlag; }

    bool isNoticed() const { return m_greatestUnfinishedResult >= 0; }
    void setIsNoticed(bool isNoticed) { m_greatestUnfinishedResult = isNoticed ? std::numeric_limits<int>::max() : greatestError; }

private:
    static constexpr int greatestError = -2; // JSRegExpResult::JITCodeFailure
    static constexpr uint8_t is8BitFlag = 1 << 0;
    static constexpr uint8_t needsOnlyBoundsFlag = 1 << 1;
    static constexpr uint8_t isInMachineCodeFlag = 1 << 2;

    ALWAYS_INLINE void begin(RegExp* regExp, const void* characters, unsigned length, uint8_t kind, unsigned start, Goal goal)
    {
        ASSERT(!this->regExp() && (!isNoticed() || (isInMachineCode() && characters == m_characters && start == m_start)));
        m_characters = characters;
        m_length = length;
        m_kind = kind | (goal == Goal::Bounds ? needsOnlyBoundsFlag : 0);
        beginNext(regExp, start);
    }

    ALWAYS_INLINE void announce(RegExp* regExp)
    {
        WTF::compilerFence();
        m_regExp.store(regExp, std::memory_order_relaxed);
        WTF::compilerFence();
    }

    JSString* m_string { nullptr };
    unsigned m_length { 0 };
    unsigned m_start { 0 };
    uint8_t m_kind { 0 };
    int m_greatestUnfinishedResult { greatestError };
    uintptr_t m_framePointerOfStub { 0 };
};

} } // namespace JSC::Yarr
