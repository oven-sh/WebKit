//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");

const progress = new Int32Array(4);
const total = () => progress[0] + progress[1] + progress[2] + progress[3];
const shared = { stops: 0 };

inParallel(4, index => {
    for (let i = 0; i < 20000; ++i) {
        progress[index] = [i, { i }][1].i;
        if (i % 5000 === 1000 * index)
            edenGC();
        if (i % 1000)
            continue;
        $vm.withOtherThreadsStopped(() => {
            const before = total();
            const stops = shared.stops;
            if (!(i % 10000))
                $vm.withOtherThreadsStopped(gc);
            for (let j = 0; j < 200; ++j)
                shouldBe(total(), before);
            shared.stops = stops + 1;
        });
    }
});
shouldBe(shared.stops, 80);
