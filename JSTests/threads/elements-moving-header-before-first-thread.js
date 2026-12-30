//@ requireOptions("--useJSThreads=1", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/harness.js", "caller relative");

const first = { }, second = { };
const butterflyOf = array => BigInt(describe(array).match(/butterfly (0x[0-9a-f]+)/i)[1]);
const check = queue => assert(queue.first === first && queue.second === second, "a name has another value");
function turn(queue) {
    check(queue);
    const item = queue.shift();
    check(queue);
    queue.unshift(item);
    check(queue);
}

// Until the first Thread starts, a long array with named properties moves its header and stays cacheable.
const queues = [array => array.shift(), ensureArrayStorage].map(adjust => {
    const queue = Object.assign(new Array(2000).fill(1), { first, second });
    adjust(queue);
    for (let i = 0; i < testLoopCount; ++i)
        turn(queue);
    const before = butterflyOf(queue);
    queue.shift();
    assert(butterflyOf(queue) === before + 8n, "shift() has moved the elements");
    queue.unshift(1);
    assert(butterflyOf(queue) === before, "unshift() has moved the elements");
    assert(!/Dictionary/.test(describe(queue)), "the array has become a dictionary");
    return queue;
});

// From then on, the header of a cacheable array stays where it is.
new Thread(() => { }).join();
for (const queue of queues) {
    const before = butterflyOf(queue);
    queue.shift();
    assert(butterflyOf(queue) === before || ((globalThis.requiredTier ?? 0) < 2 && /UncacheableDictionary/.test(describe(queue))), "slots that code can know have moved");
}
inParallel(3, id => {
    for (let i = 0; i < testLoopCount / (id ? 1 : 10); ++i)
        queues.forEach(id ? check : turn);
});
