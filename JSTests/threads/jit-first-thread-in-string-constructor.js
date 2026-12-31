//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

const box = { string: null };
function wrap(value) {
    box.string = new String(value);
    return currentTier();
}
noInline(wrap);
shouldReachTier("new String()", () => wrap({ toString: () => "a" }));

let reader;
wrap({
    toString() {
        box.string = null;
        reader = new Thread(() => {
            while (!box.string) { }
            return box.string + box.string.length;
        });
        return "bc";
    },
});
shouldBe(reader.join(), "bc2");
