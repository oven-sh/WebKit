//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

// The interpreter takes the enumerator that the Structure has, if the object's header allows that. No part of that test may come from the instructions before it.
// Each of `before` leaves a number in a register that would pass. Wide operands have handlers of their own.
// If the half of the header without the structure ID is taken for one, it is that of another Structure. So there are many, each with an enumerator for another key.
const before = ["number + 1", "array.length", "number % 3", "this", "[]"];
const others = Array.from({ length: 2e5 }, (_, i) => ({ [`key${i}`]: i }));
for (const object of others) {
    for (const key in object) { }
}
const visit = numberOfVariables => {
    const variables = Array.from({ length: numberOfVariables }, (_, i) => `v${i} = 0`);
    for (const expression of before) {
        const run = new Function("object", "number", "array", `
            let keys = "", ${variables.join()};
            for (const key in (${expression}, object))
                keys += key;
            return keys;`);
        noInline(run);
        for (let i = 0; i < 10; i++) {
            for (const object of [{ a: 1, b: 2 }, Object.assign(() => { }, { a: 1, b: 2 }), Object.assign(new Map, { a: 1, b: 2 })])
                shouldBe(run(object, 0, [1, 2]), "ab");
        }
    }
};
for (const numberOfVariables of [1, 300, 33000]) {
    visit(numberOfVariables);
    new Thread(visit, numberOfVariables).join();
}
