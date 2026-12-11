/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Function.h>

namespace JSC {

class ThreadMailbox;

// Native threads without a VM, which block in place of a Thread that shares its carrier.
namespace ThreadHelpers {

// Rings once when the descriptor can be read.
bool tryWatch(int descriptor, ThreadMailbox&);
bool tryWatch(int descriptor, Function<void()>&&);
void stopWatching(int descriptor);
// It never waits for another function.
enum class Stack : bool { Small, AsOfThread };
bool tryRun(Function<void()>&&, Stack = Stack::Small);

} // namespace ThreadHelpers

} // namespace JSC
