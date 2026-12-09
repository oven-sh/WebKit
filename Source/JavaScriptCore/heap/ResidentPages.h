/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

#if ENABLE(AOT) && OS(LINUX) && !OS(ANDROID) && !ASAN_ENABLED && __has_include(<linux/userfaultfd.h>)
#define HAVE_USERFAULTFD 1
#endif

namespace JSC::ResidentPages {

// Resident bytes that no file backs. Zero where it is not known.
size_t anonymousSize();

// Unmaps the read-only pages of the executable and its libraries, and has each come back alone when it is touched, in place of the
// 64 KB or the whole folio around it. The pages stay in the page cache: this lowers the resident size, and frees no memory by itself.
void unmapCleanFilePages();
// The code of a compiled program has a mapping that the loader does not know of. It is never unmapped or written to.
void setCodeOfProgram(std::span<const uint8_t>);

#if HAVE(USERFAULTFD)
// Negative where the kernel refuses, and under any seccomp filter.
int openUserFaultDescriptor(uint64_t features);
// Below vm.max_map_count. Zero where it is not known.
size_t numberOfMappingsLeft();
#endif

} // namespace JSC::ResidentPages
