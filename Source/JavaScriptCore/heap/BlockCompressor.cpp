/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "BlockCompressor.h"

#if OS(LINUX) && !OS(ANDROID) && !ASAN_ENABLED && !defined(BUN_HARDENED) && __has_include(<linux/userfaultfd.h>)

#include "JSCInlines.h"
#include "MarkedBlockInlines.h"
#include <condition_variable>
#include <fcntl.h>
#include <linux/userfaultfd.h>
#include <mutex>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <wtf/HashMap.h>
#include <wtf/PageBlock.h>
#include <wtf/Scope.h>
#include <wtf/UnalignedAccess.h>

// The glibc lanes compile with the headers of Linux 5.4.
#ifndef UFFD_USER_MODE_ONLY
#define UFFD_USER_MODE_ONLY 1
#endif
#ifndef UFFDIO_WRITEPROTECT
struct uffdio_writeprotect {
    uffdio_range range;
    uint64_t mode;
};
#define UFFDIO_WRITEPROTECT _IOWR(UFFDIO, 0x06, uffdio_writeprotect)
#define UFFDIO_WRITEPROTECT_MODE_WP 1ull
#endif

WTF_ALLOW_UNSAFE_BUFFER_USAGE_BEGIN

namespace JSC { namespace BlockCompressor {

namespace {

constexpr size_t blockSize = MarkedBlock::blockSize;
constexpr size_t wordsPerBlock = blockSize / sizeof(uint64_t);

// The cells of a block have one size and mostly one shape, so a word is told by how it differs from the word one cell before it.
//
//     one bit for each word: whether it differs | a Tag of four bits for each that does | the bytes of those tags
class Codec {
public:
    static constexpr size_t sizeOfBitmap = wordsPerBlock / 8;
    // The last word is there because tags' bytes are read and written eight at a time.
    static constexpr size_t maxSize = sizeOfBitmap + wordsPerBlock / 2 + blockSize + sizeof(uint64_t);

    static size_t encode(const uint64_t* words, uintptr_t address, size_t stride, uint8_t* out)
    {
        Codec codec(address);
        std::array<uint8_t, blockSize + sizeof(uint64_t)> bytes;
        uint8_t* nextByte = bytes.data();
        uint8_t* tags = out + sizeOfBitmap;
        size_t count = 0;
        memset(out, 0, sizeOfBitmap + wordsPerBlock / 2);
        for (size_t i = 0; i < wordsPerBlock; ++i) {
            uint64_t word = words[i];
            uint64_t above = i < stride ? 0 : words[i - stride];
            if (word == above)
                continue;
            auto [tag, operand] = codec.choose(word, above, i < 2 * stride ? 0 : words[i - 2 * stride]);
            out[i / 8] |= 1 << i % 8;
            tags[count / 2] |= tag << count % 2 * 4;
            ++count;
            WTF::unalignedStore<uint64_t>(nextByte, operand);
            nextByte += sizeOfOperand[tag];
            codec.remember(word);
        }
        uint8_t* end = std::copy(bytes.data(), nextByte, tags + (count + 1) / 2);
        return end - out + sizeof(uint64_t);
    }

    static void decode(const uint8_t* in, uintptr_t address, size_t stride, uint64_t* words)
    {
        Codec codec(address);
        size_t count = 0;
        for (size_t i = 0; i < sizeOfBitmap; i += sizeof(uint64_t))
            count += std::popcount(WTF::unalignedLoad<uint64_t>(in + i));
        const uint8_t* tags = in + sizeOfBitmap;
        const uint8_t* nextByte = tags + (count + 1) / 2;
        count = 0;
        for (size_t i = 0; i < wordsPerBlock; ++i) {
            uint64_t word = i < stride ? 0 : words[i - stride];
            if (in[i / 8] >> i % 8 & 1) {
                Tag tag = static_cast<Tag>(tags[count / 2] >> count % 2 * 4 & 15);
                ++count;
                unsigned unusedBits = (64 - 8 * sizeOfOperand[tag]) % 64;
                int64_t operand = static_cast<int64_t>(WTF::unalignedLoad<uint64_t>(nextByte) << unusedBits) >> unusedBits;
                nextByte += sizeOfOperand[tag];
                word = codec.apply(tag, operand, word, i < 2 * stride ? 0 : words[i - 2 * stride]);
                codec.remember(word);
            }
            words[i] = word;
        }
    }

private:
    enum Tag : uint8_t { Zero, Undefined, SameStep, Recent, Plus1, Plus2, Plus4, PlusAtoms1, PlusAtoms2, PlusAtoms3, NearPointer2, NearPointer4, Int16, PlusHalves, Raw6, Raw8 };
    static constexpr std::array<uint8_t, 16> sizeOfOperand { 0, 0, 0, 1, 1, 2, 4, 1, 2, 3, 2, 4, 2, 4, 6, 8 };

