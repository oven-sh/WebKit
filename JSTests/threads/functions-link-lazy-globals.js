//@ requireOptions("--useJSThreads=1", "--validateCellLocks=2")
load("./resources/harness.js", "caller relative");

const names = ["WeakMap", "DataView", "Float64Array", "URIError", "Reflect", "isFinite"];

// join() holds the array's lock while toString() is linked, so linking must not change the global object.
{
    const realm = createGlobalObject();
    for (const name of names)
        shouldBe([{ toString: realm.Function(`return typeof ${name};`) }].join(), typeof globalThis[name]);
}

// The first use finds the property, or what has become of it since the function was linked.
for (const [change, check] of [
    [name => "", (use, realm, name) => shouldBe(use(true), realm[name])],
    [name => `${name} = 1`, use => shouldBe(use(true), 1)],
    [name => `let ${name} = 2`, use => shouldBe(use(true), 2)],
    [name => `function ${name}() { return 3; }`, use => shouldBe(use(true)(), 3)],
    [name => `delete ${name}`, (use, realm) => shouldThrow(() => use(true), realm.ReferenceError)],
]) {
    const realm = createGlobalObject();
    const uses = names.map(name => realm.Function("isUsed", `if (isUsed) return ${name};`));
    inParallel(3, () => uses.forEach(use => use(false)));
    names.forEach(name => realm.loadString(change(name)));
    inParallel(3, () => {
        for (let i = 0; i < 3; ++i)
            names.forEach((name, index) => check(uses[index], realm, name));
    });
}
