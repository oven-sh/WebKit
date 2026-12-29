var basicBlockExecutionCount = $vm.basicBlockExecutionCount;

load("./driver/driver.js");

function foo() { }

function count(func, text, expected) {
    let actual = basicBlockExecutionCount(func, text);
    assert(actual === expected, `${func.name}: "${text}" ran ${actual} times, not ${expected}`);
}

// The basic blocks in a loop header. A loop emits its condition twice.
function whileHeader(limit, more) {
    let i = 0;
    while (i < limit && more)
        i++;
}
whileHeader(3, true);
count(whileHeader, "let i", 1);
count(whileHeader, "while", 1);
count(whileHeader, "&& more", 3);
count(whileHeader, "i++", 3);

function whileArrowFunction() {
    let calls = 0;
    while (() => noCall())
        if (calls++ === 1)
            break;
}
whileArrowFunction();
count(whileArrowFunction, "noCall()", 0);

function forHeader(limit, step) {
    for (let i = 0; i < limit || step; i += step ?? 1)
        limit;
}
forHeader(3, null);
count(forHeader, "for", 1);
count(forHeader, "let i", 1);
count(forHeader, "step;", 1);
count(forHeader, "1)", 3);
count(forHeader, "limit;", 3);

function forNeverReached() {
    return;
    for (let i = 0; i < 1; i++)
        ;
}
forNeverReached();
count(forNeverReached, "i < 1", 0);
count(forNeverReached, "i++", 0);

function forOfPattern(list) {
    for (const [item = noCall()] of list)
        item;
}
forOfPattern([[1], [2], [3]]);
count(forOfPattern, "noCall()", 0);
count(forOfPattern, "of list", 1);

function forOfAssignment(list, object) {
    for (object.item of list)
        ;
    for ([object.first = 1] of list)
        ;
}
forOfAssignment([[], [2]], { });
count(forOfAssignment, "1]", 1);

// Annex B: the initializer runs once, before the loop.
function forInInitializer(object) {
    for (var key = foo() in object)
        ;
}
forInInitializer({ });
count(forInInitializer, "foo()", 1);
forInInitializer({ a: 1, b: 2 });
count(forInInitializer, "foo()", 2);
