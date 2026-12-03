/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#ifdef __cplusplus

#include "BPlatform.h"
#include <cstddef>
#include <cstdint>

namespace bmalloc {

// What a block is going to hold. With BUSE(MALLOC_CONTENT) the embedder's allocator is told, and can keep the addresses
// of one content from being reused for another. A value is "trusted" if code acts on it without a check.
enum class MallocContent : uint8_t {
    Bytes, // Characters, the content of array buffers. Nothing trusted.
    Numbers, // No pointer and no header. The type does not say whether it is input or a table of the engine.
    Strings, // A StringImpl and what is allocated behind it.
    Mixed, // A header or pointers beside characters or wide numbers.
    JSValues,
    Objects, // C++ objects, arrays of pointers, tables of the engine.
    GCCells,
    GCAuxiliary, // Butterflies and their like.
    GCBytes, // The content of small typed arrays.
    Unknown,
};

} // namespace bmalloc

#if BUSE(MALLOC_CONTENT)
// The embedder defines these. They return null on failure. mi_free() frees their blocks too, and mi_realloc() keeps the content.
extern "C" {
void* BEmbedderMalloc(bmalloc::MallocContent, size_t) noexcept;
void* BEmbedderZeroedMalloc(bmalloc::MallocContent, size_t) noexcept;
void* BEmbedderAlignedMalloc(bmalloc::MallocContent, size_t alignment, size_t) noexcept;
// Whole pages. They are not to take memory before they are touched.
void* BEmbedderZeroedAlignedMalloc(bmalloc::MallocContent, size_t alignment, size_t) noexcept;
// For one object of Objects, of which the type is known and has one size.
void* BEmbedderMallocForType(uint32_t typeHash, size_t) noexcept;
void* BEmbedderAlignedMallocForType(uint32_t typeHash, size_t alignment, size_t) noexcept;
// The content is that of the new block if there is no old one.
void* BEmbedderRealloc(bmalloc::MallocContent, void*, size_t) noexcept;
// The block was allocated for this content.
void BEmbedderFree(bmalloc::MallocContent, void*) noexcept;
}
#endif

#endif // __cplusplus