    explicit Codec(uintptr_t address)
        : m_lastPointer(address)
    {
    }

    static uint8_t hash(uint64_t word) { return word * 0x9e3779b97f4a7c15 >> 56; }
    static bool fits(int64_t value, unsigned bytes) { return static_cast<uint64_t>(value >> (8 * bytes - 1)) + 1 <= 1; }

    ALWAYS_INLINE void remember(uint64_t word)
    {
        m_recent[hash(word)] = word;
        if (word >> 40 == m_lastPointer >> 40)
            m_lastPointer = word;
    }

    ALWAYS_INLINE std::pair<Tag, uint64_t> choose(uint64_t word, uint64_t above, uint64_t twoAbove) const
    {
        if (!word)
            return { Zero, 0 };
        if (word == JSValue::ValueUndefined)
            return { Undefined, 0 };
        if (word - above == above - twoAbove)
            return { SameStep, 0 };
        if (m_recent[hash(word)] == word)
            return { Recent, hash(word) };
        int64_t step = word - above;
        int64_t distance = word - m_lastPointer;
        if (fits(step, 1))
            return { Plus1, step };
        if (!(step & 15) && fits(step >> 4, 2))
            return { fits(step >> 4, 1) ? PlusAtoms1 : PlusAtoms2, step >> 4 };
        if (fits(step, 2))
            return { Plus2, step };
        if (!(distance & 7) && fits(distance >> 3, 2))
            return { NearPointer2, distance >> 3 };
        if (fits(word - JSValue::NumberTag, 2))
            return { Int16, word - JSValue::NumberTag };
        if (!(step & 15) && fits(step >> 4, 3))
            return { PlusAtoms3, step >> 4 };
        if (fits(step, 4))
            return { Plus4, step };
        if (!(distance & 7) && fits(distance >> 3, 4))
            return { NearPointer4, distance >> 3 };
        uint64_t stepOfHighHalf = word - above - static_cast<int16_t>(step);
        if (!static_cast<uint32_t>(stepOfHighHalf) && fits(stepOfHighHalf, 6))
            return { PlusHalves, stepOfHighHalf >> 16 | static_cast<uint16_t>(step) };
        return { fits(word, 6) ? Raw6 : Raw8, word };
    }

    ALWAYS_INLINE uint64_t apply(Tag tag, uint64_t operand, uint64_t above, uint64_t twoAbove) const
    {
        switch (tag) {
        case Zero:
            return 0;
        case Undefined:
            return JSValue::ValueUndefined;
        case SameStep:
            return above + (above - twoAbove);
        case Recent:
            return m_recent[static_cast<uint8_t>(operand)];
        case Plus1:
        case Plus2:
        case Plus4:
            return above + operand;
        case PlusAtoms1:
        case PlusAtoms2:
        case PlusAtoms3:
            return above + (operand << 4);
        case NearPointer2:
        case NearPointer4:
            return m_lastPointer + (operand << 3);
        case Int16:
            return JSValue::NumberTag + operand;
        case PlusHalves:
            return above + (operand >> 16 << 32) + static_cast<int16_t>(operand);
        case Raw6:
        case Raw8:
            return operand;
        }
        RELEASE_ASSERT_NOT_REACHED();
    }

    std::array<uint64_t, 256> m_recent { };
    uint64_t m_lastPointer;
};

class Compressor {
    WTF_MAKE_NONCOPYABLE(Compressor);
    WTF_DEPRECATED_MAKE_FAST_ALLOCATED(Compressor);
public:
    static Compressor* singleton()
    {
        static Compressor* compressor;
        static std::once_flag once;
        std::call_once(once, [] {
            compressor = tryCreate();
        });
        return compressor;
    }

