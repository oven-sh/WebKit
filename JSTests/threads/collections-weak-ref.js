//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

const count = 1000;
const alive = refs => refs.filter(ref => ref.deref()).length;
const onThread = func => new Thread(func).join();
const here = func => func();

// A target stays until the job that has read it ends, whatever jobs end on other threads.
for (const create of [here, onThread]) {
    for (const read of [here, onThread]) {
        const targets = Array.from({ length: count }, () => ({ }));
        const refs = create(() => targets.map(target => new WeakRef(target)));
        releaseWeakRefs();
        read(() => {
            shouldBe(alive(refs), count);
            targets.fill(null);
            onThread(() => {
                shouldBe(alive(refs), count);
                releaseWeakRefs();
            });
            edenGC();
            fullGC();
            shouldBe(alive(refs), count);
        });
        releaseWeakRefs();
        fullGC();
        assert(alive(refs) < 10);
    }
}

// Targets are read while they are being collected.
{
    const refs = Array.from({ length: 200 }, (_, i) => new WeakRef({ payload: [i] }));
    releaseWeakRefs();
    inParallel(4, thread => {
        for (let round = 0; round < 100; ++round) {
            for (let i = 0; i < refs.length; ++i) {
                const ref = refs[i];
                if (ref.deref())
                    shouldBe(ref.deref().payload[0], i);
                if (!((i + round) % 5))
                    refs[i] = new WeakRef({ payload: [i] });
            }
            releaseWeakRefs();
            if (round % 25 === thread)
                edenGC();
        }
    });
}
