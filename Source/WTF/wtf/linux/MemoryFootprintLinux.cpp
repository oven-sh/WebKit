/*
 * Copyright (C) 2017 Yusuke Suzuki <utatane.tea@gmail.com>.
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
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

#include "config.h"
#include <wtf/MemoryFootprint.h>

#include <array>
#include <fcntl.h>
#include <mutex>
#include <optional>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wtf/ASCIICType.h>
#include <wtf/PageBlock.h>
#include <wtf/StdLibExtras.h>
#include <wtf/linux/CurrentProcessMemoryStatus.h>
#include <wtf/text/ParsingUtilities.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace WTF {

// The garbage collector asks for the footprint many times a second while a program allocates, so /proc/self/statm
// stays open and each question is a single read.
class OpenStatm {
public:
    static const OpenStatm& singleton()
    {
        static OpenStatm statm;
        static std::once_flag onceFlag;
        std::call_once(onceFlag, [] {
            statm.open();
            // The file stays that of the process that opened it, so a child of fork() would read the footprint of
            // its parent. The number may belong to another file by now, and that one is the child's to keep.
            pthread_atfork(nullptr, nullptr, [] {
                if (statm.isStillOpen())
                    close(statm.m_descriptor);
                statm.m_descriptor = -1;
            });
        });
        return statm;
    }

    std::optional<size_t> residentSize() const
    {
        if (!isStillOpen())
            return std::nullopt;

        std::array<char, 256> buffer;
        ssize_t length = pread(m_descriptor, buffer.data(), buffer.size(), 0);
        if (length <= 0)
            return std::nullopt;

        // The first field is the size of the address space and the second is the resident set, both in pages.
        auto contents = spanReinterpretCast<const Latin1Character>(std::span<const char> { buffer }.first(static_cast<size_t>(length)));
        skipWhile<isASCIIDigit>(contents);
        if (auto pages = parseIntegerAllowingTrailingJunk<size_t>(contents))
            return *pages * pageSize();
        return std::nullopt;
    }

private:
    void open()
    {
        int descriptor = ::open("/proc/self/statm", O_RDONLY | O_CLOEXEC);
        if (descriptor >= 0 && descriptor <= STDERR_FILENO) {
            // The program was started without its standard streams. Leave their numbers free.
            int duplicate = fcntl(descriptor, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            close(descriptor);
            descriptor = duplicate;
        }
        if (descriptor < 0)
            return;
        struct stat status;
        if (fstat(descriptor, &status)) {
            close(descriptor);
            return;
        }
        m_device = status.st_dev;
        m_inode = status.st_ino;
        m_descriptor = descriptor;
    }

    // A program may close every descriptor it finds, for example to become a daemon, and then open another file
    // under the same number.
    bool isStillOpen() const
    {
        struct stat status;
        return m_descriptor >= 0 && !fstat(m_descriptor, &status) && status.st_dev == m_device && status.st_ino == m_inode;
    }

    int m_descriptor { -1 };
    dev_t m_device { 0 };
    ino_t m_inode { 0 };
};

size_t memoryFootprint()
{
    if (auto residentSize = OpenStatm::singleton().residentSize())
        return *residentSize;

    ProcessMemoryStatus memoryStatus;
    currentProcessMemoryStatus(memoryStatus);
    return memoryStatus.resident;
}

} // namespace WTF
