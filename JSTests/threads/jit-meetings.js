//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/meetings.js", "caller relative");

// A meeting waits for a slow change that has invalidated the code. Otherwise the tests of folds would pass on a busy machine without testing anything.
let runs = 0;
function placesThatSeeChange(seconds)
{
    let places = 0;
    atEachNode(`run ${++runs}`, {
        make: () => [Object.assign({ on: 1 }, { on: 0 })],
        use(flag) { return [folded, flag.on]; },
        change(flag) {
            for (const end = preciseTime() + seconds; preciseTime() < end;) { }
            flag.on = 1;
        },
        check([, on]) {
            places += on;
            return true;
        },
    });
    return places;
}

// The other thread may not be scheduled in time.
const expected = placesThatSeeChange(0);
while (placesThatSeeChange(0.003) < expected / 2)
    assert(runs < 50, "the meetings end too soon");
