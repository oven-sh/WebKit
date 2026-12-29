/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

// It stands in front of every other header, so the sources of this folder are compiled without a precompiled header.
#if defined(TARGET_CPU)
#error "TargetCPU.h was read first"
#endif
#define JSC_COMPILES_FOR_OTHER_CPU 1

#include "config.h"
#include "TargetCPU.h"
