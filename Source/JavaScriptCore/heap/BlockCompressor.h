/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "MarkedBlock.h"

namespace JSC {

// Keeps the blocks that nothing touches in compressed form (Options::blockCompressionDelayMS(), Linux only).
//
// A thread compresses each block some time after it became resident and gives its pages back. The next access, by any thread,
// stops in userfaultfd until a second thread has put the contents back. Nothing else in the engine can tell.
// A system call can: it fails with EFAULT. So only blocks whose bytes are never handed to the kernel take part.
namespace BlockCompressor {

void didAddToDirectory(MarkedBlock::Handle&);
void willRemoveFromDirectory(MarkedBlock::Handle&);

} // namespace BlockCompressor

} // namespace JSC