    void add(uintptr_t address, size_t cellSize)
    {
        std::lock_guard locker { m_mutex };
        auto result = m_blocks.add(address, Block { .since = MonotonicTime::now(), .stride = static_cast<uint16_t>(cellSize / sizeof(uint64_t)) });
        RELEASE_ASSERT(result.isNewEntry);
        didBecomeResident(result.iterator->value);
    }

    void remove(uintptr_t address)
    {
        std::unique_lock locker { m_mutex };
        m_didFinishRun.wait(locker, [&] {
            return address - m_run.start >= m_run.len;
        });
        Block block = m_blocks.take(address);
        if (block.compressed)
            restore(address, block);
        if (!block.isRegistered)
            return;
        uffdio_range range { address, blockSize };
        RELEASE_ASSERT(!ioctl(m_descriptor, UFFDIO_UNREGISTER, &range), errno);
        --m_numberOfRegisteredBlocks;
    }

private:
    // A registered block can cost two mappings, and vm.max_map_count is 65530.
    static constexpr size_t maxRegisteredBlocks = 28000;
    // Protecting and dropping pages each interrupt every running thread, so neighbors go together.
    static constexpr size_t maxBlocksInRun = 16;

    struct Block {
        uint8_t* compressed { nullptr };
        MonotonicTime since;
        uint16_t stride { 0 };
        // The delay doubles each time compressing the block was not worth it.
        uint8_t backoff { 0 };
        bool isRegistered { false };
        bool isWriteProtected { false };

        Seconds delay() const { return Seconds::fromMilliseconds(Options::blockCompressionDelayMS()) * (1 << backoff); }
        MonotonicTime due() const { return compressed ? MonotonicTime::infinity() : since + delay(); }
        void backOff() { backoff = std::min<int>(backoff + 1, 3); }
    };

    explicit Compressor(int descriptor)
        : m_descriptor(descriptor)
    {
    }

    static Compressor* tryCreate()
    {
        // A seccomp filter may end the process for a call that it does not know.
        if (blockSize % pageSize() || prctl(PR_GET_SECCOMP))
            return nullptr;
        int descriptor = syscall(SYS_userfaultfd, O_CLOEXEC | UFFD_USER_MODE_ONLY);
        if (descriptor < 0)
            return nullptr;
        uffdio_api api { UFFD_API, UFFD_FEATURE_PAGEFAULT_FLAG_WP, 0 };
        if (ioctl(descriptor, UFFDIO_API, &api)) {
            close(descriptor);
            return nullptr;
        }
        auto* compressor = new Compressor(descriptor);
        return compressor->tryStart<&Compressor::serveFaults>("JSCDecompressor") && compressor->tryStart<&Compressor::compressDueBlocks>("JSCCompressor") ? compressor : nullptr;
    }

    // With every signal blocked: a handler that read a cell on one of these threads would wait for itself.
    template<void (Compressor::*function)()>
    bool tryStart(const char* name)
    {
        sigset_t all, before;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &before);
        pthread_t thread;
        int error = pthread_create(&thread, nullptr, [](void* compressor) -> void* {
            (static_cast<Compressor*>(compressor)->*function)();
            return nullptr;
        }, this);
        pthread_sigmask(SIG_SETMASK, &before, nullptr);
        if (!error)
            pthread_setname_np(thread, name);
        return !error;
    }

    void didBecomeResident(Block& block)
    {
        block.since = MonotonicTime::now();
        if (block.due() >= m_nextScan)
            return;
        m_nextScan = block.due();
        m_didChangeNextScan.notify_one();
    }

    void setWriteProtected(uffdio_range range, bool isProtected)
    {
        uffdio_writeprotect request { range, isProtected ? UFFDIO_WRITEPROTECT_MODE_WP : 0 };
        RELEASE_ASSERT(!ioctl(m_descriptor, UFFDIO_WRITEPROTECT, &request), errno);
    }

    void giveUpCompressing(uintptr_t address, Block& block)
    {
        setWriteProtected({ address, blockSize }, false);
        block.isWriteProtected = false;
        block.backOff();
        didBecomeResident(block);
    }

