// `makeSource` returns a function of a Thread's index and a count, which returns whether it ended in the FTL.
// Shared by all Threads, it has to become about as fast as a function that each has to itself.
function shouldBeAsFastWhenShared(name, makeSource)
{
    const make = id => (0, eval)(`(${makeSource})() // ${id}`);
    const shared = make("shared"), state = { missing: 2 };
    const time = (func, index) => {
        const start = $vm.currentCPUTime();
        let isInFTL;
        for (let i = 0; i < 200; ++i)
            isInFTL = func(index, 5000);
        return isInFTL ? $vm.currentCPUTime() - start : NaN;
    };
    noInline(shared);
    const threads = [0, 1].map(index => new Thread(() => {
        const own = make(index), deadline = preciseTime() + 60;
        noInline(own);
        shared(index, 1);
        Atomics.sub(state, "missing", 1);
        while (Atomics.load(state, "missing")) { }
        for (let inARow = 0; inARow < 10;) {
            const ratio = time(shared, index) / time(own, index);
            inARow = ratio < 2 ? inARow + 1 : 0;
            assert(preciseTime() < deadline, `${name} takes ${ratio} times as long`);
        }
    }));
    threads.forEach(thread => thread.join());
}
