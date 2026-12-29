/*
 *  Copyright (C) 2003-2019 Apple Inc. All rights reserved.
 *
 *  This library is free software; you can redistribute it and/or
 *  modify it under the terms of the GNU Library General Public
 *  License as published by the Free Software Foundation; either
 *  version 2 of the License, or (at your option) any later version.
 *
 *  This library is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 *  Library General Public License for more details.
 *
 *  You should have received a copy of the GNU Library General Public License
 *  along with this library; see the file COPYING.LIB.  If not, write to
 *  the Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 *  Boston, MA 02110-1301, USA.
 *
 */

#include "config.h"
#include "Identifier.h"

#include "IdentifierInlines.h"
#include "JSCInlines.h"
#include "NumericStrings.h"
#include <wtf/Assertions.h>

namespace JSC {

Ref<AtomStringImpl> Identifier::add8(std::span<const char16_t> s)
{
    if (s.size() == 1) {
        char16_t c = s.front();
        ASSERT(isLatin1(c));
        if (canUseSingleCharacterString(c))
            return *WTF::AtomStrings::singleCharacterAtom(static_cast<Latin1Character>(c)).impl();
    }
    if (s.empty())
        return *static_cast<AtomStringImpl*>(StringImpl::empty());
    return AtomStringImpl::add(s).releaseNonNull();
}

Identifier Identifier::from(VM& vm, unsigned value)
{
    return Identifier(vm.numericStrings.add(value));
}

Identifier Identifier::from(VM& vm, int value)
{
    return Identifier(vm.numericStrings.add(value));
}

Identifier Identifier::from(VM& vm, double value)
{
    return Identifier(vm.numericStrings.add(value));
}

JSC_THREADS_CALL StringImpl* exchangeSymbolForCopy(StringImpl* name)
{
    if (!name || !name->isSymbol())
        return name;
    Ref symbol = adoptRef(*name);
    return &StringImpl::createSubstringSharingImpl(symbol, 0, symbol->length()).leakRef();
}

NEVER_INLINE JSValue jsStringOfPrivateName(VM& vm, const Identifier& name)
{
    return jsString(vm, withoutSymbol(name.impl()).releaseImpl());
}

void Identifier::dump(PrintStream& out) const
{
    if (impl()) {
        if (impl()->isSymbol()) {
            auto* symbol = static_cast<SymbolImpl*>(impl());
            if (symbol->isPrivate())
                out.print("PrivateSymbol.");
        }
        out.print(impl());
    } else
        out.print("<null identifier>");
}

} // namespace JSC
