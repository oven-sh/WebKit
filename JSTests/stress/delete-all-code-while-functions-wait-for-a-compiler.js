//@ requireOptions("--useDollarVM=1")
// Deletes all code while functions wait for the DFG and the FTL, and goes on with the same functions afterwards.

function shouldBe(actual, expected) {
    if (actual !== expected)
        throw new Error(`expected ${expected} but got ${actual}`);
}

const functions = Array.from({ length: 30 }, (_, i) => {
    const body = Array.from({ length: 40 }, (_, k) => `s += (o.a + ${k}) % 17;`).join("");
    return new Function("o", `let s = ${i}; ${body} return s;`);
});
const object = { a: 1 };
const expected = functions.map(f => f(object));
const turn = () => new Promise(resolve => setTimeout(resolve, 0));
const rounds = 60;

async function suspended() {
    let sum = 0;
    for (let i = 0; i < rounds; ++i) {
        for (let j = 0; j < 200; ++j)
            sum += j % 3;
        await turn();
    }
    return sum;
}

function* generator() {
    for (let i = 0; ; ++i) {
        let sum = 0;
        for (let j = 0; j < 200; ++j)
            sum += (i + j) % 5;
        yield sum;
    }
}

async function main() {
    const end = suspended();
    const values = generator();
    for (let round = 0; round < rounds; ++round) {
        for (let i = 0; i < 40 * (1 + round % 8); ++i) {
            for (let j = 0; j < functions.length; ++j)
                shouldBe(functions[j](object), expected[j]);
            shouldBe(values.next().value, 400);
        }
        if (round % 3 === 2)
            $vm.gc();
        if (round % 2)
            $vm.deleteAllCodeWhenIdle();
        else
            $vm.shrinkFootprintWhenIdle();
        await turn();
    }
    shouldBe(await end, rounds * 199);
}

asyncTestStart(1);
main().then(asyncTestPassed, error => {
    print(error, error.stack);
    $vm.abort();
});
