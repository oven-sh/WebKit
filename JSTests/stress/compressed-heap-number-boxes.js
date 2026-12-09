// With ENABLE(COMPRESSED_HEAP) a store of a number may allocate, and then needs a barrier like a store of a cell.

const holders = [];
for (let i = 0; i < 100; ++i) {
    let captured = null;
    holders.push({ object: { value: null }, array: [null], pushed: [null], map: new Map([[0, null]]), set(v) { captured = v; }, get() { return captured; } });
}

function store(holder, value) {
    holder.object.value = null;
    holder.object.value = value;
    holder.array[0] = value;
    holder.pushed.pop();
    holder.pushed.push(value);
    holder.map.set(0, value);
    holder.set(null);
    holder.set(value);
}
noInline(store);

const scratch = [null];
for (let round = 0; round < Math.min(testLoopCount / 100, 40); ++round) {
    if (!(round % 16))
        fullGC();
    for (let repeat = 0; repeat < 3; ++repeat)
        holders.forEach((holder, i) => store(holder, round + i + 0.5));
    edenGC();
    for (let i = 0; i < 5000; ++i)
        scratch[0] = -0.25;
    holders.forEach((holder, i) => {
        for (let actual of [holder.object.value, holder.array[0], holder.pushed[0], holder.map.get(0), holder.get()]) {
            if (actual !== round + i + 0.5)
                throw new Error(`round ${round}, holder ${i}: ${actual}`);
        }
    });
}
