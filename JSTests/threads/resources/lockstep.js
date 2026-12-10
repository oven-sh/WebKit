// Calls func(item, thread, index) for each item on every thread, and keeps the threads at the same item. Returns results[thread][item].
function inLockstep(count, items, func)
{
    const state = { arrivals: 0 };
    return inParallel(count, thread => items.map((item, index) => {
        Atomics.add(state, "arrivals", 1);
        // The wait is bounded, so that a machine with few cores only makes the test less sharp.
        for (let spins = 0; state.arrivals < (index + 1) * count && spins < 2000; ++spins) { }
        return func(item, thread, index);
    }));
}
