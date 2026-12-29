/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

// For what only emits code for programs with threads. Phases that look at each node get too slow with it.
// Lambdas and other member functions stay out of line, since in a caller that is compiled for speed they would be too. A region has to have one.
#if COMPILER(CLANG)
#define COMPILE_FOR_SIZE __attribute__((minsize, noinline))
#define BEGIN_COMPILE_FOR_SIZE \
    _Pragma("clang attribute push(__attribute__((minsize)), apply_to = function)") \
    _Pragma("clang attribute (__attribute__((noinline)), apply_to = function(is_member))")
#define END_COMPILE_FOR_SIZE _Pragma("clang attribute pop")
#else
#define COMPILE_FOR_SIZE
#define BEGIN_COMPILE_FOR_SIZE
#define END_COMPILE_FOR_SIZE
#endif
