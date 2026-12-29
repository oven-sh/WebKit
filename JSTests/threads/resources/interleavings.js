// Enumerates short functions on an object p, its alias q and a flag. Each is compiled, and run once for each gap between two of its nodes, with a
// change that another thread makes right there. The results of both threads and the final object have to be those of some interleaving of the
// operations with the steps of the change, as one thread runs it without the DFG.
//
// Tools/Scripts/search-interleavings.ts runs all of it. The functions of a space are numbered in a scattered order, each with all its setups in a row.
// So a range of numbers is a fair sample. A program gets one of these verdicts, of which the last two fail:
//   right     Some call with a meeting ran to its end in the required tier.
//   exits     None did. It is as right, but shows less. A program that mayStayCold, and does, is counted here too.
//   retired   It reads a slot that has been retired, or a load passes a plain store to the same object. The strict form of the JITs does neither.
//   cold      It did not reach the tier.
//   wrong     No interleaving gives an outcome.

load("./tiers.js", "caller relative");
load("./random-interleavings.js", "caller relative");
load("./invalidations.js", "caller relative");

var { searchInterleavings, spacesOfInterleavings } = (() => {
    // A line starts with the length of the longest functions that are enumerated with it.
    // o is p or q, r the result of the operation before, and V a number of its own. The index i is 1 in the warm-up and 3 afterwards.
    const lines = ([text]) => text.trim().split(/\n */).map(line => ({ upTo: +line[0], text: line.slice(2) }));

    const families = {
        object: {
            subjects: lines`
                4 new Point
                3 new Wide
                3 Object.assign(Object.create(null), new Point)
                2 Object.defineProperty(new Point, "X", { get: getter, set: setter })`,
            third: "Object.assign(Object.create(base), { other: 7, Y: 8, X: 9 })",
            operations: lines`
                4 o.X
                4 o.X = V
                4 o.Y
                4 o.Z = V
                3 o.Z
                3 "X" in o
                3 "Z" in o
                3 Object.hasOwn(o, "Z")
                3 delete o.X
                3 o.M
                3 flag.on
                2 o.Y, 0
                2 o.X + 0.5
                2 Object.hasOwn(o, "X")
                2 o instanceof Point
                2 Object.getPrototypeOf(o) === base
                2 Object.keys(o).length
                2 r === undefined ? o.X = V : o.Y
                2 Atomics.add(o, "Y", V)`,
            changes: lines`
                4 o.Z = 30; flag.on = 1
                4 delete o.X; flag.on = 1
                4 delete o.X; o.X = 30
                3 o.X = 30; o.Y = "s"; flag.on = 1
                3 o.M = 30; o.X = 31
                3 Object.defineProperty(o, "X", { get: otherGetter, set: setter })
                3 Object.freeze(o); o.X
                3 Object.setPrototypeOf(o, otherBase); flag.on = 1
                2 Object.defineProperty(o, "X", { value: 30, writable: false })
                2 Thread.restrict(o); o.X = 30
                2 Object.preventExtensions(o); o.Z
                2 delete o.Y; o.Z = "s"
                2 o[0] = 30; o.Y
                2 $vm.toUncacheableDictionary(o); delete o.X; o.Z = 30`,
            subjectsOfRealm: lines`
                4 Object.assign(new Point, { M: 3 })`,
            changesOfRealm: lines`
                4 base.M = 30; flag.on = 1
                4 base.M = 30; delete o.M
                4 otherBase.M = 30; Object.setPrototypeOf(o, otherBase)
                4 delete base.M; base.Z = 30`,
        },
        array: {
            subjects: lines`
                4 Object.assign([one, 2, 3, 4, 5, 6, 7], { length: 3 })
                3 [one, 2.5, 3]
                2 [one, 2, 3]
                2 [one, 2, "three"]
                2 [1, 2, 3]`,
            third: "Object.assign([one, 8, null], { other: 9 })",
            operations: lines`
                4 o[0]
                4 o[0] = V
                4 o.length
                4 o.push(V)
                3 o[2]
                3 o[0] = V + 0.5
                3 o[0] = "s"
                3 o.pop()
                3 o[i] = V
                3 o.X
                3 flag.on
                2 o[i]
                2 o[0] + 0.5
                2 o[3]
                2 o[3] = V
                2 2 in o
                2 o.X = V
                2 o.length = 2
                2 o[(r | 0) - 1 & 3]
                2 o.indexOf(3)
                2 [...o][2]`,
            changes: lines`
                4 o[0] = 30.5; flag.on = 1
                4 o[0] = "t"; flag.on = 1
                4 o.push(30, 31, 32, 33, 34, 35, 36, 37); o[0] = 38
                3 o.push(30); flag.on = 1
                3 o.pop(); o.push(30)
                3 o.length = 0; flag.on = 1
                3 o.shift()
                3 o.X = 30; o[0] = 31
                3 Object.freeze(o); o[0]
                2 o[1] = 5e-324; o[0] = "t"
                2 o.unshift(30)
                2 Thread.restrict(o); o[0] = 30
                2 delete o[2]; o[0]
                2 ensureArrayStorage(o); o[0] = 30
                2 Object.defineProperty(o, 0, { get: getter, set: setter })`,
            changesOfRealm: lines`
                4 Array.prototype[3] = 30; flag.on = 1
                4 Array.prototype[2] = 30; delete o[2]
                4 $vm.haveABadTime(globalThis); o[0] = 30`,
        },
        private: {
            declarations: `
                class Stamp extends (class { constructor(o) { return o; } }) { #X = 7; static get = o => (IN_TIER, o.#X); static set = (o, value) => (IN_TIER, o.#X = value); }
                class Late extends Object.getPrototypeOf(Stamp) { #Z = 8; static has = o => (IN_TIER, #Z in o); }
                const getPrivate = Stamp.get, setPrivate = Stamp.set, isLate = Late.has;
                describePrivate = o => " #" + getPrivate(o) + (isLate(o) ? " late" : "");`,
            subjects: lines`
                4 new Stamp(new Point)
                3 new Stamp(new Wide)`,
            third: "new Stamp({ other: 7, Y: 8, X: 9 })",
            operations: lines`
                4 getPrivate(o)
                4 setPrivate(o, V)
                4 o.Z = V
                3 isLate(o)
                3 flag.on`,
            changes: lines`
                4 Thread.restrict(o); getPrivate(o)
                4 new Late(o); setPrivate(o, 30); flag.on = 1
                3 Object.freeze(o); getPrivate(o)`,
        },
        order: {
            subjects: lines`
                4 new Point`,
            third: "Object.assign(Object.create(base), { other: 7, Y: 8, X: 9 })",
            operations: lines`
                4 flag.on
                4 flag.state
                4 o.X
                4 o.X = V
                4 "Z" in o
                3 o.Z`,
            changes: lines`
                4 flag.on = 1; o.Z = 30
                4 flag.state = flag.busy; o.X = 30; o.X = 31; flag.state = flag.idle
                3 o.Z = 30; o.X = 31; flag.on = 1`,
        },
    };

    // Functions that have failed. Each is a space of its own, with all setups.
    const pinned = `
        object | new Wide | o.X; o.X = V | Object.defineProperty(o, "X", { get: otherGetter, set: setter })
        object | new Wide | "Z" in o; o.Z | o.Z = 30; flag.on = 1
        object | new Wide | o.Y; o.Z = V; Object.hasOwn(o, "Z") | delete o.X; flag.on = 1
        object | new Point | o.X; o.X = V | Thread.restrict(o); o.X = 30
        object | new Point | o.X = V; o.M; o.M | Object.setPrototypeOf(o, otherBase); flag.on = 1
        object | new Point | o.X = V; o.Z = V; o.Z = V | Object.defineProperty(o, "X", { get: otherGetter, set: setter })
        object | new Wide | o.X = V; o.X = V; o.X | delete o.X; o.X = 30
        object | new Point | o.X; delete o.X; "Z" in o | delete o.X; flag.on = 1
        object | Object.assign(new Point, { M: 3 }) | o.M; o.M | base.M = 30; delete o.M | unfired
        array | Object.assign([one, 2, 3, 4, 5, 6, 7], { length: 3 }) | o[i] = V; o.length | o.push(30); flag.on = 1
        private | new Stamp(new Point) | getPrivate(o); setPrivate(o, V) | Thread.restrict(o); getPrivate(o)
        order | new Point | flag.state; o.X; flag.state; o.X | flag.state = flag.busy; o.X = 30; o.X = 31; flag.state = flag.idle
        order | new Point | flag.on; o.X = V; "Z" in o; flag.on | flag.on = 1; o.Z = 30
        object | new Point | o.X; flag.on; o.X | Thread.restrict(o); flag.on = 1
        object | new Point | o.X; flag.on; o.X = V | Thread.restrict(o); flag.on = 1
        array | [one, 2, 3] | o[0]; flag.on; o.length | Thread.restrict(o); flag.on = 1`;

    // Reads that the compiler may fold or keep, each with its change. The space "facts unfired" reads one of them on both sides of another.
    const facts = [
        ["flag.on", "flag.on = 1"],
        ["p.X", "o.X = 30"],
        ["p.Z", "o.Z = 30"],
        ["p.M", "base.M = 30"],
        ["p.absent", "base.absent = 30"],
        ["variable", "variable = 30"],
        ["globalProperty", "globalProperty = 30"],
        ["scope.read()", "scope.shadow()"],
        ["method()", "method = otherGetter"],
        ["(new Other).M", "Other.prototype = otherBase"],
        ["p instanceof Point", "Point.prototype = otherBase"],
        ["generate().M", "generate.prototype = otherBase"],
        ["text[7]", "String.prototype[7] = 30"],
        ["holey[1]", "Array.prototype[1] = 30"],
        ["list.length", "list.push(30)"],
        ["list[0]", "list[0] = 30"],
        ["[...pair].length", "Array.prototype[Symbol.iterator] = generate"],
        ["args.length", "args.length = 30"],
        ["args[0]", "args[0] = 30"],
        ["growing.length", "growing.buffer.grow(5)"],
        ["view.length", "view.buffer.transfer()"],
        ["map.get(1)", "map.set(1, 30)"],
        ["map.size", "map.set(2, 30)"],
        ["weakMap.get(base)", "weakMap.set(base, 30)"],
        ["date.getTime()", "date.setTime(30)"],
        ["Math.abs(i) > 4", "Math.abs = getter"],
        ["/a/.test(text)", "RegExp.prototype.exec = () => null"],
    ];
    const declarationsOfFacts = `
        let variable = 1, method = getter;
        globalThis.globalProperty = 1;
        function Other() { }
        function* generate() { }
        const text = ["a", "b"].join(""), holey = [one, , 3], list = [one, 2], pair = [one, 2], args = (function () { return arguments; })(1), date = new Date(1);
        const growing = new Uint8Array(new SharedArrayBuffer(4, { maxByteLength: 8 })), view = new Uint8Array(4), map = new Map([[1, 1]]), weakMap = new WeakMap([[base, 1]]);
        const scope = (0, eval)(\`(outer => (function* () { yield () => outer; eval("var outer"); })())(1)\`);
        Object.assign(scope, { read: scope.next().value, shadow: () => scope.next().done });`;

    // A setup says which operations use q, and what the sites have seen when they are compiled: subjects from before the change ("old"),
    // from after it ("new"), both, or old ones and others whose last property has another name ("mixed"), or those after the change ("mixed new").
    //   direct    p and q are warmed up on one of those each.
    //   loop      The same, and the operations run twice.
    //   callee    The same, in a function of their own. The caller passes p for both, and has never let them run.
    //   helper    The site whose number follows the ages calls a function that takes the key, and that has seen other keys.
    //   inlined   Each site is a function with a warm-up of its own. A callee calls them, and has only seen the third kind.
    //   guarded   Each site is behind a condition, which in the warm-up lets only its kind through.
    //   born      The function makes the object, and publishes it.
    //   first     Watchpoints are intact: the warm-up makes only the steps that name o.
    //   constant  The same, in a callee. The compiler knows p, which the warm-up has not touched.
    function setupsFor(length, isUnfired)
    {
        const ages = ["old", "new", "both"], twice = list => list.map(age => [age, age]);
        const pairs = ages.flatMap(first => ages.map(second => [first, second]));
        const bySite = pairs.flatMap(([first, second]) => Array.from({ length: first === second ? 1 : length - 1 }, (_, last) => Array.from({ length }, (_, site) => site > last ? second : first)));
        const unfired = { first: twice(["old", "both"]), constant: twice(["old", "both"]) };
        const withoutAlias = { direct: twice([...ages, "mixed", "mixed new"]), loop: twice(["old", "both"]), helper: twice(["old", "both", "mixed"]).flatMap(ages => Array.from({ length }, (_, site) => [...ages, site])), inlined: bySite, guarded: bySite, born: twice(["old"]) };
        const withAlias = { direct: pairs, loop: [...twice(["old", "both"]), ["old", "new"]], callee: pairs.filter(([first, second]) => first !== second), born: twice(["old"]) };
        return Array.from({ length: 1 << length - 1 }, (_, bits) => bits << 1).flatMap(sitesOfAlias =>
            Object.entries(isUnfired ? unfired : sitesOfAlias ? withAlias : withoutAlias).flatMap(([form, list]) => list.map(ages => ({ form, ages, sitesOfAlias, isUnfired }))));
    }

    function makeSpace(lists, setups, compose)
    {
        const functions = lists.reduce((count, list) => count * list.length, 1);
        let last;
        function programAt(number)
        {
            // The factor is a prime, so this is a permutation.
            let index = Number(BigInt(Math.floor(number / setups.length)) * 2654435761n % BigInt(functions));
            if (last?.index !== index)
                last = { index, knownOutcomes: new Map };
            const choices = lists.map(list => {
                const choice = list[index % list.length];
                index = Math.floor(index / list.length);
                return choice;
            });
            const setup = setups[number % setups.length];
            return { number, knownOutcomes: last.knownOutcomes, ...setup, ...compose(setup, ...choices) };
        }
        const describe = ({ subject, operations, steps, form, ages }) => `${subject} | ${operations.join("; ")} | ${steps.join("; ")} | ${form} ${ages}`;
        return { size: functions * setups.length, programAt, describe, search };
    }

    // The lists are of subjects, of changes, and of the operations at each site.
    const spaceOfFamily = (family, lists, isUnfired) => makeSpace(lists, setupsFor(lists.length - 2, isUnfired), ({ sitesOfAlias }, subject, change, ...operations) => ({
        third: family.third,
        declarations: family.declarations,
        subject,
        steps: change.split("; "),
        changesRealm: family.changesOfRealm?.some(line => line.text === change),
        operations: operations.map((text, site) => text.replace(/\bo\b/g, sitesOfAlias >> site & 1 ? "q" : "p").replace(/\bV\b/g, 10 + site)),
    }));

    // The wide ones have every line, and are far too large to finish.
    const spaces = { };
    for (const [name, family] of Object.entries(families)) {
        const space = (length, level, isUnfired = false) => {
            const { subjectsOfRealm = [], changesOfRealm = [] } = isUnfired ? family : { };
            const lists = [[...family.subjects, ...subjectsOfRealm], [...family.changes, ...changesOfRealm], ...Array(length).fill(family.operations)];
            return spaceOfFamily(family, lists.map(list => list.filter(line => line.upTo >= level).map(line => line.text)), isUnfired);
        };
        const hasWide = family.operations.some(line => line.upTo === 2);
        for (const length of [2, 3, 4]) {
            spaces[`${name} ${length}`] = space(length, length);
            if (length > 2 && hasWide)
                spaces[`${name} ${length} wide`] = space(length, 2);
        }
        spaces[`${name} 2 unfired`] = space(2, 3, true);
        spaces[`${name} 3 unfired${hasWide ? " wide" : ""}`] = space(3, 2, true);
    }

    for (const [name, inners] of [["facts unfired", facts], ["facts and flag unfired", [facts[0]]]]) {
        spaces[name] = makeSpace([facts, inners, [false, true]], [{ form: "first", ages: ["old", "old"], isUnfired: true }], (setup, outer, inner, isInnerFirst) => ({
            declarations: declarationsOfFacts,
            subject: "new Point",
            steps: isInnerFirst ? [inner[1], outer[1]] : [outer[1], inner[1]],
            changesRealm: true,
            operations: [outer[0], inner[0], outer[0]],
        }));
    }

    pinned.trim().split(/\n */).forEach((line, i) => {
        const [family, subject, operations, change, unfired] = line.split(" | ");
        spaces[`pinned ${i + 1}${unfired ? " unfired" : ""}${/restrict/.test(change) ? " restricted" : ""}`] = spaceOfFamily(families[family], [subject, change, ...operations.split("; ")].map(only => [only]), !!unfired);
    });

    Object.assign(spaces, makeRandomSpaces({ onChanger, setAwake, withMeetings, callWithMeetings, callInRace, callAtInstruction, callThroughout }));
    Object.assign(spaces, makeSpacesOfInvalidations({ setAwake, withMeetings, callWithMeetings, takeGapsLeft: () => Atomics.exchange(words, countdown, 0) }));

    const withHelper = text => text.replace(/\bp\.([A-Z]|length)\b/g, 'p["$1"]').replace(/^p\[(.*)\] = (.*)/, "set(p, $1, $2)")
        .replace(/^delete p\[(.*)\]/, "remove(p, $1)").replace(/^(\S+) in p/, "has(p, $1)").replace(/^p\[(.*)\]/, "get(p, $1)");

    const runsInCallee = form => ["callee", "inlined", "constant"].includes(form);

    let scripts = 0, sharedRealm;
    function compile({ form, ages, isUnfired, declarations = "", third, subject, steps, operations })
    {
        const parameters = "p, q, flag, i";
        const sites = operations.map(text => `(${parameters}, r) => (IN_TIER, ${text})`);
        const expressionOf = (text, i) => form === "inlined" ? `site${i}(${parameters}, r)` : `(${form === "helper" && i === ages[2] ? withHelper(text) : text})`;
        const results = operations.map((_, i) => `r${i}`), earlier = form === "loop" ? operations.map((_, i) => `e${i}`) : [];
        let statements = operations.map((text, i) => `${form === "guarded" ? `if (mask & ${1 << i}) ` : ""}r = r${i} = ${expressionOf(text, i)};`).join(" ");
        if (form === "loop")
            statements = `do { ${earlier.map((name, i) => `${name} = r${i}; r${i} = null;`).join(" ")} ${statements} } while (--turns);`;
        if (/restrict/.test(steps) || /Atomics/.test(operations) || (/freeze|defineProperty/.test(steps) && /push|pop/.test(operations)) || (/generate\.prototype/.test(steps) && /= generate/.test(steps)))
            statements = `try { ${statements} } catch (error) { thrown = error.name; }`;
        // What has not run stays null.
        const names = [...earlier, ...results, "thrown"];
        const body = `let r, ${names.map(name => `${name} = null`)};
            ${form === "born" ? `flag.object = p = ${subject}; q = flag.self.object;` : ""}
            ${statements}
            return [isInTier(), ${names}];`;
        const callOfCallee = `return callee(${form === "constant" ? "constant, q" : "p, p"}, flag, i, mask);`;

        // IN_TIER counts the calls that were not optimized. In the helpers its branch would hide "pinned 6".
        // The engine remembers for all realms how a name has been stored to, so each script gets new names.
        // A literal takes on the kind of elements that its last array has come to have, so make() leaves it a spare one.
        const realm = isUnfired ? createGlobalObject() : sharedRealm ??= createGlobalObject();
        const code = realm.eval(`(() => {
            const currentTier = $vm.currentTier, isInTier = ${requiredTier > 2 ? "$vm.ftlTrue" : "$vm.dfgTrue"};
            const below = { calls: 0 }, one = 1, base = { M: 4 }, otherBase = { other: 40, M: 41, Z: 42 }, getter = () => 5, otherGetter = () => 6, setter = () => { };
            const get = (o, key) => o[key], set = (o, key, value) => o[key] = value, has = (o, key) => key in o, remove = (o, key) => delete o[key];
            function Point(isSibling) { this.X = 1; if (isSibling) this.other = 2; else this.Y = 2; }
            function Wide(isSibling) { Object.assign(this, { a: 3, b: 3, c: 3, d: 3, e: 3, f: 3, g: 3, h: 3 }, new Point(isSibling)); }
            Point.prototype = Wide.prototype = base;
            let describePrivate = () => "";
            ${declarations}
            const makeOne = () => ${subject}, make = ${subject.includes("[") ? "() => [makeOne(), makeOne()][0]" : "makeOne"};
            const makeThird = () => ${third}, makeSibling = () => ${subject.includes("new") ? subject.replace(/Point|Wide/, "$&(true)") : third};
            const constant = ${form === "constant" ? "make()" : "null"}, ${sites.map((site, i) => `site${i} = ${site}`)};
            function callee(${parameters}, mask) { if (!mask) return; ${runsInCallee(form) ? body : ""} }
            function hot(${parameters}, mask, turns, entry) { entry.tier = currentTier(); ${runsInCallee(form) ? callOfCallee : body} }
            [Point, Wide].forEach(func => ${form === "born"} || noDFG(func));
            return {
                hot, callee, below, describePrivate, makeOne, make, makeSibling, makeThird, constant, prototypes: [null, base, otherBase, Array.prototype], helpers: [set, get, has, remove],
                sites: [${sites.map((_, i) => `site${i}`)}], cold: [${sites}], steps: [${steps.map(step => `(o, flag) => ${step}`)}],
            };
        })()`.replaceAll("IN_TIER", "isInTier() || below.calls++").replace(/\b[XYZM]\b/g, `$&_${++scripts}`));
        noInline(code.hot);
        for (const func of [code.makeOne, code.make, code.makeSibling, code.makeThird, ...code.cold, ...code.steps]) {
            noDFG(func);
            noInline(func);
        }
        // Only then does it matter which thread makes the change, and looks at the object afterwards.
        code.asChanger = /restrict/.test(steps) ? onChanger : func => func();
        code.indexingMode = $vm.indexingMode(code.make());
        return code;
    }

    const indexInWarmUp = 1, indexInRace = 3;
    const lastEntry = { tier: 0 };

    const idle = () => { }, busy = () => { };
    function makeFlag(object)
    {
        const flag = { on: 0, object, self: null, state: idle, idle, busy };
        return flag.self = flag;
    }

    function attempt(func, ...operands)
    {
        try {
            return func(...operands);
        } catch (error) {
            return error.name;
        }
    }

    const show = value => typeof value === "function" ? value.name : Object(value) === value ? "object" : String(value);

    function describeOutcome(code, object, ours, theirs)
    {
        const isRefused = code.asChanger === onChanger && typeof attempt(Reflect.ownKeys, object) === "string";
        return `${ours.map(show)} / ${theirs.map(show)} /${code.asChanger(() => describeObject(code, object))}${isRefused ? " restricted" : ""}`;
    }

    function describeObject(code, object)
    {
        let text = code.describePrivate(object);
        for (const key of Reflect.ownKeys(object)) {
            const { value, get, writable, enumerable, configurable } = Object.getOwnPropertyDescriptor(object, key);
            text += ` ${enumerable ? "" : "~"}${key[1] === "_" ? key[0] : key}${configurable ? "" : "!"}${writable ? "=" : ":"}${show(get ?? value)}`;
        }
        return `${text} on ${["null", "base", "otherBase", "Array"][code.prototypes.indexOf(Object.getPrototypeOf(object))]}${Object.isExtensible(object) ? "" : " closed"}`;
    }

    const holdsValue = (object, key) => "value" in (Object.getOwnPropertyDescriptor(object, key) ?? { });

    // Stands in for the object. A retired value is of no use to a thread that has replaced or deleted the property itself.
    const viewWithRetired = (object, retired, readsRetired) => new Proxy({ }, {
        get: (_, key) => readsRetired && retired.has(key) ? retired.get(key) : object[key],
        set(_, key, value) {
            object[key] = value;
            if (holdsValue(object, key))
                retired.delete(key);
            return true;
        },
        deleteProperty(_, key) {
            retired.delete(key);
            return delete object[key];
        },
    });

    function outcomesOf(program, callsAgain, mayReadRetired, mayOverlap)
    {
        const { operations, steps, form } = program;
        const count = operations.length * (form === "loop" ? 2 : 1);
        const outcomes = new Set;
        const placeOverwrittenBy = text => !mayReadRetired || /delete|restrict/.test([steps, operations]) ? undefined : /\b[opq](\.[XY]) = |^(setPrivate)/.exec(text)?.slice(1).join();
        const restriction = steps.findIndex(step => /restrict/.test(step));
        let code;

        // A schedule has an s for a step, an o for an operation, and an r for one that reads what has been retired.
        // A u is a step that overwrites a value while our last store to it is still in the processor's buffer, which later loads pass. So ours stays.
        // A w is an operation that was under way during Thread.restrict(), and may finish later (see Threads.md). So all before it came before that step.
        // That takes a meeting which has given up. Code that waits between two nodes must not find what the owner stores.
        function run(schedule, object, flag)
        {
            const ours = [], theirs = [], retired = new Map;
            let hasThrown = false, buffered;
            for (const letter of schedule) {
                if (letter === "s" || letter === "u") {
                    const isSamePlace = buffered && buffered.place === placeOverwrittenBy(steps[theirs.length]);
                    code.asChanger(() => {
                        const before = mayReadRetired ? Object.entries(object).filter(([key]) => holdsValue(object, key)) : [];
                        theirs.push(attempt(code.steps[theirs.length], object, flag));
                        before.forEach(([key, value]) => holdsValue(object, key) || retired.set(key, value));
                    });
                    if (isSamePlace && letter === "u")
                        buffered.store(object, object);
                    else if (isSamePlace)
                        buffered = undefined;
                } else if (letter === "w" && !hasThrown) {
                    ours.push(onChanger(() => attempt(code.cold[ours.length % operations.length], object, object, flag, indexInRace, ours.at(-1))));
                    hasThrown = /Error$/.test(show(ours.at(-1)));
                } else if (!hasThrown) {
                    const site = ours.length % operations.length;
                    const view = retired.size && /\b[pq]\.[XYZM]\b/.test(operations[site]) ? viewWithRetired(object, retired, letter === "r") : object;
                    try {
                        ours.push(code.cold[site](view, view, flag, indexInRace, ours.at(-1)));
                    } catch (error) {
                        ours.push(error.name);
                        hasThrown = true;
                    }
                    const place = operations[site].includes("?") && ours.at(-2) !== undefined ? undefined : placeOverwrittenBy(operations[site]);
                    if (place || / = |push|pop|Atomics/.test(operations[site]))
                        buffered = place && { place, store: code.cold[site] };
                    // This counts as a call. A loop need not poll in every turn.
                    if (/Atomics/.test(operations[site]))
                        retired.clear();
                }
            }
            return describeOutcome(code, object, ours, theirs);
        }

        (function extend(schedule, left, stepsLeft) {
            if (stepsLeft)
                extend(schedule + "s", left, stepsLeft - 1);
            if (stepsLeft && placeOverwrittenBy(steps.at(-stepsLeft)) && operations.some(placeOverwrittenBy))
                extend(schedule + "u", left, stepsLeft - 1);
            if (left)
                extend(schedule + "o", left - 1, stepsLeft);
            if (left && mayReadRetired && stepsLeft < steps.length && /\b[pq]\.[XYZM]\b(?! =)/.test(operations[(count - left) % operations.length]))
                extend(schedule + "r", left - 1, stepsLeft);
            const stepsSinceRestriction = steps.length - stepsLeft - restriction;
            if (left && mayOverlap && stepsSinceRestriction > 0 && schedule.endsWith("s".repeat(stepsSinceRestriction)))
                extend(schedule + "w", left - 1, stepsLeft);
            if (left || stepsLeft)
                return;
            if (!code || program.changesRealm)
                code = compile(program);
            const object = code.make(), flag = makeFlag(object);
            outcomes.add(run(schedule, object, flag) + (callsAgain ? `, then ${run("o".repeat(count), object, flag)}` : ""));
        })("", count, steps.length);
        return outcomes;
    }

    // Returns a function that makes the next call of the warm-up, and says whether it ran in the tier.
    function warmerOf(code, { form, ages, steps })
    {
        const stepsOnObject = code.steps.filter((_, i) => /\bo\b/.test(steps[i]));
        function subjectOf(age, round, site = 0)
        {
            const object = age.startsWith("mixed") && round & 1 ? code.makeSibling() : code.make(), flag = makeFlag(object);
            const changeAt = age.endsWith("new") || (age === "both" && round & 1) ? (round & 2 ? 0 : site) : -1;
            for (let i = 0; i <= site; ++i) {
                if (i === changeAt)
                    code.asChanger(() => stepsOnObject.forEach(step => attempt(step, object, flag)));
                if (i < site)
                    attempt(code.cold[i], object, object, flag, indexInWarmUp);
            }
            return object;
        }
        function call(p, q, mask = -1)
        {
            const array = callHot(code, p, q, makeFlag(p), indexInWarmUp, mask);
            if (typeof array === "string")
                throw new Error(`uncaught ${array} in the warm-up`);
            code.hasThrown ||= !!array?.[array.length - 1];
            // An array's profile learns of a second kind by exits. Some code never stops exiting.
            return lastEntry.tier >= requiredTier && (!array || array[0] || code.hasThrown || round > 2000);
        }

        for (let round = 0; runsInCallee(form) && round < 24; ++round) {
            const p = form === "inlined" ? code.makeThird() : subjectOf(ages[0], round);
            code.callee(p, form === "callee" ? subjectOf(ages[1], round) : p, makeFlag(p), indexInWarmUp, round % 3);
        }
        for (let round = 0; form === "inlined" && round < 24; ++round) {
            code.sites.forEach((site, i) => {
                const object = round % 3 ? subjectOf(ages[i], round, i) : code.makeThird();
                attempt(site, object, object, makeFlag(object), indexInWarmUp);
            });
            // The profile of an array has room for one sample, which a collection takes in.
            if (round > 21 && code.indexingMode !== "NonArray")
                edenGC();
        }
        for (let round = 0; form === "helper" && round < 24; ++round) {
            const object = code.makeThird();
            code.helpers.forEach(helper => helper(object, round & 1 ? "odd" : "even", 1));
        }
        let round = 0, unused;
        return () => {
            ++round;
            if (form === "guarded") {
                const site = round % ages.length, object = subjectOf(ages[site], Math.floor(round / ages.length), site);
                return call(object, object, 1 << site);
            }
            if (runsInCallee(form))
                return call(unused ??= code.make(), unused, 0);
            const p = subjectOf(ages[0], round);
            return call(p, ages[0] === ages[1] ? p : subjectOf(ages[1], round));
        };
    }

    const words = new Int32Array(new SharedArrayBuffer(16));
    const [countdown, request, patience, isAwake] = [0, 1, 2, 3];
    const [requested, over, begun] = [1, 2, 3];
    // A job can return the number of gaps after which it wants to run again.
    let job, errorOfJob;

    function runChanger()
    {
        for (let state, spins = 0; (state = Atomics.load(words, request)) !== over;) {
            if (state) {
                let gaps = 0;
                try {
                    gaps = job() ?? 0;
                } catch (error) {
                    errorOfJob = error;
                }
                Atomics.store(words, countdown, gaps);
                Atomics.store(words, request, 0);
                spins = 0;
            } else if (!words[isAwake] || ++spins > 30000) {
                // Nothing notifies it of a meeting.
                Atomics.wait(words, isAwake, 0);
                if (spins > 30000)
                    Atomics.wait(words, request, 0, 0.01);
            }
        }
    }

    function setAwake(value)
    {
        Atomics.store(words, isAwake, value);
        Atomics.notify(words, isAwake);
    }

    function waitForChanger()
    {
        for (let state, spins = 0; state = Atomics.load(words, request);) {
            if (++spins > 3000)
                Atomics.wait(words, request, state, 0.01);
        }
        if (errorOfJob)
            throw errorOfJob;
    }

    function onChanger(func)
    {
        let result;
        job = () => void (result = func());
        Atomics.store(words, request, requested);
        if (!words[isAwake])
            setAwake(1);
        waitForChanger();
        return result;
    }

    // Only what is compiled in here gets meetings. Returns the name of an error that is thrown.
    function withMeetings(func, operands)
    {
        $vm.meetBetweenNodes(words);
        try {
            return func.apply(undefined, operands);
        } catch (error) {
            return error.name;
        } finally {
            $vm.meetBetweenNodes();
        }
    }

    function callWithMeetings(func, operands, gap, atMeeting, lateInARow = 0)
    {
        let didMeet = false;
        job = () => {
            didMeet = true;
            return atMeeting();
        };
        Atomics.store(words, countdown, gap);
        const milliseconds = 20 << Math.min(lateInARow, 6);
        Atomics.store(words, patience, milliseconds);
        // A meeting gives up after that time. It also ends early for a change that has to stop this thread, and then another try would do no better.
        const start = preciseTime(), result = withMeetings(func, operands), seconds = preciseTime() - start, wasInTime = didMeet && seconds < milliseconds / 1000;
        waitForChanger();
        Atomics.store(words, countdown, 0);
        // In less than a millisecond meet() in DFGSharedHeap.cpp only gives up for an array that a loop of the FTL holds to overwrite it.
        return { result, didMeet, wasLate: didMeet && !wasInTime, mayHaveGivenUp: didMeet && seconds >= 0.001 };
    }
    noDFG(withMeetings);
    noInline(withMeetings);

    // The call begins at a random time while the job is expected to run. The span settles where one call in six comes too late.
    let spanOfRace = 100;
    function callInRace(func, operands, atOnce)
    {
        let hasBegun = false;
        job = () => {
            hasBegun = true;
            atOnce();
        };
        let spins = Math.random() * spanOfRace | 0;
        Atomics.store(words, request, requested);
        while (spins--)
            Atomics.load(words, isAwake);
        const isInTime = !!Atomics.load(words, request), result = attempt(func, ...operands), didMeet = isInTime && hasBegun;
        waitForChanger();
        spanOfRace = isInTime ? Math.min(spanOfRace * 1.02, 20000) : spanOfRace * 0.9 + 1;
        return { result, didMeet };
    }

    // In these two the threads change places, since only the main one can be stepped. That needs Linux on x86-64.
    function stepThrough(func)
    {
        $vm.meetBetweenInstructions?.(words, true, true);
        try {
            func();
        } finally {
            $vm.meetBetweenInstructions?.();
        }
    }
    noDFG(stepThrough);
    noInline(stepThrough);

    // The call is made while this thread stands at that instruction of one of the steps, or else behind that step.
    function callAtInstruction(func, operands, steps, stepped, place)
    {
        let result, left;
        const call = () => void (result = attempt(func, ...operands));
        steps.forEach((step, i) => {
            if (i !== stepped)
                return step();
            job = () => (Atomics.store(words, request, begun), call());
            Atomics.store(words, countdown, place);
            stepThrough(step);
            waitForChanger();
            if (left = Atomics.exchange(words, countdown, 0))
                onChanger(call);
        });
        return { results: [result], stepsBefore: [stepped + !!left], didMeet: !left, instructions: place - left };
    }

    // Calls are made all through the steps: after each so many instructions for up to three seconds, or without a stride in a free loop. Returns the results that differ from the one before.
    function callThroughout(func, operands, steps, stride)
    {
        const results = [], stepsBefore = [], progress = new Int32Array(3), [calls, callsInTier, stepsMade] = [0, 1, 2];
        function call()
        {
            const made = Atomics.load(progress, stepsMade), result = attempt(func, ...operands), last = made === stepsBefore.at(-1) ? results.at(-1) : undefined;
            if (results.length < 100 && (typeof result === "string" ? result !== last : result.some((value, i) => !Object.is(value, last?.[i])))) {
                results.push(result);
                stepsBefore.push(made);
            }
            Atomics.add(progress, callsInTier, result[1] === true);
            Atomics.add(progress, calls, 1);
        }

        if (stride && $vm.meetBetweenInstructions) {
            for (const step of steps) {
                const deadline = preciseTime() + 3;
                job = () => (Atomics.store(words, request, begun), call(), preciseTime() < deadline ? stride : 0);
                Atomics.store(words, countdown, stride);
                stepThrough(step);
                waitForChanger();
                Atomics.add(progress, stepsMade, 1);
            }
            onChanger(call);
            Atomics.store(words, countdown, 0);
            return { results, stepsBefore, didMeet: progress[callsInTier] > 1 };
        }

        job = () => {
            while (Atomics.load(progress, stepsMade) < steps.length)
                call();
        };
        Atomics.store(words, request, requested);
        while (Atomics.load(progress, calls) < 3 && Atomics.load(words, request)) { }
        const before = Atomics.load(progress, callsInTier);
        let didMeet;
        for (const step of steps) {
            step();
            didMeet = Atomics.load(progress, callsInTier) > before;
            Atomics.add(progress, stepsMade, 1);
        }
        waitForChanger();
        return { results, stepsBefore, didMeet };
    }

    const operandsOfHot = (p, q, flag, index, mask) => [p, q, flag, index, mask, 2, lastEntry];
    const callHot = (code, ...operands) => withMeetings(code.hot, operandsOfHot(...operands));

    // The array belongs to a realm whose prototypes may have been changed.
    function resultsIn(array)
    {
        if (typeof array === "string")
            return [`uncaught ${array}`];
        const results = [];
        for (let i = 1; i < array.length; ++i) {
            if (array[i] !== null)
                results.push(array[i]);
        }
        return results;
    }

    // The first meeting is at the gap. While steps are left, another one follows after the distance.
    function meetAt(code, { form, isUnfired, operations, steps }, gap, distance, stepsAtOnce, isMadeByChanger, lateInARow)
    {
        const object = code.constant ?? (isMadeByChanger ? onChanger(code.make) : code.make());
        if ($vm.indexingMode(object) !== code.indexingMode)
            throw new Error(`the subject has become an ${$vm.indexingMode(object)}`);
        const flag = makeFlag(form === "born" ? null : object), theirs = [];
        function change(upTo)
        {
            while (flag.object && theirs.length < upTo)
                theirs.push(attempt(code.steps[theirs.length], flag.object, flag));
        }
        code.below.calls = 0;
        const { result: array, didMeet, wasLate, mayHaveGivenUp } = callWithMeetings(code.hot, operandsOfHot(object, object, flag, indexInRace, -1), gap, () => {
            const { calls } = code.below;
            change(Math.min(theirs.length + stepsAtOnce, code.steps.length));
            code.below.calls = calls;
            return theirs.length < code.steps.length ? distance : 0;
        }, lateInARow);
        const { tier } = lastEntry, endedInTier = array[0] === true && !code.below.calls;
        if (theirs.length < code.steps.length)
            onChanger(() => change(code.steps.length));
        let outcome = describeOutcome(code, flag.object, resultsIn(array), theirs);

        // Code that never notices the change looks as if it had come first. The call can cost an exit, so code that is used again only makes it once.
        const callsAgain = form !== "born" && (isUnfired || !didMeet);
        if (callsAgain)
            outcome += `, then ${describeOutcome(code, object, resultsIn(callHot(code, object, object, flag, indexInRace, -1)), [])}`;
        const mayOverlap = /restrict/.test(steps) && (mayHaveGivenUp || (requiredTier > 2 && form === "loop" && /\] = /.test(operations)));
        return { didMeet, wasLate, tier, endedInTier, callsAgain, mayOverlap, outcome };
    }

    // A loop that makes its next index of the string it has popped need not get to the tier.
    const mayStayCold = ({ form, subject, operations }) => form === "loop" && subject.includes(`"three"`)
        && operations.some((operation, i) => operation.includes("(r | 0)") && operations.at(i - 1).endsWith(".pop()"));

    // Returns the verdict, and what led to it.
    function search(program, counts)
    {
        const { number, knownOutcomes, form, steps, isUnfired } = program;
        const allows = ({ outcome, callsAgain, mayOverlap }, mayReadRetired) =>
            knownOutcomes.getOrInsertComputed(`${form === "loop"} ${callsAgain} ${mayReadRetired} ${mayOverlap}`, () => outcomesOf(program, callsAgain, mayReadRetired, mayOverlap)).has(outcome);
        let code, verdict = ["exits"];

        function prepare()
        {
            code = compile(program);
            if (!isUnfired) {
                const object = code.make();
                code.steps.forEach(step => attempt(step, object, makeFlag(object)));
            }
            setAwake(0);
            const warm = warmerOf(code, program);
            let inARow = 0;
            for (let i = 0; i < 200000 && inARow < 4; ++i)
                inARow = warm() ? inARow + 1 : 0;
            setAwake(1);
            return inARow === 4;
        }

        const ways = [...steps.map((_, i) => [steps.length - i, false]), ...isUnfired ? [] : [[steps.length, true]]];
        for (const [stepsAtOnce, isMadeByChanger] of ways) {
            for (let gap = 1, lateInARow = 0; ; ++gap) {
                const isFresh = !code || isUnfired;
                if (isFresh && !prepare())
                    return mayStayCold(program) ? [verdict[0], verdict[1] ?? "and stays cold"] : ["cold", "in the warm-up"];
                const distance = stepsAtOnce < steps.length ? 1 + (number + gap * 3) % 8 : 0;
                const meeting = meetAt(code, program, gap, distance, stepsAtOnce, isMadeByChanger, lateInARow);
                counts.meetings += meeting.didMeet;
                if (!allows(meeting, false)) {
                    verdict = [allows(meeting, true) ? "retired" : "wrong", `${meeting.outcome} at gap ${gap}${distance ? `+${distance}` : ""}`];
                    if (verdict[0] === "wrong")
                        return verdict;
                } else if (meeting.didMeet && !meeting.wasLate && meeting.endedInTier && verdict[0] === "exits")
                    verdict = ["right"];
                // A meeting only waits so long for the other thread to be scheduled.
                lateInARow = meeting.wasLate ? lateInARow + 1 : 0;
                if (lateInARow > 15)
                    return ["cold", `and the other thread is never in time at gap ${gap}`];
                if (lateInARow) {
                    --gap;
                    continue;
                }
                // Exits or a watchpoint may have thrown the code away. Fresh code has only failed a test of its arguments.
                if (meeting.tier < requiredTier && !isFresh) {
                    code = undefined;
                    --gap;
                    continue;
                }
                if (!meeting.didMeet && gap === 1)
                    return ["cold", "and has no meeting"];
                if (!meeting.didMeet)
                    break;
            }
        }
        return verdict;
    }

    // `only` is matched against the description of a program, which is printed before it runs if the search is `verbose`.
    function searchInterleavings(name, { first = 0, count = Infinity, stride = 1, only = /./, verbose = false } = { })
    {
        const counts = { right: 0, exits: 0, retired: 0, cold: 0, wrong: 0, meetings: 0 }, failures = [];
        if (jscOptions()[`maximumFunctionForCallInlineCandidateBytecodeCostFor${tierNames[requiredTier]}`] < 500)
            throw new Error("the callees are too large to be inlined");
        words.fill(0);
        errorOfJob = undefined;
        const space = spaces[name];
        let description;
        const changer = new Thread(runChanger);
        try {
            for (let number = first; number < Math.min(first + count * stride, space.size); number += stride) {
                description = `${name} #${number}`;
                // To draw a random program runs code too.
                if (verbose)
                    printErr(description);
                const program = space.programAt(number);
                description += ` | ${space.describe(program)}`;
                if (!only.test(description))
                    continue;
                if (verbose)
                    printErr(description);
                const [verdict, detail = ""] = space.search(program, counts);
                counts[verdict]++;
                if (verbose)
                    printErr(`  ${verdict} ${detail}`);
                if (verdict === "wrong" || verdict === "cold")
                    failures.push(`${description} | ${verdict} ${detail}`);
            }
        } catch (error) {
            failures.push(`${description} | threw ${error}`);
        }
        Atomics.store(words, request, over);
        setAwake(1);
        changer.join();
        if (failures.length)
            throw new Error(`these programs failed:\n${failures.join("\n")}`);
        return counts;
    }

    return { searchInterleavings, spacesOfInterleavings: Object.fromEntries(Object.entries(spaces).map(([name, space]) => [name, space.size])) };
})();
