//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

function narrow(text) {
    const result = [...text].join("");
    result.charCodeAt(0);
    return result;
}

// Latin-1 characters in 16-bit storage.
function wide(text) {
    const result = ("あ" + text).split("").join("").slice(1);
    new Set([result]);
    return result;
}

// A text is one key, whichever thread made it and whatever its width.
{
    const count = 1000;
    const name = i => "a key that threads make " + i;
    const objects = inParallel(4, thread => {
        const object = { };
        for (let i = 0; i < count; ++i)
            object[thread & 1 ? wide(name(i)) : narrow(name(i))] = i;
        return object;
    });
    const keys = Array.from({ length: count }, (_, i) => i & 1 ? wide(name(i)) : narrow(name(i)));
    inParallel(4, thread => {
        for (let i = 0; i < count; ++i) {
            // One thread reads the characters while another makes the string a key.
            if (thread & 1)
                shouldBe(keys[i].toUpperCase(), name(i).toUpperCase());
            for (const object of objects) {
                shouldBe(object[keys[i]], i);
                assert(Object.hasOwn(object, keys[i]));
            }
            if (!thread && i % 400 === 0)
                edenGC();
        }
    });
}

// Atoms die and come back while other threads look them up. They are too long to become immortal.
{
    const padding = "x".repeat(600);
    inParallel(4, thread => {
        for (let round = 0; round < 4; ++round) {
            for (let i = 0; i < 500; ++i) {
                const object = Object.create(null);
                object[padding + i] = i;
                shouldBe(object[padding + i], i);
                assert(delete object[padding + i]);
            }
            if (thread === round)
                fullGC();
        }
    });
}

// An array of atoms that one thread has made is searched by another.
{
    const arrays = new Thread(() => [["alpha", "beta", "gamma"], "alpha beta gamma".split(" ")]).join();
    for (const array of arrays) {
        shouldBe(array.indexOf(narrow("beta")), 1);
        shouldBe(array.indexOf(wide("gamma")), 2);
    }
}
