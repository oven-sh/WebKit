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
function generatorStepWithThreads(generator, value)
{
    "use strict";

    var body = @getGeneratorInternalField(generator, @generatorFieldNext);
    var state = @claimGenerator(generator, body);
    if (state === @GeneratorStateExecuting)
        @throwTypeError("Generator is executing");

    var done = true;
    if (state === @GeneratorStateCompleted)
        value = @undefined;
    else {
        try {
            value = body.@call(@getGeneratorInternalField(generator, @generatorFieldThis), generator, state, value, @GeneratorResumeModeNormal);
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

    return @generatorStepWithThreads(this, value);
}

@overriddenName="next"
function iteratorHelperNextWithThreads()
{
    "use strict";

    if (!@isIteratorHelper(this))
        @throwTypeError("|this| should be an iterator helper");

    return @generatorStepWithThreads(@getIteratorHelperInternalField(this, @iteratorHelperFieldGenerator), @undefined);
}

@alwaysInline
function hold(callback)
{
    "use strict";

    @beginHold(this, callback);
    try {
        var result = callback();
    } catch (error) {
        @endHold(this);
        throw error;
    }
    @endHold(this);
    return result;
}
