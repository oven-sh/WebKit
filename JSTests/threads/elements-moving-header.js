//@ requireOptions("--useJSThreads=1")
//@ runDefault
//@ run("dense", "--keepDenseArraysDense=1")
load("./resources/harness.js", "caller relative");

// shift() and unshift() move the butterfly's header. Readers must never take it for an element, or an element for it.
const length = 300;
const token = { };

for (const value of [0x7ffffff0, 1e300, token]) {
    for (const hasNames of [false, true]) {
        const arrays = Array.from({ length: 30 }, () => {
            const array = [];
            for (let i = 0; i < length; ++i)
                array.push(value);
            return hasNames ? Object.assign(array, { first: "first", second: "second" }) : array;
        });
        const shared = { array: arrays[0] };
        inParallel(4, id => {
            if (!id) {
                for (const array of arrays) {
                    shared.array = array;
                    for (let i = 0; i < 100; ++i) {
                        shouldBe(array.shift(), value);
                        array.splice(0, 2);
                        array.unshift(value, value);
                        array.unshift(value);
                    }
                }
                shared.array = null;
                return;
            }
            for (let array; array = shared.array;) {
                const seen = array.length;
                assert(seen >= length - 3 && seen <= length, `length is ${seen}`);
                shouldBe(array[0], value);
                shouldBe(array[1], value);
                shouldBe(array[0x7000000], undefined);
                assert(2 in array);
                if (hasNames) {
                    shouldBe(array.first, "first");
                    shouldBe(array.second, "second");
                }
            }
        });
    }
}

// An array with named properties moves its elements instead.
{
    const array = Object.assign(Array.from({ length }, (_, i) => i), { name: "name" });
    for (let i = 0; i < 50; ++i)
        shouldBe(array.shift(), i);
    for (let i = 49; i >= -2000; --i)
        array.unshift(i);
    array.splice(3, 2);
    array.splice(3, 0, -1997, -1996);
    shouldBe(array.length, length + 2000);
    for (let i = 0; i < array.length; ++i)
        shouldBe(array[i], i - 2000);
    shouldBe(array.name, "name");
}

// As a queue, every item is taken once.
{
    const count = 4000;
    const queue = Array.from({ length }, (_, i) => i);
    const taken = inParallel(4, id => {
        const items = [];
        for (let i = 0; i < count; ++i) {
            const item = length + id * count + i;
            if (i & 1)
                queue.push(item);
            else
                queue.unshift(item);
            items.push(id & 1 ? queue.shift() : queue.pop());
        }
        return items;
    });
    const all = taken.flat().concat(queue).sort((a, b) => a - b);
    shouldBe(all.length, length + 4 * count);
    all.forEach((item, i) => shouldBe(item, i));
}
