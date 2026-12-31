// Runs optimized code once for each place between two of its nodes, with a change that another thread makes right there.
load("./harness.js", "caller relative");
load("./tiers.js", "caller relative");

const countdown = 0, request = 1, patience = 2;
const wordsOfMeeting = new Int32Array(new SharedArrayBuffer(12));
$vm.meetBetweenNodes(wordsOfMeeting);

// `use` gets the values that `make` returns, and so does `change`. `check` gets the result of `use` in front of them.
// The code is compiled for those of `make` and of `others`, with no change. `make` gets true when there will be one.
// `use` may read the variable `folded`, which is "old" until just before the change and then "new". If so, or behind `prepare`, it is compiled anew for each place.
function atEachNode(name, { prepare, make, others = [], use, change, check })
{
    const source = String(use), start = source.indexOf("{") + 1;
    let compiled, unfold;
    const compile = place => {
        prepare?.(place);
        [compiled, unfold] = new Function(`// ${name} ${place}
            let folded = "old";
            return [function ${source.slice(0, start)} "use strict"; if (tierOfUse < 0) tierOfUse = currentTier(); ${source.slice(start)}, () => { folded = "new"; }];`)();
        noInline(compiled);
    };
    compile(0);
    const makers = [make, ...others];
    const warm = () => {
        let lowest = 3;
        for (const maker of makers) {
            tierOfUse = -1;
            compiled(...maker());
            lowest = Math.min(lowest, tierOfUse);
        }
        compiled(...make());
        return lowest;
    };

    let values;
    const changer = new Thread(() => {
        for (let state; (state = Atomics.load(wordsOfMeeting, request)) !== 2;) {
            if (!state)
                continue;
            try {
                unfold();
                change(...values);
            } finally {
                Atomics.store(wordsOfMeeting, request, 0);
            }
        }
    });
    const waitForChanger = () => {
        while (Atomics.load(wordsOfMeeting, request)) { }
    };
    try {
        // The first change of a kind fires watchpoints, which would hide the rest.
        values = make();
        Atomics.store(wordsOfMeeting, request, 1);
        waitForChanger();

        for (let place = 1, misses = 0; ; ++place) {
            if (prepare || source.includes("folded"))
                compile(place);
            shouldReachTier(name, warm);
            values = make(true);
            const [a, b, c] = values;
            let result;
            wordsOfMeeting[countdown] = place;
            try {
                result = compiled(a, b, c);
            } catch (error) {
                result = error;
            }
            const placesLeft = Atomics.exchange(wordsOfMeeting, countdown, 0);
            // The code was thrown away just before the call.
            if (placesLeft === place && requiredTier >= 2) {
                assert(++misses < 10, `${name}: no meeting`);
                --place;
                continue;
            }
            if (placesLeft)
                return;
            waitForChanger();
            assert(check(result, ...values), `${name}: ${String(result)} with the change at place ${place}`);
        }
    } finally {
        Atomics.store(wordsOfMeeting, request, 2);
        changer.join();
        wordsOfMeeting[request] = 0;
    }
}
noDFG(atEachNode);

var tierOfUse = 0;
