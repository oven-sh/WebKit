//@ defaultRun; runDefault("--forceDebuggerBytecodeGeneration=true"); runDefault("--useBytecodeOptimizer=1", "--validateBytecodeOptimizerStaticScopes=1"); runDefault("--useBytecodeOptimizer=1", "--validateBytecodeOptimizerStaticScopes=1", "--useConcurrentJIT=0", "--jitPolicyScale=0")

// `#name in value` throws a TypeError when the value is not an object. The error quotes that test and has the line and
// the column of its right operand, as the error of `"name" in value` does, whatever else the function holds.

function shouldBe(actual, expected, what) {
    if (actual !== expected)
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

function missingAsyncResourceError() { return new Error("not reached"); }

// The function starts in the first column, so its text has the lines and the columns of the file.
const lineOfMembers = new Error().line + 1;
function members() {
    let captured;
    class Members {
        #field = 1;
        static #staticField = 1;
        #method() { }
        get #getter() { return 1; }
        set #setter(value) { }
        static #staticMethod() { }
        static get #staticGetter() { return 1; }
        #kind = 1;

        // The test is the first expression of its function, and the helper behind it has `in` in its name.
        field() { if (!(#field in this)) throw missingAsyncResourceError(); return true; }
        staticField() { if (!(#staticField in this)) throw missingAsyncResourceError(); return true; }
        method() { if (!(#method in this)) throw missingAsyncResourceError(); return true; }
        getter() { if (!(#getter in this)) throw missingAsyncResourceError(); return true; }
        setter() { if (!(#setter in this)) throw missingAsyncResourceError(); return true; }
        staticMethod() { if (!(#staticMethod in this)) throw missingAsyncResourceError(); return true; }
        staticGetter() { if (!(#staticGetter in this)) throw missingAsyncResourceError(); return true; }

        // Another expression stands in front of the test.
        static ofValue(value) { missingAsyncResourceError; return #field in value; }
        static ofMember(holder) { missingAsyncResourceError; return #method in holder.member; }
        static ofLiteral() { missingAsyncResourceError; return #getter in 7; }

        // With a second `in` in the quoted text, the message names the value and not the operand.
        static ofInstance(instance) { return #field in instance; }
        kind() { return #kind in this; }

        // What the bytecode optimizer rewrites: two tests of one name beside a captured variable, and a test in a loop.
        static twice(second) { return (#field in captured) && (#field in second); }
        static inLoop(list) {
            let count = 0;
            for (const each of list) {
                if (#method in each)
                    count++;
            }
            return count;
        }

        // The body of a generator and of an async function, behind a suspension.
        static *generator(yielded) { yield 1; return #field in yielded; }
        static async asynchronous(awaited) { await 1; return #method in awaited; }
    }
    captured = new Members;
    return Members;
}

const Members = members();
const instance = new Members;
const fixedTextOfStaticBrand = "Cannot access static private method or accessor of a non-Object";

function positionOf(test, operand) {
    const text = members.toString();
    const before = text.slice(0, text.indexOf(test) + test.length - operand.length).split("\n");
    return { line: lineOfMembers + before.length - 1, column: before[before.length - 1].length + 1 };
}

function check(test, operand, subject, run) {
    const position = positionOf(test, operand);
    let error;
    try {
        run();
    } catch (e) {
        error = e;
    }
    shouldBe(error instanceof TypeError, true, test);
    shouldBe(error.message, subject === null ? fixedTextOfStaticBrand : `${subject} is not an Object. (evaluating '${test}')`, test);
    shouldBe(error.line, position.line, `${test}, line`);
    shouldBe(error.column, position.column, `${test}, column`);
}

for (const [value, described] of [[7, "7"], ["text", '"text"'], [undefined, "undefined"]]) {
    check("#field in this", "this", "this", () => Members.prototype.field.call(value));
    check("#staticField in this", "this", "this", () => Members.prototype.staticField.call(value));
    check("#method in this", "this", "this", () => Members.prototype.method.call(value));
    check("#getter in this", "this", "this", () => Members.prototype.getter.call(value));
    check("#setter in this", "this", "this", () => Members.prototype.setter.call(value));
    check("#staticMethod in this", "this", null, () => Members.prototype.staticMethod.call(value));
    check("#staticGetter in this", "this", null, () => Members.prototype.staticGetter.call(value));

    check("#field in value", "value", "value", () => Members.ofValue(value));
    check("#method in holder.member", "holder.member", "holder.member", () => Members.ofMember({ member: value }));
    check("#getter in 7", "7", "7", () => Members.ofLiteral());

    check("#field in instance", "instance", described, () => Members.ofInstance(value));
    check("#kind in this", "this", described, () => Members.prototype.kind.call(value));

    check("#field in second", "second", "second", () => Members.twice(value));
    check("#method in each", "each", "each", () => Members.inLoop([instance, {}, value]));

    check("#field in yielded", "yielded", "yielded", () => {
        const generator = Members.generator(value);
        generator.next();
        generator.next();
    });
    check("#method in awaited", "awaited", "awaited", () => {
        let error;
        Members.asynchronous(value).catch(e => { error = e; });
        drainMicrotasks();
        throw error;
    });
}

// The same in the code of each tier. A value that is no cell leaves optimized code before the test. A string is a cell, so
// the test throws from optimized code.
for (const value of [7, "text"]) {
    for (let i = 0; i < testLoopCount; ++i) {
        shouldBe(Members.prototype.field.call(instance), true, "#field in this");
        shouldBe(Members.ofMember({ member: instance }), true, "#method in holder.member");
        shouldBe(Members.prototype.staticMethod.call(Members), true, "#staticMethod in this");
        shouldBe(Members.twice(instance), true, "#field in second");
        if (i % 64)
            continue;
        check("#field in this", "this", "this", () => Members.prototype.field.call(value));
        check("#method in holder.member", "holder.member", "holder.member", () => Members.ofMember({ member: value }));
        check("#staticMethod in this", "this", null, () => Members.prototype.staticMethod.call(value));
        check("#field in second", "second", "second", () => Members.twice(value));
    }
}
