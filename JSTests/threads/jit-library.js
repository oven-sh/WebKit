//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/hot-races.js", "caller relative");

const resizable = "new ArrayBuffer(1 << 16, { maxByteLength: 1 << 20 })";

raceHotCode({
    // The new owner of the bytes overwrites them, and then they are freed.
    detach: {
        subjects: ["new Int32Array(8).fill(1)", "new Float64Array(1 << 15).fill(1)", "new Uint8Array(new ArrayBuffer(64), 8).fill(1)", `new Int32Array(${resizable}).fill(1)`],
        reads: lines`
            x[3]
            x[3] | 0
            x.length
            x.byteLength
            x.byteOffset
            3 in x
            x[3] = 1, x.length`,
        changes: lines`
            new Uint8Array(x.buffer.transfer()).fill(9); fullGC()
            for (const bytes of [new Uint8Array(x.buffer.transfer()).fill(9)]) if (sleepSeconds(1e-4), bytes.subarray(0, 32).some(byte => byte !== 9)) throw new Error("stored after a detach")
            transferArrayBuffer(x.buffer); fullGC()`,
    },
    materialize: {
        subjects: ["new Int32Array(8)", "new Int32Array(1 << 15)"],
        reads: lines`
            x[3]++ - n
            Atomics.add(x, 3, 1) - n`,
        changes: ["x.buffer; x.other = 9; fullGC()"],
    },
    resize: {
        subjects: [`new Int32Array(${resizable}).fill(1)`, `new Int32Array(${resizable}, 8, 10000).fill(1)`],
        reads: lines`
            x[9000]
            x[100000]
            x.length
            x[9000] = 1, x.length`,
        changes: lines`
            x.buffer.resize(16)
            x.buffer.resize(1 << 20)
            x.buffer.resize(0); x.buffer.resize(1 << 20)`,
    },
    dataView: {
        subjects: [`new DataView(${resizable})`, "new DataView(new ArrayBuffer(1 << 16))"],
        reads: lines`
            x.getInt32(40000)
            x.setFloat64(40000, 1)
            x.byteLength`,
        changes: lines`
            new Uint8Array(x.buffer.transfer()).fill(9); fullGC()
            x.buffer.resizable ? x.buffer.resize(16) : x.buffer.transfer(16)`,
    },
    // Each step hands the readers new ropes of the same text, and resolves them at the same time.
    ropes: {
        script: `const parts = ["the first part, ", "the second part, ", "and the third"], whole = parts.join(""), table = { [whole]: 1 }, map = new Map([[whole, 1]]);
            const makers = [() => parts[0] + parts[1] + parts[2], () => parts[0] + (parts[1] + parts[2]), () => ["<", whole].join("").slice(1), () => ["\\u1234", parts[0]].join("").slice(1) + parts[1] + parts[2]];
            function renew(x, resolve)
            {
                for (let i = 0; i < 2000; ++i)
                    resolve(x.string = makers[i % makers.length]());
            }`,
        rehearse: "x.string = makers[x.rehearsals++ % makers.length]()",
        subjects: ["{ string: whole, rehearsals: 0 }"],
        reads: lines`
            x.string.length
            x.string.charCodeAt(20)
            x.string[20]
            x.string.codePointAt(20)
            x.string === whole
            x.string < whole
            x.string.slice(4, 30)
            x.string + "!"
            x.string.indexOf("third")
            x.string.startsWith("the first")
            x.string.toLowerCase()
            /third$/.test(x.string)
            table[x.string]
            map.get(x.string)
            (() => { switch (x.string) { case "the first part, the second part, and the third": return 1; case "other": case "another": return 2; } })()`,
        changes: lines`
            renew(x, string => /!/.test(string))
            renew(x, string => table[string])`,
    },
    maps: {
        subjects: ["new Map([[1, 1], ['two', 2], [Math, 3], ['count', 0]])", "new Map([...Array(500).keys(), 'two', Math, 'count'].map(key => [key, 0]))"],
        reads: lines`
            x.get(1)
            x.get("two")
            x.has(Math)
            x.has(-1)
            x.size > 0`,
        changes: lines`
            x.set(1, 4); x.set("two", 5); x.set(-1, 6)
            for (const i of Array(2000).keys()) x.set(i + 2, 9); x.set(1, 4); x.delete(Math)
            for (const i of Array(2000).keys()) x.set(i + 2, 9).delete(i + 2); x.delete("two")
            x.delete(1); x.clear(); fullGC()`,
    },
    storesToMaps: {
        subjects: ["new Map([[0, 0]])"],
        reads: lines`
            x.set(0, x.get(0) + 1).get(0) - n
            x.set(n + 1, n).delete(n)`,
        changes: lines`
            for (const i of Array(2000).keys()) x.set(~i, 9)
            for (const i of Array(2000).keys()) if (!x.set(~i, 9).delete(~i)) throw new Error("a write was lost")`,
    },
    sets: {
        subjects: ["new Set([Math, JSON])", "new WeakSet([Math, JSON])"],
        reads: lines`
            x.has(Math)
            x.add(Object).delete(Object) || n`,
        changes: lines`
            x.add(Reflect); x.delete(Math)
            for (const i of Array(2000).keys()) x.add({ }); fullGC(); x.delete(Math)`,
    },
    weakMaps: {
        subjects: ["new WeakMap([[Math, 1], [JSON, 0]])"],
        reads: lines`
            x.get(Math)
            x.set(JSON, x.get(JSON) + 1).get(JSON) - n`,
        changes: lines`
            x.set(Math, 2); x.delete(Math)
            for (const i of Array(2000).keys()) x.set({ }, 9); fullGC(); x.set(Math, 2)`,
    },
    dates: {
        subjects: ["new Date(2001, 1, 3)"],
        reads: lines`
            x.getTime()
            x.getFullYear()
            x.getUTCMonth()`,
        changes: ["x.setFullYear(2002, 4); x.getMonth(); x.setTime(2e12); x.getUTCMonth()"],
    },
    regExps: {
        subjects: ["/a(b)/", "new RegExp('a(b)')"],
        reads: lines`
            x.test("abc")
            x.exec("abc")?.length
            "abc".search(x)`,
        changes: lines`
            x.compile("(b)(c)()"); x.compile("d"); fullGC()
            x.exec = () => null`,
    },
    lastIndex: {
        subjects: ["/a/", "/b/y"],
        reads: lines`
            "a".replace(x, "c")
            x.test("a")`,
        changes: ["x.lastIndex = { valueOf: () => 0 }; x.lastIndex = '0'"],
    },
    proxies: {
        script: "const handler = { get: () => 1, has: () => true }, { proxy, revoke } = Proxy.revocable({ a: 2 }, handler)",
        subjects: ["proxy"],
        reads: lines`
            x.a
            x[0]
            "b" in x`,
        changes: lines`
            handler.get = () => 3; delete handler.get; delete handler.has
            revoke()`,
    },
});
