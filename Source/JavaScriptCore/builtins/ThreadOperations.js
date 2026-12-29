/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 *
 * Redistribution and use in source and binary forms, with or without
 * modification, are permitted provided that the following conditions
 * are met:
 * 1. Redistributions of source code must retain the above copyright
 *    notice, this list of conditions and the following disclaimer.
 * 2. Redistributions in binary form must reproduce the above copyright
 *    notice, this list of conditions and the following disclaimer in the
 *    documentation and/or other materials provided with the distribution.
 *
 * THIS SOFTWARE IS PROVIDED BY APPLE INC. ``AS IS'' AND ANY
 * EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE
 * IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR
 * PURPOSE ARE DISCLAIMED.  IN NO EVENT SHALL APPLE INC. OR
 * CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL,
 * EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO,
 * PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR
 * PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY
 * OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT
 * (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE
 * OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.
 */

// With threads and the DFG these take the place of native functions, so that what they call can be inlined.

@linkTimeConstant
function generatorStepWithThreads(generator, value, resumeMode)
{
    "use strict";

    var body = @getGeneratorInternalField(generator, @generatorFieldNext);
    var state = @claimGenerator(generator, body);
    if (state === @GeneratorStateExecuting)
        @throwTypeError("Generator is executing");

    var done = true;
    if (state === @GeneratorStateCompleted) {
        if (resumeMode === @GeneratorResumeModeNormal)
            value = @undefined;
    } else {
        try {
            value = body.@call(@getGeneratorInternalField(generator, @generatorFieldThis), generator, state, value, resumeMode);
        } catch (error) {
            @putGeneratorInternalField(generator, @generatorFieldState, @GeneratorStateExecuting);
            @releaseGenerator(generator, body);
            throw error;
        }
        done = @releaseGenerator(generator, body);
    }
    return { value, done };
}

@overriddenName="next"
function generatorNextWithThreads(value)
{
    "use strict";

    if (!@isGenerator(this))
        @throwTypeError("|this| should be a generator");

    return @generatorStepWithThreads(this, value, @GeneratorResumeModeNormal);
}

@overriddenName="return"
function generatorReturnWithThreads(value)
{
    "use strict";

    if (!@isGenerator(this))
        @throwTypeError("|this| should be a generator");

    return @generatorStepWithThreads(this, value, @GeneratorResumeModeReturn);
}

@overriddenName="next"
function iteratorHelperNextWithThreads()
{
    "use strict";

    if (!@isIteratorHelper(this))
        @throwTypeError("|this| should be an iterator helper");

    return @generatorStepWithThreads(@getIteratorHelperInternalField(this, @iteratorHelperFieldGenerator), @undefined, @GeneratorResumeModeNormal);
}

@alwaysInline
function hold(callback)
{
    "use strict";

    @beginHold(this, callback);
    try {
        var result = callback();
    } finally {
        @endHold(this);
    }
    return result;
}

// It has one result object, for the same reason as the next() of ArrayIteratorPrototype.js.
@alwaysInline
@overriddenName="next"
function arrayIteratorNextWithThreads()
{
    "use strict";

    if (!@isArrayIterator(this))
        @throwTypeError("%ArrayIteratorPrototype%.next requires that |this| be an Array Iterator instance");

    var done = true;
    var value;

    var index = @getArrayIteratorInternalField(this, @arrayIteratorFieldIndex);
    if (index !== -1) {
        var array = @getArrayIteratorInternalField(this, @arrayIteratorFieldIteratedObject);
        var isArrayLike = !@isTypedArrayView(array) && !@isJSArray(array);
        var length = isArrayLike ? @toLength(array.length) : @isTypedArrayView(array) ? @typedArrayLength(array) : array.length;
        var nextIndex = index < length ? index + 1 : -1;
        var isTaken = !isArrayLike || @getArrayIteratorInternalField(this, @arrayIteratorFieldIndex) === index;
        isTaken = isTaken && @tryAdvanceArrayIterator(this, index, nextIndex) || isArrayLike && @advanceArrayIteratorBehindGetter(this, nextIndex);
        if (isTaken && index < length) {
            done = false;
            var kind = @getArrayIteratorInternalField(this, @arrayIteratorFieldKind);
            value = kind === @iterationKindKey ? index : array[index];
            if (kind === @iterationKindEntries)
                value = [index, value];
        } else if (!isTaken) {
            var next = @arrayIteratorNextUnderLock(this);
            if (next !== @orderedHashTableSentinel) {
                done = false;
                value = next;
            }
        }
    }

    return { value, done };
}
