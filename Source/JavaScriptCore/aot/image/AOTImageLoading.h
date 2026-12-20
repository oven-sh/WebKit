/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#include "AOTWireEnums.h"
#include "JSExportMacros.h"
#include <array>
#include <optional>
#include <span>

namespace JSC { namespace AOT {

class Image;

struct ImageFile {
    intptr_t descriptor;
    int64_t offset;
};

JS_EXPORT_PRIVATE Wire::ImageVerdict useImage(std::span<const uint8_t> image, std::optional<ImageFile>, const std::array<uint8_t, 16>& identity);

#if OS(DARWIN) || OS(LINUX)
enum class ClonedPages : bool { AreReadOnly, AreWritable };
bool mapPrivateCloneOfImagePages(const Image&, std::span<const uint8_t> pagesOfImage, void* target, ClonedPages);
#endif
#if OS(LINUX) || OS(FREEBSD)
int openExecutableContaining(const Image&);
#endif

} } // namespace JSC::AOT
