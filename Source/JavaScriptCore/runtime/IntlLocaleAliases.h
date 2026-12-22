/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if USE(BUN_JSC_ADDITIONS)

#include <wtf/Vector.h>

namespace JSC {

// Replaces the deprecated subtags of an ICU locale ID that uloc_canonicalize() produced, as UTS #35 Annex C
// asks: "fre" becomes "fr", "en_UK" becomes "en_GB", "sh" becomes "sr_Latn". The ID stays as it is when the
// data of the linked ICU has no alias tables, or ICU refuses what the replacements give.
void replaceLocaleAliases(Vector<char, 32>& localeID);

} // namespace JSC

#endif // USE(BUN_JSC_ADDITIONS)
