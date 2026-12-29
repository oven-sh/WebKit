//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/harness.js", "caller relative");
load("./resources/tiers.js", "caller relative");

// A literal that a search hands to the program's own code has a lastIndex for each thread, like any other.
function hasOwnLastIndex(regExp) {
    const state = { step: 0 };
    const other = new Thread(() => {
        while (state.step < 1) { }
        regExp.lastIndex = 5;
        state.step = 2;
    });
    regExp.lastIndex = 1;
    state.step = 1;
    while (state.step < 2) { }
    const result = regExp.lastIndex === 1;
    other.join();
    return result;
}

const searches = { match: "match(/a/g)", matchAll: "matchAll(/a/g)", replace: "replace(/a/g, '')", replaceAll: "replaceAll(/a/g, '')", search: "search(/a/g)", split: "split(/a/g)" };
const failures = [];
for (const [name, call] of Object.entries(searches)) {
    for (const key of ["exec", Symbol[name === "replaceAll" ? "replace" : name]]) {
        for (const isPatchedLate of [false, true]) {
            const realm = createGlobalObject(), original = realm.RegExp.prototype[key];
            const search = realm.eval(`text => { text.${call}${name === "matchAll" ? ".next()" : ""}; return $vm.currentTier(); }`);
            noInline(search);
            if (isPatchedLate)
                shouldReachTier(call, () => search("b"));
            let captured;
            realm.RegExp.prototype[key] = function (...args) { return original.apply(captured = this, args); };
            shouldReachTier(call, () => search("b"));
            if (!hasOwnLastIndex(captured))
                failures.push(`${call} with ${String(key)}`);
        }
    }
}

// So has the matcher of an iterator that is older than the patch.
for (const source of ["'b'.matchAll(/a/g)", "'b'.matchAll('a')", "/a/g[Symbol.matchAll]('b')"]) {
    const realm = createGlobalObject(), iterator = realm.eval(source);
    let captured;
    realm.RegExp.prototype.exec = function () { return captured = this, null; };
    iterator.next();
    if (!hasOwnLastIndex(captured))
        failures.push(source);
}

// The patch comes from another thread, in the middle of a search.
for (const call of ["/a/.exec(text)", "/a/.test(text)"]) {
    for (let round = 0; round < 10; ++round) {
        const realm = createGlobalObject(), search = realm.eval(`text => ${call}`), state = { calls: 0, captured: null };
        const patcher = new Thread(() => {
            while (state.calls < 20) { }
            realm.RegExp.prototype[call.slice(4, 8)] = function () { state.captured = this; };
        });
        for (; !state.captured; ++state.calls)
            search("b");
        patcher.join();
        if (!hasOwnLastIndex(state.captured)) {
            failures.push(call);
            break;
        }
    }
}
shouldBe(failures.join(), "");
