/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include <wtf/Function.h>
#include <wtf/Seconds.h>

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
// From such a function. Its thread does not sleep at once afterwards.
void expectNextFunctionSoon();
// A few times what it takes to wake a thread.
constexpr Seconds longestSpin = 50_us;

} // namespace ThreadHelpers

} // namespace JSC
