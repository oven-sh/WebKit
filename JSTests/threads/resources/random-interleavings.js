// The space "random" of interleavings.js. A program's number seeds everything about it: the kinds of its objects, its operations, the steps of the
// other thread, how the compiler comes by each object, what each site has seen, the loop, and the gaps. A program that fails is reduced.
//
// A meeting shows neither what happens inside a node nor what B3 or the processor reorders. So the spaces "racing" let the two threads run freely.
// The spaces "first fires" have new code and intact watchpoints in each trial, and run the function in the middle of a step.

function randomFrom(seed)
{
    const below = limit => {
        let bits = seed = seed + 0x9e3779b9 | 0;
        bits = Math.imul(bits ^ bits >>> 16, 0x21f0aaad);
        bits = Math.imul(bits ^ bits >>> 15, 0x735a2d97);
        return ((bits ^ bits >>> 15) >>> 0) % limit;
    };
    return { below, pick: list => list[below(list.length)], percent: chance => below(100) < chance };
}

function makeRandomSpaces({ onChanger, setAwake, withMeetings, callWithMeetings, callInRace, callAtInstruction, callThroughout })
{
    // A number in front of a choice is its weight.
    const choices = ([text]) => text.trim().split(/\s*\n\s*| +; +/).flatMap(choice => {
        const [, weight = 1, rest] = /^(?:(\d+): )?(.*)/.exec(choice);
        return Array(+weight).fill(rest);
    });

    // A, B and C are the first values of an object. o is the object, K a key and V a new value. Each read, write and change is one access.
    // A scan is several, and only has to return values that the object has held. An overwrite can be passed by later loads.
    const aspects = {
        named: {
            kinds: choices`
                6: new Point(A, B, isSibling) ; 3: new Wide(A, B, isSibling) ; 3: isSibling ? { other: 0, Y: B, X: A } : { X: A, Y: B } ; named(Object.create(null))
                $vm.toCacheableDictionary(new Point(A, B)) ; $vm.toUncacheableDictionary(new Wide(A, B)) ; named(function () { }) ; named(new Error)
                Object.create(new Point(A, B)) ; Object.defineProperty(new Point(A, B), "X", { get: getter, set: setter }) ; Object.assign(new Point(A, B), { M: C })`,
            keys: choices`4: X ; 2: Y ; 3: Z ; 2: M`,
            firstValues: { X: 1, Y: 2 },
            reads: choices`
                20: o.K ; 4: "K" in o ; 2: Object.hasOwn(o, "K") ; 2: get(o, "K") ; has(o, "K") ; Reflect.get(o, "K") ; o instanceof Point
                Object.getPrototypeOf(o) ; Object.keys(o).length ; Atomics.load(o, "K") ; 2: opaque(base).K ; Object.getPrototypeOf(opaque(base))`,
            overwrites: choices`6: o.K = V ; set(o, "K", V)`,
            writes: choices`5: delete o.K ; remove(o, "K") ; Atomics.exchange(o, "K", V) ; Reflect.defineProperty(o, "K", { value: V, writable: true, configurable: true })`,
            changes: choices`
                5: o.W = V ; 2: Object.defineProperty(o, "K", { get: otherGetter, set: setter, configurable: true }) ; Object.defineProperty(o, "K", { writable: false })
                2: Object.setPrototypeOf(o, otherBase) ; 2: base.K = V ; delete base.K ; otherBase.K = V ; o[0] = V ; $vm.toUncacheableDictionary(o) ; $vm.flattenDictionaryObject(o)
                Object.assign(o, { added: 0, K: V, m: 0, n: 0, p: 0, q: 0 }) ; Object.defineProperty(o, "K", { value: V, enumerable: false }) ; 2: delete o.K ; 2: base.__defineSetter__("K", setter) ; base.__proto__ = otherBase`,
            scans: choices`Object.values({ ...o }) ; Object.values(Object.assign({ }, o)) ; forIn(o)`,
        },
        elements: {
            kinds: choices`
                4: [A, B, C] ; 4: [opaque(A), B, C] ; 8: withRoom([A, B, C]) ; 2: withRoom([A, , C]) ; [] ; new Array(3) ; withStorage([A, B, C]) ; List.of(A, B, C)
                { 0: A, 1: B, 2: C, length: 3, __proto__: Array.prototype }`,
            keys: choices`4: 0 ; 2: 2 ; 2: 3 ; 4: turn ; 2: index`,
            firstValues: [1, 2, 3],
            reads: choices`12: o[K] ; 8: o.length ; 2: K in o ; get(o, K) ; Object.hasOwn(o, K) ; Array.isArray(o) ; o.indexOf(C)`,
            overwrites: choices`6: o[K] = V ; set(o, K, V)`,
            writes: choices`8: o.push(V) ; 4: o.pop() ; o.shift() ; o.unshift(V) ; o.length = K ; delete o[K] ; Atomics.exchange(o, K, V)`,
            changes: choices`
                4: o.push(V) ; 2: o[12] = V ; o.length = 0 ; o.length = 20 ; o.W = V ; withStorage(o) ; o.splice(0, 2).length ; o.reverse() ; o.fill(V)
                o.sort() ; o.copyWithin(0, 1) ; o.splice(1, 0, V).length
                Object.defineProperty(o, K, { get: getter, set: setter, configurable: true }) ; Object.defineProperty(o, "length", { writable: false })`,
            scans: choices`[...o] ; o.slice() ; forOf(o) ; forIn(o) ; listOf(...o) ; listOf.apply(null, o) ; [].concat(o) ; o.map(itself) ; firstTwo(o) ; [o.at(-1), ...o]`,
        },
        arguments: {
            kinds: choices`2: directArguments(A, B, C) ; scopedArguments(A, B, C) ; clonedArguments(A, B, C)`,
            keys: choices`0 ; 2 ; 3 ; turn`,
            reads: choices`2: o[K] ; o.length`,
            overwrites: choices`o[K] = V`,
            writes: choices`o.length = K ; delete o[K]`,
            changes: choices`Object.defineProperty(o, K, { get: getter, set: setter, configurable: true })`,
            scans: choices`[...o] ; listOf.apply(null, o)`,
        },
        typed: {
            kinds: choices`
                2: Int32Array.of(1, 2, 3) ; Float64Array.of(1, 2, 3) ; new Int32Array(new ArrayBuffer(12)).fill(1) ; 2: new Int32Array(new ArrayBuffer(12, { maxByteLength: 32 })).fill(1)
                new Int32Array(new SharedArrayBuffer(12, { maxByteLength: 32 })).fill(1)`,
            keys: choices`3: 0 ; 2 ; 3 ; turn`,
            reads: choices`6: o[K] ; 3: o.length ; o.byteLength ; K in o ; Atomics.load(o, K)`,
            overwrites: choices`o[K] = V`,
            writes: choices`Atomics.exchange(o, K, V) ; Atomics.add(o, K, 1)`,
            changes: choices`o.buffer.byteLength ; o.buffer.transfer().byteLength ; o.buffer.resize(4) ; o.buffer.resize(16) ; o.buffer.grow(16)`,
            type: "integer",
        },
        private: {
            kinds: choices`new Stamp(new Point(A, B, isSibling), C) ; new Stamp(new Wide(A, B, isSibling), C) ; new Stamp({ }, C)`,
            reads: choices`4: getPrivate(o) ; isLate(o) ; isBranded(o)`,
            firstValues: { "": 3 },
            overwrites: choices`setPrivate(o, V)`,
            writes: choices`new Late(o) ; new Branded(o)`,
            changes: choices`o.W = V ; delete o.X`,
            state: "[getPrivate(o), isLate(o), isBranded(o)]",
        },
        scope: {
            kinds: choices`makeScope(A)`,
            reads: choices`o.read()`,
            firstValues: { "": 1 },
            overwrites: choices`o.write(V)`,
            state: "[o.read()]",
        },
        map: {
            kinds: choices`3: new Map([[1, A], [thing1, B]]) ; new Map ; new WeakMap([[thing1, A]])`,
            keys: choices`2: thing1 ; thing2`,
            reads: choices`3: o.get(K) ; 2: o.has(K) ; o.size`,
            writes: choices`3: o.set(K, V) ; o.delete(K)`,
            changes: choices`o.clear?.() ; o.set(thing3, V)`,
            scans: choices`forOf(o.values?.() ?? [])`,
            state: "[o.size, o.get(thing1), o.get(thing2)]",
        },
        set: {
            kinds: choices`new Set([1, "s"])`,
            keys: choices`1 ; 2 ; "s"`,
            reads: choices`2: o.has(K) ; o.size`,
            writes: choices`o.add(K) ; o.delete(K) ; o.clear()`,
            state: "[...o]",
        },
        date: { kinds: choices`new Date(1)`, reads: choices`o.getTime() ; o.getUTCMilliseconds()`, overwrites: choices`o.setTime(V)`, type: "integer", state: "[o.getTime()]" },
        // This is not drawn, since a thread reads the lastIndex that it has stored itself.
        regExp: { state: "[o.lastIndex]" },
        // There is one of each of these for a script.
        variable: { kinds: choices`{ }`, keys: choices`2: variable ; G ; globalThis.G`, firstValues: { variable: 1, G: 1 }, reads: choices`K`, overwrites: choices`K = V`, type: "integer", state: "[variable, G]" },
        // H is declared with `var`.
        global: {
            kinds: choices`{ }`,
            keys: choices`2: H ; G`,
            reads: choices`3: K ; globalThis.K`,
            overwrites: choices`3: K = V ; globalThis.K = V`,
            changes: choices`
                2: void Object.defineProperty(globalThis, "K", { value: V, writable: false }) ; void Object.defineProperty(globalThis, "K", { writable: false }) ; void Object.freeze(globalThis)
                void Object.defineProperty(globalThis, "K", { value: V })`,
            type: "integer",
            state: "[H, G, variable]",
        },
    };
    const namesOfAspects = choices`20: named ; 12: elements ; 2: typed ; 2: private ; 2: variable ; 2: global ; scope ; arguments ; map ; set ; date`;
    const changesOfAny = choices`3: Object.freeze(o) ; Object.seal(o) ; Object.preventExtensions(o) ; void edenGC()`;
    // The others cannot be restricted, or are used through methods, of which only the lookup is refused.
    const changesOfRestrictable = [...changesOfAny, ...choices`3: Thread.restrict(o)`];
    const uses = choices`20: $ ; ($, 0) ; typeof ($) ; ($) === undefined ; ($) | 0 ; ($) * 0.5 ; ($)?.id`;
    const valuesOfType = { integer: n => `${n}`, double: n => `${n}.5`, string: n => `"s${n}"`, thing: n => n < 4 ? `thing${n}` : `{ id: ${n} }`, link: n => "ba"[n & 1] };
    const types = choices`5: integer ; 2: double ; string ; 3: thing`;

    // Programs that have failed, or have been misjudged: objects, operations, steps, and what a reference has seen. Each runs in eight ways.
    const pinned = `
        named integer new Point(A, B) | a0.X = 10; a0.Y = 11 | delete a.Y; a.X = 12
        named integer new Point(A, B) | a0.X | base.X = 10; delete a.X | a0:0,2
        named thing new Point(A, B) | a0.X; a1.X; a0.X; a1.X | a.X = thing2; a.X = thing1
        scope thing makeScope(A) | loop: a0.read(); loop: a1.read() | a.write(thing2); a.write(thing1)
        named integer new Point(A, B); map integer new Map | b0.delete(1); a0.X; b0.delete(2); a0.X | a.X = 10; b.set(2, 11)
        named integer new Point(A, B); map integer new Map([[thing1, A]]) | b0.set(thing1, 10); a0.X; b0.set(thing1, 11); a0.X | a.X = 12; b.set(thing1, 13)
        named integer new Point(A, B); set integer new Set | b0.add(1); a0.Z; b0.delete(1); a0.Z | a.Z = 10; b.clear()
        regExp integer /a/ | a0.lastIndex | Thread.restrict(a); a.lastIndex = 10
        arguments integer directArguments(A, B, C); named integer new Point(A, B) | loop: a0.length; loop: b0.Z | a.length = 0; b.Z = 10 | b0:2
        named integer new Point(A, B) | a0.X | Thread.restrict(a); base.Y = 10; void edenGC()
        elements thing withRoom([A, B, C]); named integer new Point(A, B) | loop: a0[0] = thing1; loop: b0.X; loop: a0[0]; loop: a0.length | a.push(thing1); b.X = 10
        named integer named({ }); named integer new Point(A, B) | b0.X; a0.Y = 10; "Z" in (a0); b0.X | b.X = 11; a.Z = 12 | a0:2,2'
        constant named integer { X: A, Y: B }; named integer { Z: A } | a0.Y; b0.Z; a0.X | a.W = 10; a.X = 11; b.Z = 12
        named integer new Point(A, B) | a0.Z?.id | a.Z = 10; a.Z = 11.5 | a0:0,2
        elements thing withRoom([A, B, C]) | loop: a0[0]; loop: a0.length | a.shift() | a0:0,1
        ${["reverse()", "splice(0, 1).length", "unshift(10)", "sort()", "copyWithin(0, 1)", "fill(10)"].map(call => `elements integer withRoom([C, B, A]) | loop: a0[0]; loop: a0[1]; loop: a0[2]; loop: a0.length | a.${call} | a0:0,1`).join("\n")}
        named integer new Point(A, B); named integer new Point(A, B) | delete a0.X; b0.X; delete a0.X; b0.X | b.X = 10; Atomics.exchange(a, "X", 11)
        named integer new Point(A, B); scope integer makeScope(A) | b0.write(10); delete a0.Z | a.Z = 11; b.read()
        global integer { } | H = 10 | void Object.defineProperty(globalThis, "H", { value: 11, writable: false })
        elements thing withRoom([A, B, C]); named integer new Point(A, B) | a0[0]; b0.X; a0[0] | a[0] = thing2; b.X = 10
        named double new Point(A, B); named integer new Point(A, B) | loop: b0.X; loop: Math.sin(a0.X) | a.X = 10.5; b.X = 11
        named integer new Point(Int32Array.of(A), B); named integer new Point(A, B) | loop: b0.X; loop: a0.X[0] | a.X = Int32Array.of(10); b.X = 11`.trim().split(/\n */);
    const pinnedFirstFires = `
        constant named integer { X: A, Y: B } | a1.X; a0.X | Object.assign(a, { added: 0, X: 10, m: 0, n: 0, p: 0, q: 0 })
        named integer new Point(A, B) | Object.getPrototypeOf(opaque(base)); a0.Z | base.__proto__ = otherBase
        constant named integer new Point(A, B) | "X" in (a1); a0.X; a1.X | delete a.X
        named integer new Point(A, B); named integer { X: A } | b0.X; a0.Z = 10 | base.__defineSetter__("Z", setter); b.X = 11`.trim().split(/\n */);

    // Only what a script names is declared in it.
    const declarations = `
        const thing1 = { id: 1 }, thing2 = { id: 2 }, thing3 = { id: 3 };
        const getter = () => 5, otherGetter = () => 6, setter = () => { }, itself = value => value, listOf = (...values) => values;
        const opaque = value => value; noInline(opaque);
        const get = (o, key) => o[key], set = (o, key, value) => o[key] = value, has = (o, key) => key in o, remove = (o, key) => delete o[key];
        const Point = function (x, y, isSibling) { this.X = x; if (isSibling) this.other = 0; this.Y = y; }; Point.prototype = base;
        const Wide = function (x, y, isSibling) { Object.assign(this, { e: 0, f: 0, g: 0, h: 0, i: 0, j: 0, k: 0, l: 0 }, new Point(x, y, isSibling)); }; Wide.prototype = base;
        const withRoom = o => (o.push(o[0], o[0], o[0]), o.length = 3, o), withStorage = o => (ensureArrayStorage(o), o); noDFG(withRoom); noInline(withRoom);
        const fence = new Int32Array(1);
        const List = class extends Array { };
        const forIn = o => { const values = []; for (const key in o) values.push(o[key]); return values; };
        const forOf = o => { const values = []; for (const value of o) values.push(value); return values; }, firstTwo = ([first, second]) => [first, second];
        const directArguments = function (x) { return arguments; }, scopedArguments = function (x) { () => x; return arguments; }, clonedArguments = function () { "use strict"; return arguments; };
        const Given = function (o) { return o; };
        const Stamp = class extends Given { #X = firstValue; static read = o => o.#X; static write = (o, value) => o.#X = value; constructor(o, value) { firstValue = value; super(o); } }, getPrivate = Stamp.read, setPrivate = Stamp.write; let firstValue;
        const Late = class extends Given { #Z = 8; static test = o => #Z in o; }, isLate = Late.test;
        const Branded = class extends Given { #M() { } static test = o => #M in o; }, isBranded = Branded.test;
        const makeScope = held => ({ read: () => held, write: value => held = value });
        let variable = 1; globalThis.G = 1; loadString("var H = 1");`.trim().split(/\n */).map(text => ({ text, names: RegExp(`\\b(${text.match(/(?<=(^const|^let|,) )\w+(?= =)/g).join("|")})\\b`) }));

    function generate(number, { below, pick, percent }, firesFirst)
    {
        const some = (count, make) => Array.from({ length: count }, (_, i) => make(i));

        // With a link, c holds a at first, and b is of the same kind.
        const hasLink = percent(15), cells = [];
        for (const name of "abc".slice(0, hasLink ? 3 : pick([1, 2, 2, 2]))) {
            const aspect = name === "c" ? pick(choices`3: named ; elements ; scope`) : pick(namesOfAspects);
            const cell = { aspect, kind: pick(aspects[aspect].kinds.filter(kind => name !== "c" || (/\bA\b|named/.test(kind) && !/getter/.test(kind)))), type: name === "c" ? "link" : aspects[aspect].type ?? pick(types), hasNames: aspect !== "named" && percent(20) };
            cells.push({ ...hasLink && name === "b" ? cells[0] : cell, name, origin: pick(firesFirst ? choices`argument ; 2: constant` : choices`12: argument ; 3: constant ; born`) });
        }
        const placeIn = (cell, aspect = cell.hasNames && percent(50) ? "named" : cell.aspect) => ({ cell, aspect, key: pick(aspects[aspect].keys ?? [""]) });
        const places = [...cells.map(cell => placeIn(cell)), ...some(pick([0, 0, 1, 1, 2]), () => placeIn(pick(cells)))];
        if (hasLink)
            Object.assign(places[2], { aspect: cells[2].aspect, key: cells[2].aspect === "named" ? "X" : "0" });

        let values = 9;
        const withFixedKey = place => /turn|index/.test(place.key) ? { ...place, key: below(3) } : place;
        function access({ cell, aspect, key }, groups, isStep, firstValue)
        {
            const lists = { ...aspects[aspect], any: /named|elements|private/.test(cell.aspect) ? changesOfRestrictable : changesOfAny };
            const suits = text => /resize|grow/.test(text) ? /maxByteLength/.test(cell.kind) && /grow/.test(text) === /Shared/.test(cell.kind) : true;
            const group = pick(groups.filter(group => lists[group])), template = pick(lists[group].filter(suits));
            const type = cell.type === "link" ? (isStep ? "link" : "integer") : aspects[cell.aspect].type ?? (!firstValue && percent(20) ? pick(types) : cell.type);
            const text = template.replace(/\bK\b/g, key).replace(/\bV\b/g, valuesOfType[type](firstValue ?? ++values)).replace(/\bC\b/, valuesOfType[type](3));
            return { cell: cell.name, group, key: aspect === "named" ? `"${key}"` : /elements|arguments/.test(aspect) ? key : undefined, text };
        }

        const operations = [], shareOfWrites = pick([0, firesFirst ? 0 : 25, 25, 50]), shareOfAliases = firesFirst ? 50 : pick([0, 0, 30, 60]);
        for (const length = pick([2, 3, 3, 3, 4, 4, 4, 5, 6]); operations.length < length;) {
            const place = pick(places);
            if (operations.length > 1 && percent(35)) {
                operations.push({ ...percent(50) ? operations.at(-2) : pick(operations) });
                continue;
            }
            const operation = access(place, place.cell.type !== "link" && percent(shareOfWrites) ? choices`2: overwrites ; writes` : choices`15: reads ; scans`);
            operation.reference = place.cell.name + (percent(shareOfAliases) ? 1 + below(2) : 0);
            if (hasLink && place.cell.name !== "c" && percent(70)) {
                if (!operations.some(({ setsLink }) => setsLink) || percent(50))
                    operations.push({ cell: "c", group: "reads", reference: "c0", setsLink: true, ...{ named: { text: "o.X", key: '"X"' }, elements: { text: "o[0]" }, scope: { text: "o.read()" } }[cells[2].aspect] });
                operation.reference = "link";
            }
            if (operation.group === "reads" && place.cell.type !== "link" && !/PrototypeOf/.test(operation.text))
                operation.text = pick(uses).replace("$", operation.text);
            operations.push({ ...operation, form: pick(choices`24: plain ; guarded ; inlined ; behind a call`) });
        }

        const groupsOfSteps = pick([choices`6: overwrites ; writes`, choices`4: overwrites ; 2: writes ; 2: changes`, choices`3: overwrites ; 2: writes ; 3: changes ; 2: any ; 2: reads`]);
        const steps = some(pick([1, 2, 2, 2, 3, 3, 4]), () => access(withFixedKey(pick(places)), groupsOfSteps, true));
        const restored = withFixedKey(pick(places)), firstValue = aspects[restored.aspect].firstValues?.[restored.key];
        if (firstValue && steps.length < 3 && percent(25)) {
            steps.unshift(access(restored, ["overwrites"], true));
            steps.push(access(restored, ["overwrites"], true, firstValue));
        }
        // The watchpoints that the other steps fire are intact.
        const stepsInWarmUp = percent(firesFirst ? 0 : 70) ? steps.length : below(steps.length);

        // What a reference sees in the warm-up: objects after so many steps, some of which (') have another structure from the start.
        const histories = { };
        for (const reference of cells.flatMap(({ name }) => [0, 1, 2].map(i => name + i))) {
            const later = percent(60) ? stepsInWarmUp : below(stepsInWarmUp + 1), all = [...Array(stepsInWarmUp + 1).keys()];
            const ages = pick([[0], [0], [0], [0, later], [0, later], [later], all]).map(String);
            histories[reference] = percent(25) ? ages.flatMap(age => [age, age + "'"]) : ages;
        }

        if (percent(35)) {
            const first = percent(60) ? 0 : below(operations.length), end = percent(60) ? operations.length : first + 1 + below(operations.length - first);
            operations.slice(first, end).forEach(operation => operation.isInLoop = true);
        }
        return {
            number, cells, operations, steps, stepsInWarmUp, histories, turns: pick([1, 2, 2, 3]), loop: pick(choices`2: for ; do ; fixed`), index: pick([1, 1, 2, 3]),
            firesFirst, hasSiblingThatGrows: percent(40), inCallee: percent(firesFirst ? 80 : 50), joinsAliases: percent(firesFirst ? 20 : 60), warmsAliasesApart: percent(40), warmsVariables: percent(50), isStrict: percent(25), catches: percent(15), helpersSeeOtherKeys: percent(50),
            isCompiledByChanger: percent(20), isSecondInstance: percent(10),
        };
    }

    // Most programs could not show a mistake. One can if it uses an object twice, and in between either sees a step that is no earlier
    // than one which matters to the second use, or writes to the object while a step does more to it than to overwrite.
    function programAt(number, firesFirst = false)
    {
        const random = randomFrom(number), wanted = random.pick(choices`6: order ; 3: write ; any`);
        for (;;) {
            const program = generate(number, random, firesFirst), { cells, steps } = program, trace = traceOf(program);
            const isKnownAt = (cell, at) => trace.slice(0, at + 1).some(other => other.cell === cell) || trace[at].isInLoop
                || cells.some(({ name, origin, aspect }) => name === cell && (/variable|global/.test(aspect) || (program.inCallee && origin !== "argument")));
            const pairs = trace.flatMap(({ cell }, second) => [second - 1, second - 2].filter(first => first >= 0 && isKnownAt(cell, first)).map(first => [first, second]))
                .filter(pair => pair.every(i => steps.some(({ cell }) => cell === trace[i].cell)));
            // A method is looked up before it runs, and around an accessor it makes several accesses.
            const text = [...trace, ...steps].map(({ text }) => text).join();
            if (/get: getter|setPrototypeOf/.test(text) && /\bo\.(\w+\(|size)/.test(text))
                continue;
            // To read from a prototype is two accesses, so it may be one that no longer counts.
            if (/setPrototypeOf.*\bbase\.|restrict.*[bB]ase\.|,base\.__proto__|__proto__.*,(?:delete )?(?:base|otherBase)\.|(?:\bo\.|")([XYZM])\b.*[bB]ase\.(\w+\(")?\1/.test(steps.map(({ text }) => text)))
                continue;
            // A link that has become a number can keep the function from being optimized.
            if (cells.length > 2 && steps.some(({ cell, text }) => cell === "c" && /get:|setPrototypeOf/.test(text)))
                continue;
            if (/added/.test(text) && (/keys/.test(text) || trace.some(({ group }) => group === "scans")))
                continue;
            // To sort objects runs JavaScript.
            if (/sort/.test(text) && (/thing|id:/.test(text) || cells.some(({ type }) => /thing|link/.test(type))))
                continue;
            if (wanted === "any")
                return program;
            if (wanted === "write") {
                if (pairs.some(pair => pair.some(i => /writes/.test(trace[i].group) && steps.some(({ cell, group }) => cell === trace[i].cell && /^writes|changes|any/.test(group)))))
                    return program;
                continue;
            }
            const candidates = pairs.filter(([first, second]) => trace[first].group !== "overwrites" && trace[second].group === "reads" && on(trace[first].text, trace[first].reference) !== on(trace[second].text, trace[second].reference));
            const results = candidates.length && makeOracle(program).resultsByTime;
            const differs = i => (result, time) => time && i < result.length && result[i] !== results[time - 1][i];
            if (candidates.some(([first, second]) => results.slice(0, results.findLastIndex(differs(first)) + 1).some(differs(second))))
                return program;
        }
    }

    const storesToVariable = ({ text }) => /\b(variable|G|H) = /.test(text);
    const changesRealm = ({ steps }) => steps.some(({ text }) => /\(globalThis/.test(text));
    const isUnfired = ({ steps, stepsInWarmUp, warmsVariables }) => stepsInWarmUp < steps.length || (!warmsVariables && steps.some(storesToVariable));
    const on = (text, object) => text.replace(/\bo\b/g, object);
    const referencesOf = ({ operations }) => [...new Set(operations.map(({ reference }) => reference))].filter(reference => reference !== "link").sort();

    function sourceOfCell({ kind, type, hasNames, aspect })
    {
        const text = (hasNames ? `named(${kind})` : kind).replace(/^named\((.*)\)$/, "Object.assign($1, isSibling && { other: 0 }, { X: A, Y: B })").replace(/\b[ABC]\b/g, letter => valuesOfType[type](" ABC".indexOf(letter)));
        return aspect === "elements" && !hasNames ? `isSibling ? Object.assign(${text}, { other: 0 }) : ${text}` : text;
    }

    function describe(program)
    {
        const { cells, operations, steps, histories } = program;
        return [
            cells.map(cell => `${cell.name} = ${program.inCallee && cell.origin !== "argument" ? `${cell.origin} ` : ""}${cell.hasNames ? `named(${cell.kind})` : cell.kind} of ${cell.type}`).join("; "),
            operations.map(({ text, reference, form = "plain", setsLink, isInLoop }) => `${isInLoop ? "loop: " : ""}${form === "plain" ? "" : `${form}: `}${setsLink ? "link = " : ""}${on(text, reference)}`).join("; "),
            steps.map(({ text, cell }) => on(text, cell)).join("; "),
            [...referencesOf(program).map(reference => `${reference}:${histories[reference]}`), ...Object.keys(program).filter(key => program[key] === true), `warmed to ${program.stepsInWarmUp}, ${program.loop} ${program.turns}, index ${program.index}`].join(" "),
        ].join(" | ");
    }

    // The operations in the order in which they run.
    function traceOf({ operations, turns })
    {
        const sites = operations.map((operation, site) => ({ ...operation, site, turn: 0 })), inLoop = sites.filter(({ isInLoop }) => isInLoop);
        return sites.toSpliced(inLoop[0]?.site ?? 0, inLoop.length, ...Array.from({ length: turns }, (_, turn) => inLoop.map(operation => ({ ...operation, turn }))).flat());
    }

    function sourceOfHot(program, catches)
    {
        const { cells, operations, turns, loop, inCallee } = program, references = referencesOf(program);
        const statements = operations.map(({ text, reference, form, setsLink, isInLoop }, site) => {
            const turn = isInLoop ? "turn" : "0", expression = form === "inlined" ? `site${site}(${reference}, ${turn}, index)` : `(${on(text, reference).replace(/\bturn\b/g, turn)})`;
            return `${form === "guarded" ? "if (guard) " : form === "behind a call" ? "opaque(); " : ""}r${site}_${isInLoop ? turns - 1 : 0} = ${setsLink ? "link = " : ""}${expression};`;
        });
        const inLoop = [...operations.keys()].filter(site => operations[site].isInLoop);
        if (inLoop.length) {
            const shifts = inLoop.flatMap(site => Array.from({ length: turns }, (_, turn) => `r${site}_${turn} = ${turn + 1 < turns ? `r${site}_${turn + 1}` : '""'};`));
            const block = `{ ${shifts.join(" ")} ${inLoop.map(site => statements[site]).join(" ")} }`;
            statements.splice(inLoop[0], inLoop.length, loop === "do" ? `do ${block} while (++turn < turns);` : `for (; turn < ${loop === "for" ? "turns" : turns}; ++turn) ${block}`);
        }
        // What has not run stays empty.
        const results = [...traceOf(program).map(({ site, turn }) => `r${site}_${turn}`), "thrown"];
        const body = `let link, turn = 0, ${results.map(name => `${name} = ""`)};
            ${catches ? `try { ${statements.join(" ")} } catch (error) { thrown = error.name; }` : statements.join(" ")}
            return [began, isInTier(), ${results}];`;
        const parameters = ["runs", "world", "guard", "turns", "index"];
        if (!inCallee)
            return `const callee = null; function hot(${[...parameters, ...references]}) { const began = isInTier(); ${body} }`;

        // The caller never lets the callee run in the warm-up, so it can pass what the sites have not seen.
        const originOf = name => cells.some(({ type }) => type === "link") && cells.find(cell => cell.name === name).origin === "born" ? "argument" : cells.find(cell => cell.name === name).origin;
        const operands = references.map(reference => {
            const name = reference[0], first = references.find(other => other[0] === name);
            if (reference !== first && !program.joinsAliases && originOf(name) !== "born")
                return reference;
            return originOf(name) === "argument" ? first : `${originOf(name)}_${name}`;
        });
        return `${cells.map(({ name }) => operands.includes(`constant_${name}`) ? `const constant_${name} = (constants ??= make()).${name};` : "").join("")}
            function callee(${["began", ...parameters, ...references]}) { if (!runs) return; ${body} }
            function hot(${[...parameters, ...references]}) {
                const began = isInTier(), isSibling = false;
                ${cells.map(cell => operands.includes(`born_${cell.name}`) ? `const born_${cell.name} = world.${cell.name} = ${sourceOfCell(cell)};` : "").join("")}
                return callee(${["began", ...parameters, ...operands]}) ?? began;
            }`;
    }

    // Returns a function that makes the variables, prototypes and functions of a script.
    let scripts = 0, realm;
    function compile(program, hot)
    {
        const { cells, operations, steps } = program, names = cells.map(({ name }) => name), strict = program.isStrict ? '"use strict";' : "";
        const sites = operations.map(({ text }) => `(o, turn, index) => (${text})`);
        // The oracle has no buffer for the other thread, so allSteps() has a fence in front of what may only read.
        // A literal takes on the kind of elements that its last array has come to have, so make() leaves it a spare one.
        let source = `
            const makeOne = isSibling => { const ${cells.map(cell => `${cell.name} = ${sourceOfCell(cell)}`)}; return { ${names} }; };
            const make = isSibling => [makeOne(isSibling), makeOne(isSibling)][0];
            return (() => { ${strict}
                let constants;
                const ${sites.map((site, i) => `site${i} = ${site}`)};
                ${hot ?? "const hot = null, callee = null;"}
                return {
                    hot, callee, makeOne, make, constants, base, otherBase, cold: [${sites}], steps: [${steps.map(({ text, cell }) => `({ ${names} }) => (${on(text, cell)})`)}],
                    allSteps({ ${names} }) { ${program.races ? `${steps.map(({ text, cell, group }, i) => `${i && (/^(reads|writes)/.test(group) || /delete/.test(text)) ? "Atomics.add(fence, 0, 1);" : ""} let r${i}; try { r${i} = (${on(text, cell)}); } catch (error) { r${i} = error.name; }`).join(" ")} return [${steps.map((_, i) => `r${i}`)}];` : ""} },
                    isWritable: letter => !letter || Object.getOwnPropertyDescriptor(globalThis, ["G", "H"].find(name => name[0] === letter)).writable,
                    keys: [${operations.map(({ key }) => `(turn, index) => ${key}`)}], states: [${cells.map(({ aspect }) => `o => ${aspects[aspect].state ?? "[]"}`)}],
                    helpers: [${["set", "get", "has", "remove"].filter(name => operations.some(({ text }) => RegExp(`\\b${name}\\(o`).test(text)))}],
                    reset() { ${cells.some(({ aspect }) => /variable|global/.test(aspect)) ? "if (H !== 1) H = 1; if (variable !== 1) variable = 1; if (G !== 1) G = 1;" : ""} },
                };
            })();`;
        for (const { text, names } of declarations.toReversed())
            source = names.test(source) ? text + source : source;
        if (!(scripts++ % 200) || (hot && isUnfired(program)))
            realm = createGlobalObject();
        // The engine remembers for all realms how a name has been stored to, so each script gets new names.
        return (changesRealm(program) ? createGlobalObject() : realm).eval(`() => { const isInTier = ${requiredTier > 2 ? "$vm.ftlTrue" : "$vm.dfgTrue"}, base = { id: "base", M: 4 }, otherBase = { id: "otherBase", M: 7, Z: 8 }; ${source} }`.replace(/\b[GHMWXYZ]\b/g, `$&_r${scripts}`));
    }

    function keptCold(code)
    {
        for (const func of [code.makeOne, code.make, ...code.cold, ...code.steps]) {
            noDFG(func);
            noInline(func);
        }
        return code;
    }

    function attempt(func, ...operands)
    {
        try {
            return func(...operands);
        } catch (error) {
            return error.name;
        }
    }

    const isError = result => typeof result === "string" && result.endsWith("Error");

    function show(value, world)
    {
        if (Object(value) !== value)
            return String(value);
        return Object.keys(world).find(name => world[name] === value) ?? (typeof value === "function" ? value.name : `<${value.id ?? ""}>`);
    }

    function stateOf(code, world, asChanger)
    {
        const properties = object => Reflect.ownKeys(object).filter(key => typeof key === "string" && /^\d|_/.test(key)).concat(typeof object !== "function" && Object.hasOwn(object, "length") ? "length" : []).map(key => {
            const { value, get, writable, enumerable, configurable } = Object.getOwnPropertyDescriptor(object, key);
            return `${enumerable ? "" : "~"}${key.split("_")[0]}${configurable ? "" : "!"}${writable ? "=" : ":"}${show(get ?? value, world)}`;
        });
        return Object.values(world).map((object, i) => asChanger(() => [
            ...properties(object), ...[attempt(code.states[i], object)].flat().map(value => show(value, world)), "on", show(Object.getPrototypeOf(object), world), ...Object.isExtensible(object) ? [] : ["closed"],
        ].join(" ")) + (isError(attempt(Reflect.ownKeys, object)) ? " restricted" : "")).join(", ");
    }

    const showResult = ({ group }, result, world) => group !== "scans" || isError(result) ? show(result, world) : `[${Array.from(result, value => show(value, world)).join(" ")}]`;

    // Looks for a time for each operation, which is the number of steps before it. Times do not go back, except that a read may come before
    // earlier assignments, as on a processor that buffers its stores. Those have to find the same at both times. To its own object they have to be overwrites, or in a real race be to no other property than it reads, and it sees them all the same.
    function makeOracle(program)
    {
        const asChanger = program.steps.some(({ text }) => /restrict/.test(text)) ? onChanger : func => func();
        const { steps, index } = program, trace = traceOf(program), instantiate = compile(program);
        const changesScript = changesRealm(program) || steps.some(({ text }) => /^(delete )?(base|otherBase)\./.test(text));
        // In a real race any write can wait in the buffer, and a delete that finds nothing to delete is a read.
        const isUnfencedDelete = i => program.races && /^(delete |remove\()/.test(trace[i].text), findsNothing = [];
        const isRead = i => /reads|scans/.test(trace[i].group) || findsNothing[i], descriptorOf = (object, key) => Object(attempt(Object.getOwnPropertyDescriptor, object, key));
        let code;

        function replay(ours, times, now, mayOverlap, tracksRetired)
        {
            if (!code || changesScript)
                code = keptCold((changesRealm(program) ? compile(program) : instantiate)());
            code.reset();
            const world = code.make(), theirs = [], retired = new Map, found = [];
            const objectOf = (i, results = ours) => {
                const name = trace[i].reference === "link" ? results[trace.findLastIndex(({ setsLink }, at) => setsLink && at < i)] : trace[i].cell;
                return world[name] ?? (name === undefined || name === "undefined" ? undefined : +name);
            };
            const keyOf = i => code.keys[trace[i].site](trace[i].turn, index), placeOf = i => `${show(objectOf(i), world)} ${keyOf(i)}`;
            const run = (i, object) => showResult(trace[i], attempt(code.cold[trace[i].site], object, trace[i].turn, index), world);
            // An operation that was under way during Thread.restrict() may finish later (see Threads.md). So all before it came before that step.
            const wasLetThrough = i => mayOverlap && ours[i] !== "ConcurrentAccessError"
                && Math.max(0, ...times.slice(0, i)) <= steps.findIndex(({ text, cell }) => /restrict/.test(text) && world[cell] === objectOf(i));
            const finish = i => wasLetThrough(i) ? onChanger(() => run(i, objectOf(i))) : run(i, objectOf(i));
            const find = i => isUnfencedDelete(i) ? `${descriptorOf(objectOf(i), keyOf(i)).configurable}` : trace[i].group !== "overwrites" ? "" : (keyOf(i) === undefined ? code.isWritable(/\b[GH]\b/.exec(trace[i].text)?.[0]) : descriptorOf(objectOf(i), keyOf(i)).writable) ? "writable"
                : `${Object.keys(descriptorOf(objectOf(i), keyOf(i)))} ${attempt(Object.isExtensible, objectOf(i))} ${!descriptorOf(code.base, keyOf(i)).set}`;
            const makesCall = i => trace[i].form === "behind a call" || /Atomics/.test(trace[i].text);
            function advanceTo(time)
            {
                while (theirs.length < time) {
                    const name = steps[theirs.length].cell, before = tracksRetired ? Object(attempt(Object.getOwnPropertyDescriptors, world[name])) : { };
                    theirs.push(asChanger(() => show(attempt(code.steps[theirs.length], world), world)));
                    for (const key in before) {
                        if (key[1] === "_" && "value" in before[key] && !("value" in descriptorOf(world[name], key)))
                            retired.set(`${name} ${key}`, before[key].value);
                    }
                }
            }
            times.forEach((time, i) => {
                advanceTo(Math.min(time, now));
                if (makesCall(i))
                    retired.clear();
                if (isRead(i))
                    return;
                found[i] = find(i);
                if (finish(i) !== ours[i])
                    found[i] = "something else";
                if (tracksRetired && !descriptorOf(objectOf(i), keyOf(i)).get)
                    retired.delete(placeOf(i));
            });
            advanceTo(now);
            const readRetired = i => !makesCall(i) && retired.has(placeOf(i)) && /\bo\.[XYZM]|get\(o/.test(trace[i].text) && run(i, { [keyOf(i)]: retired.get(placeOf(i)) });
            return { world, theirs, found, objectOf, keyOf, run, finish, find, readRetired };
        }

        function runAll({ run, objectOf })
        {
            const results = [];
            while (results.length < trace.length && !isError(results.at(-1)))
                results.push(run(results.length, objectOf(results.length, results)));
            return results;
        }

        // What a scan returns comes from one of the states, or from a step or a getter in between.
        function couldScan(ours, times, mayOverlap)
        {
            const i = times.length, valuesIn = text => text.match(/[\w.<>-]+/g) ?? [];
            const known = [...steps, 0].flatMap((_, time) => valuesIn(replay(ours, times, time, mayOverlap).finish(i)))
                .concat("undefined", steps.flatMap(({ text }) => /get:/.test(text) ? ["5", "6"] : valuesIn(text.replace(/thing(\d)|\{ id: (\d+) \}/, "<$1$2>").replace(/splice\(1, 0|copyWithin.*/, "").split(/ = |, /).slice(1).join())));
            return valuesIn(ours[i]).every(value => known.includes(value));
        }

        // The results before an exception that was not caught are unknown.
        function allows(outcome, mayReadRetired, unknown = 0)
        {
            const { theirs, state, again, uncaught, mayOverlap } = outcome, ours = uncaught ? [...Array(unknown), uncaught] : outcome.ours, foundWhenStored = [];
            function extend(times, earliestRead, earliestWrite)
            {
                const i = times.length;
                if (i === ours.length) {
                    const end = replay(ours, times, steps.length, mayOverlap);
                    outcome.timeOfLastRead = earliestRead;
                    return `${end.theirs}` === `${theirs}` && stateOf(code, end.world, asChanger) === state
                        && (!again || again === (isError(again) ? runAll(end).at(-1) : `${runAll(end)} / ${stateOf(code, end.world, asChanger)}`));
                }
                const isScan = trace[i].group === "scans" && i >= unknown && !isError(ours[i]);
                if (isScan && !couldScan(ours, times, mayOverlap))
                    return false;
                for (let time = (isRead(i) && !/Atomics/.test(trace[i].text)) || isUnfencedDelete(i) ? earliestRead : earliestWrite; time <= steps.length; ++time) {
                    const { found, objectOf, keyOf, finish, find, readRetired } = replay(ours, times, time, mayOverlap, mayReadRetired);
                    const mayPassOnSameObject = at => program.races && found[at] !== "writable" ? `${keyOf(at)}` === `${keyOf(i)}` || !/\bo(\.[XYZM]\b|\[)|\(o, | in o/.test(trace[i].text) : found[at] === "writable" && (mayReadRetired || program.races);
                    if (times.some((other, at) => other > time && (found[at] !== foundWhenStored[at] || (objectOf(at) === objectOf(i) && !mayPassOnSameObject(at)))))
                        continue;
                    foundWhenStored[i] = find(i);
                    findsNothing[i] = isUnfencedDelete(i) && foundWhenStored[i] !== "true";
                    if (time < earliestWrite && !isRead(i))
                        continue;
                    const result = finish(i);
                    if (isScan || i < unknown ? isError(result) : result !== ours[i] && !(isRead(i) && readRetired(i) === ours[i]))
                        continue;
                    if (i < unknown)
                        ours[i] = result;
                    if (extend([...times, time], trace[i].group === "overwrites" || (program.races && !isRead(i) && !/Atomics/.test(trace[i].text)) ? earliestRead : time, Math.max(time, earliestWrite)))
                        return true;
                    // A read changes nothing, so its first time is its best. A delete may find something later.
                    if (isRead(i) && !findsNothing[i] && !(i < unknown && trace[i].setsLink))
                        return false;
                }
                return false;
            }
            return extend([], outcome.earliest, outcome.earliest) || (!!uncaught && unknown + 1 < trace.length && allows(outcome, mayReadRetired, unknown + 1));
        }

        return { allows, asChanger, changesScript, resultsByTime: [...steps, 0].map((_, time) => runAll(replay([], [], time))) };
    }

    function warmUp(program, source)
    {
        const { steps, histories, turns, inCallee } = program, references = referencesOf(program), instantiate = compile(program, source);
        // Then no function or scope is the only one of its kind.
        if (program.isSecondInstance)
            instantiate().make();
        const code = keptCold(instantiate());
        noInline(code.hot);
        function worldOf(history)
        {
            const world = code.make(history.endsWith("'"));
            for (let i = 0; i < parseInt(history); ++i) {
                if (/\bo\b/.test(steps[i].text) ? !/restrict/.test(steps[i].text) : program.warmsVariables && storesToVariable(steps[i]))
                    attempt(code.steps[i], world);
            }
            return world;
        }
        function operandsOf(round)
        {
            const worlds = { };
            return [{ a: 0, b: 0, c: 0 }, round % 7 > 0, Math.max(turns, 2), Math.min(program.index, 2), ...references.map(reference => {
                const history = histories[reference][round % histories[reference].length];
                return (worlds[history + (program.warmsAliasesApart ? reference : "")] ??= worldOf(history))[reference[0]];
            })];
        }

        const rehearsal = worldOf(`${program.stepsInWarmUp}`);
        steps.slice(0, program.stepsInWarmUp).forEach(({ text }, i) => {
            const prototype = code[/\b(base|otherBase)\./.exec(text)?.[1]], before = { ...prototype };
            if (!program.warmsVariables || /Setter|__proto__/.test(text) || !(prototype || /restrict/.test(text)))
                return;
            attempt(code.steps[i], rehearsal);
            for (const key in { ...prototype, ...before }) {
                if (!(key in before))
                    delete prototype[key];
                else if (prototype[key] !== before[key])
                    prototype[key] = before[key];
            }
        });
        // Then nobody watches the structures.
        if (program.hasSiblingThatGrows)
            Object.values(code.make()).forEach(object => object.grown = 0);
        const spare = code.make(), unused = [spare, true, turns, 1, ...references.map(reference => spare[reference[0]])];
        code.call = operands => program.races ? attempt(code.hot, ...operands) : withMeetings(code.hot, operands);
        const call = round => code.call([!inCallee, ...inCallee ? unused : operandsOf(round)]);
        function reachesTier()
        {
            let inARow = 0;
            for (let round = 0; round < (code.hasThrown ? 3000 : 100000) && inARow < 6; ++round) {
                const result = call(round);
                code.hasThrown ||= !inCallee && (isError(result) || isError(result.at(-1)));
                inARow = result === true || result[round < 1000 ? 1 : 0] === true ? inARow + 1 : isError(result) ? inARow : 0;
            }
            return inARow === 6;
        }
        function warmAll()
        {
            for (let round = 0; program.helpersSeeOtherKeys && round < 24; ++round)
                code.helpers.forEach(helper => helper({ odd: 0 }, round & 1 ? "odd" : "even", 1));
            for (let round = 0; inCallee && round < 30; ++round)
                attempt(code.callee, false, round % 11 > 0, ...operandsOf(round));
            return reachesTier();
        }

        if (program.firesFirst) {
            // This links the steps, which would take longer than to make them.
            code.steps.forEach(step => attempt(step));
            code.isWarm = onChanger(warmAll);
            return code;
        }

        // The code of a function that two threads have run is shared.
        if (program.isCompiledByChanger) {
            call(0);
            onChanger(warmAll);
        }
        setAwake(0);
        code.isWarm = program.isCompiledByChanger ? reachesTier() : warmAll();
        setAwake(1);
        return code;
    }

    function searchOnce(program, counts, passes)
    {
        const { cells, steps, turns, index } = program, trace = traceOf(program), references = referencesOf(program), { below, percent } = randomFrom(~program.number);
        const oracle = makeOracle(program), { asChanger } = oracle, verdicts = new Map;
        const catches = program.catches || oracle.resultsByTime.flat().some(isError), source = sourceOfHot(program, catches);
        const born = cells.map(({ name }) => name).filter(name => source.includes(`born_${name}`));
        const isUsedUp = program.firesFirst || isUnfired(program) || oracle.changesScript || source.includes("constant_");
        const mayHoldArray = requiredTier > 2 && trace.some(({ isInLoop, text }) => isInLoop && /\] = |set\(o, [^"]/.test(text));
        let code, verdict = ["exits"];

        // Returns nothing if the search has to end.
        function trial(call, distances)
        {
            if ((!code || isUsedUp) && !(code = warmUp(program, source)).isWarm) {
                verdict = code.hasThrown ? verdict : ["cold", "in the warm-up"];
                return;
            }
            code.reset();
            const world = code.constants ?? (percent(25) ? onChanger(code.make) : code.make()), resultsOfSteps = [];
            const operands = [true, world, true, turns, index, ...references.map(reference => world[reference[0]])];
            const resultsIn = array => Array.from(array).slice(2).filter(result => result !== "").map((result, i) => showResult(trace[i], result, world));
            born.forEach(name => world[name] = null);

            function makeSteps()
            {
                while (resultsOfSteps.length < steps.length && born.every(name => world[name])) {
                    const distance = distances[resultsOfSteps.push(attempt(code.steps[resultsOfSteps.length], world))];
                    if (distance)
                        return distance;
                }
            }
            const { result, results = [result], stepsBefore = [0], didMeet, wasLate, mayHaveGivenUp, instructions } = call(code.hot, operands, program.firesFirst ? code.steps.map(step => () => resultsOfSteps.push(attempt(step, world)))
                : program.races ? () => void resultsOfSteps.push(...code.allSteps(world)) : makeSteps);
            while (resultsOfSteps.length < steps.length)
                onChanger(makeSteps);
            counts.meetings += didMeet;

            const theirs = resultsOfSteps.map(value => show(value, world)), state = stateOf(code, world, asChanger);
            const second = program.firesFirst ? onChanger(() => code.call(operands)) : !born.length && (isUsedUp || (!didMeet && !program.races)) && code.call(operands);
            const again = second && (isError(second) ? second : `${resultsIn(second)} / ${stateOf(code, world, asChanger)}`);
            // In a real race no step follows a restriction. That of a RegExp stops the other threads.
            const mayOverlap = !program.races && asChanger === onChanger && cells.every(({ aspect }) => aspect !== "regExp") && (mayHaveGivenUp || mayHoldArray);
            let earliest = 0;
            for (const [i, result] of results.entries()) {
                earliest = Math.max(earliest, stepsBefore[i]);
                const outcome = { ...isError(result) ? { uncaught: result } : { ours: resultsIn(result) }, theirs, state, again, earliest, mayOverlap };
                const text = `${earliest ? `behind step ${earliest}: ` : ""}${outcome.ours ?? `uncaught ${result}`} / ${theirs} / ${state}${second ? `, then ${again}` : ""}`;
                const isIncomplete = (catches && [result, second].some(isError)) || (outcome.ours?.length < trace.length && !isError(outcome.ours.at(-1)));
                const [found, timeOfLastRead] = isIncomplete ? ["wrong"]
                    : verdicts.getOrInsertComputed(`${mayOverlap} ${text}`, () => [oracle.allows(outcome, false) ? "right" : oracle.allows(outcome, true) ? "retired" : "wrong", outcome.timeOfLastRead]);
                earliest = timeOfLastRead;
                if (found !== "right")
                    verdict = [found, `${text}${program.races ? "" : ` at gap ${distances.join("+")}`}${result[1] === true ? "" : ", not all in the tier"}`];
                else if (didMeet && !wasLate && result[1] === true && verdict[0] === "exits")
                    verdict = ["right"];
                if (found === "wrong")
                    return;
            }
            return { beganInTier: !!results[0][0], didMeet, wasLate, instructions };
        }

        if (program.firesFirst) {
            // A function that only reads can be called any number of times.
            if (trace.every(({ group }) => group === "reads")) {
                for (let i = 0; i < 3 * passes && trial((...operands) => callThroughout(...operands, i % 3 < 2 ? 0 : 2 + below(4)), []); ++i) { }
                return verdict;
            }
            for (let stepped = Math.min(program.stepsInWarmUp, steps.length - 1); $vm.meetBetweenInstructions && stepped < steps.length; ++stepped) {
                // A trial that ends before its place has measured the step. The first ones also do what is only done once.
                for (let places = 12 * passes, i = places, length = 100000, misses = 0; i > 0 && misses < places;) {
                    const meeting = trial((...operands) => callAtInstruction(...operands, stepped, Math.ceil(length * (i - below(100) / 100) / places)), []);
                    if (!meeting)
                        return verdict;
                    if (meeting.didMeet)
                        --i;
                    else
                        [length, i, misses] = [Math.max(meeting.instructions, 1), places, misses + 1];
                }
            }
            return verdict;
        }

        if (program.races) {
            for (let i = 0; i < (isUsedUp ? 4 : 1000) * passes && trial(callInRace, []); ++i) { }
            return verdict;
        }

        // The first pass makes all steps at one gap. The others spread them. Code that one call uses up only gets some of the gaps.
        for (let pass = 0, lateInARow = 0; pass < (isUsedUp ? 1 : steps.length) * passes; ++pass) {
            for (let gap = 1 + below(isUsedUp ? 8 : 1); gap < 400;) {
                const isFresh = !code || isUsedUp, distances = steps.map((_, i) => !i ? gap : percent(isUsedUp ? 15 : pass && 50) ? 1 + below(percent(70) ? 4 : 16) : 0);
                const meeting = trial((func, operands, makeSteps) => callWithMeetings(func, operands, gap, makeSteps, lateInARow), distances);
                if (!meeting)
                    return verdict;
                lateInARow = meeting.wasLate ? lateInARow + 1 : 0;
                if (!meeting.beganInTier && !isFresh)
                    code = undefined;
                else if (!meeting.didMeet)
                    break;
                else if (lateInARow > 15)
                    return ["cold", `and the other thread is never in time at gap ${gap}`];
                else if (!meeting.wasLate)
                    gap += 1 + below(isUsedUp ? 2 + (gap >> 3) : 1 + (gap >> 5));
            }
        }
        return verdict;
    }

    function* simplerThan(program)
    {
        const { cells, operations, steps, histories } = program;
        for (let i = 0; operations.length > 1 && i < operations.length; ++i)
            yield { operations: operations.toSpliced(i, 1) };
        for (let i = 0; steps.length > 1 && i < steps.length; ++i)
            yield { steps: steps.toSpliced(i, 1), stepsInWarmUp: program.stepsInWarmUp - (program.stepsInWarmUp > i), histories: Object.fromEntries(Object.entries(histories).map(([name, list]) => [name, [...new Set(list.map(history => history.replace(/\d/, age => age - (age > i))))]])) };
        yield { operations: operations.map(operation => ({ ...operation, isInLoop: false })) };
        yield { operations: operations.map(operation => ({ ...operation, form: "plain" })) };
        yield { operations: operations.map(operation => ({ ...operation, reference: operation.cell + 0 })) };
        yield { stepsInWarmUp: steps.length };
        yield { cells: cells.map(cell => ({ ...cell, origin: "argument" })) };
        yield* Object.keys(program).filter(key => program[key] === true && !/races|firesFirst/.test(key)).map(key => ({ [key]: false }));
        yield* referencesOf(program).map(reference => ({ histories: { ...histories, [reference]: ["0"] } }));
    }

    function search(program, counts)
    {
        let [verdict, detail] = searchOnce(program, counts, 1);
        if (verdict !== "wrong")
            return [verdict, detail];
        const deadline = preciseTime() + 30;
        while (simplerThan(program).some(changes => {
            const simpler = { ...program, ...changes };
            const found = preciseTime() < deadline && describe(simpler) !== describe(program) && searchOnce(simpler, counts, 3);
            if (found[0] === "wrong")
                [program, detail] = [simpler, found[1]];
            return program === simpler;
        })) { }
        return [verdict, `reduced to ${describe(program)} | ${detail}`];
    }

    function pinnedAt(number, list = pinned)
    {
        const [cells, operations, steps, histories = []] = list[(number >> 3) % list.length].split(" | ").map(part => part.split("; "));
        function access(line)
        {
            const [, loop, text] = /^(loop: )?(.*)/.exec(line), [reference = "a0"] = /\b[abc]\d?(?=[.[,)])/.exec(text) ?? [], key = /\.([XYZM])\b/.exec(text)?.[1];
            const group = / = |write/.test(text) ? "overwrites" : /delete|set|add|push/.test(text) ? "writes" : "reads";
            return { cell: reference[0], reference, group, key: key && `"${key}"`, isInLoop: !!loop, text: text.replace(RegExp(`\\b${reference}\\b`), "o") };
        }
        return {
            number, operations: operations.map(access), steps: steps.map(access), turns: 2, loop: "for", index: 1, inCallee: !!(number & 1), hasSiblingThatGrows: !!(number & 4), stepsInWarmUp: number & 2 ? 0 : steps.length,
            cells: cells.map((line, i) => {
                const [, origin = "argument", aspect, type, kind] = /^(?:(constant) )?(\w+) (\w+) (.*)/.exec(line);
                return { name: "abc"[i], origin, aspect, type, kind };
            }),
            histories: Object.fromEntries([...["a0", "a1", "b0"].map(name => `${name}:0`), ...histories].map(line => [line.slice(0, 2), line.slice(3).split(",")])),
        };
    }

    // An access that has been let through goes on when its object is restricted, and the methods of arrays make several on another kind of object.
    function racing(program)
    {
        const steps = program.steps.map((step, i, { length }) => /restrict/.test(step.text) && i + 1 < length ? { ...step, text: "Object.preventExtensions(o)" } : step);
        const cells = program.cells.map(cell => ({ ...cell, origin: "argument", kind: /__proto__|List/.test(cell.kind) ? "[A, B, C]" : cell.kind }));
        return { ...program, races: true, steps, cells, stepsInWarmUp: steps.length, warmsVariables: true };
    }

    // The oracle has the changer restrict an object, and here that thread runs the function.
    function firingFirst(program)
    {
        const cells = racing(program).cells.map((cell, i) => ({ ...cell, origin: program.cells[i].origin }));
        return { ...program, races: true, firesFirst: true, cells, steps: program.steps.map(step => ({ ...step, text: step.text.replace("Thread.restrict", "Object.preventExtensions") })) };
    }

    const searchPinned = (program, counts) => searchOnce(program, counts, 3);
    return {
        "random racing": { size: 300000, programAt: number => racing(programAt(number)), describe, search },
        // A load that passes a store has shown in about one of 100,000 trials.
        "pinned racing": { size: pinned.length * 256, programAt: number => racing(pinnedAt(number)), describe, search: searchPinned },
        "pinned first fires": { size: pinnedFirstFires.length * 8, programAt: number => firingFirst({ ...pinnedAt(number, pinnedFirstFires), stepsInWarmUp: 0 }), describe, search: (program, counts) => searchOnce(program, counts, 1) },
        "random first fires": { size: 30000, programAt: number => firingFirst(programAt(number, true)), describe, search },
        "random": { size: 1000000, programAt, describe, search },
        "pinned of other kinds": { size: pinned.length * 8, programAt: pinnedAt, describe, search: searchPinned },
    };
}