    void restore(uintptr_t address, Block& block)
    {
        Codec::decode(block.compressed, address, block.stride, m_decoded.data());
        for (size_t done = 0; done < blockSize;) {
            uffdio_copy request { address + done, std::bit_cast<uintptr_t>(m_decoded.data()) + done, blockSize - done, 0, 0 };
            RELEASE_ASSERT(!ioctl(m_descriptor, UFFDIO_COPY, &request) || errno == EAGAIN || errno == EEXIST, errno);
            // A page is still there if madvise() failed halfway.
            done += request.copy == -EEXIST ? pageSize() : std::max<int64_t>(request.copy, 0);
        }
        fastFree(std::exchange(block.compressed, nullptr));
    }

    [[noreturn]] void serveFaults()
    {
        for (;;) {
            uffd_msg message;
            if (read(m_descriptor, &message, sizeof(message)) < 0) {
                RELEASE_ASSERT(errno == EINTR || errno == EAGAIN, errno);
                continue;
            }
            uintptr_t address = message.arg.pagefault.address & MarkedBlock::blockMask;
            std::lock_guard locker { m_mutex };
            auto found = m_blocks.find(address);
            if (found != m_blocks.end() && found->value.compressed) {
                Block& block = found->value;
                restore(address, block);
                if (MonotonicTime::now() - block.since < block.delay())
                    block.backOff();
                else
                    block.backoff /= 2;
                didBecomeResident(block);
                continue;
            }
            if (found != m_blocks.end() && found->value.isWriteProtected)
                giveUpCompressing(address, found->value);
            // A page that the sweeper decommitted. The request fails if the page is there, or is no longer ours.
            uffdio_zeropage request { { message.arg.pagefault.address, pageSize() }, 0, 0 };
            if (ioctl(m_descriptor, UFFDIO_ZEROPAGE, &request))
                ioctl(m_descriptor, UFFDIO_WAKE, &request.range);
        }
    }

    void compressDueBlocks()
    {
        while (!m_wasRefused) {
            Vector<uintptr_t> due = waitForDueBlocks();
            std::ranges::sort(due);
            for (size_t i = 0; i < due.size() && !m_wasRefused;)
                i += std::max<size_t>(compressRun(due[i]), 1);
            WTF::releaseFastMallocFreeMemoryForIdleThread();
            WTF::sleep(Block { }.delay() / 2);
        }
    }

    Vector<uintptr_t> waitForDueBlocks()
    {
        std::unique_lock locker { m_mutex };
        MonotonicTime now;
        while ((now = MonotonicTime::now()) < m_nextScan)
            m_didChangeNextScan.wait_for(locker, std::chrono::duration<double>(std::min(m_nextScan - now, 1_h).seconds()));
        m_nextScan = MonotonicTime::infinity();
        Vector<uintptr_t> due;
        for (auto& [address, block] : m_blocks) {
            if (block.due() <= now)
                due.append(address);
            else
                m_nextScan = std::min(m_nextScan, block.due());
        }
        return due;
    }

    // Takes the blocks from `start` on while they are due, and returns how many.
    size_t compressRun(uintptr_t start)
    {
        auto addressAt = [&](size_t index) {
            return start + index * blockSize;
        };
        auto blockAt = [&](size_t index) -> Block& {
            return m_blocks.find(addressAt(index))->value;
        };

        std::unique_lock locker { m_mutex };
        MonotonicTime now = MonotonicTime::now();
        Vector<uint16_t, maxBlocksInRun> strides;
        size_t unregistered = 0;
        for (size_t i = 0; i < maxBlocksInRun && m_blocks.contains(addressAt(i)) && blockAt(i).due() <= now; ++i) {
            if (!blockAt(i).isRegistered && m_numberOfRegisteredBlocks + unregistered == maxRegisteredBlocks)
                break;
            unregistered += !blockAt(i).isRegistered;
            strides.append(blockAt(i).stride);
        }
        size_t count = strides.size();
        if (!count)
            return 0;
        uffdio_range run { start, count * blockSize };
        m_run = run;
        auto finishRun = makeScopeExit([&] {
            m_run = { };
            m_didFinishRun.notify_all();
        });
        locker.unlock();

        // Only a page that is mapped can be protected.
        for (size_t offset = 0; offset < run.len; offset += pageSize())
            *std::bit_cast<volatile uint8_t*>(start + offset);
        uffdio_register request { run, UFFDIO_REGISTER_MODE_MISSING | UFFDIO_REGISTER_MODE_WP, 0 };
        m_wasRefused = unregistered && ioctl(m_descriptor, UFFDIO_REGISTER, &request);

        locker.lock();
        m_numberOfRegisteredBlocks += unregistered;
        for (size_t i = 0; i < count; ++i) {
            // A request that failed may have registered a part.
            blockAt(i).isRegistered = true;
            blockAt(i).isWriteProtected = !m_wasRefused;
        }
        if (m_wasRefused)
            return count;
        setWriteProtected(run, true);
        locker.unlock();

        std::array<uint8_t*, maxBlocksInRun> compressed { };
        for (size_t i = 0; i < count; ++i) {
            std::array<uint8_t, Codec::maxSize> buffer;
            size_t size = Codec::encode(std::bit_cast<const uint64_t*>(addressAt(i)), addressAt(i), strides[i], buffer.data());
            if (size <= blockSize * 3 / 4 && tryFastMalloc(size).getValue(compressed[i]))
                memcpy(compressed[i], buffer.data(), size);
        }

        locker.lock();
        for (size_t i = 0; i < count; ++i) {
            Block& block = blockAt(i);
            if (!block.isWriteProtected)
                fastFree(std::exchange(compressed[i], nullptr));
            else if (!compressed[i])
                giveUpCompressing(addressAt(i), block);
            else {
                block.isWriteProtected = false;
                block.compressed = compressed[i];
                block.since = now;
            }
        }
        for (size_t i = 0; i < count; ++i) {
            size_t first = i;
            while (i < count && compressed[i])
                ++i;
            if (i == first || !madvise(std::bit_cast<void*>(addressAt(first)), (i - first) * blockSize, MADV_DONTNEED))
                continue;
            m_wasRefused = true;
            for (size_t j = first; j < i; ++j) {
                restore(addressAt(j), blockAt(j));
                giveUpCompressing(addressAt(j), blockAt(j));
            }
        }
        return count;
    }

    const int m_descriptor;
    // Not a WTF::Lock: ParkingLot reads the lock in a block's header, and so may stop in a fault, with one of its buckets locked.
    std::mutex m_mutex;
    std::condition_variable m_didChangeNextScan;
    std::condition_variable m_didFinishRun;
    HashMap<uintptr_t, Block> m_blocks;
    // What compressRun() reads without the mutex.
    uffdio_range m_run { };
    MonotonicTime m_nextScan { MonotonicTime::infinity() };
    size_t m_numberOfRegisteredBlocks { 0 };
    // The process has too many mappings, or locked memory. Nothing more is compressed.
    bool m_wasRefused { false };
    std::array<uint64_t, wordsPerBlock> m_decoded;
};

Compressor* compressorFor(MarkedBlock::Handle& handle)
{
    JSC::Heap& heap = *handle.heap();
    Subspace* subspace = handle.subspace();
    bool isHiddenFromKernel = subspace == &heap.cellSpace || subspace == &heap.auxiliarySpace || subspace == &heap.immutableButterflyAuxiliarySpace
        || subspace == &heap.stringSpace || subspace == &heap.ropeStringSpace || subspace == &heap.arraySpace;
    return isHiddenFromKernel ? Compressor::singleton() : nullptr;
}

} // anonymous namespace

void didAddToDirectory(MarkedBlock::Handle& handle)
{
    if (Compressor* compressor = compressorFor(handle))
        compressor->add(std::bit_cast<uintptr_t>(&handle.block()), handle.cellSize());
}

void willRemoveFromDirectory(MarkedBlock::Handle& handle)
{
    if (Compressor* compressor = compressorFor(handle))
        compressor->remove(std::bit_cast<uintptr_t>(&handle.block()));
}

} } // namespace JSC::BlockCompressor

WTF_ALLOW_UNSAFE_BUFFER_USAGE_END

#else

namespace JSC { namespace BlockCompressor {

void didAddToDirectory(MarkedBlock::Handle&) { }
void willRemoveFromDirectory(MarkedBlock::Handle&) { }

} } // namespace JSC::BlockCompressor

#endif
