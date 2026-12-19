//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// Made and compiled by a thread that has ended.
const fromThread = new Thread(() => {
    const regExp = new RegExp("(?<digits>\\d+)" + "!");
    regExp.exec("1!");
    return regExp;
}).join();

for (let i = 0; i < 3; ++i) {
    fullGC();
    shouldBe(fromThread.exec("a12!").groups.digits, "12");
    inParallel(6, index => {
        shouldBe("1!22!".replace(new RegExp(fromThread, "g"), (_, digits) => {
            if (!index)
                edenGC();
            return digits.length;
        }), "12");
        shouldBe(fromThread.exec(`${index}!`).groups.digits, `${index}`);
    });
}

// A thread starts with no last match, and leaves the others' alone.
/(main)/.exec("main");
shouldBe(new Thread(() => RegExp.$1 + RegExp.input).join(), "");
shouldBe(new Thread(() => /(thread)/.test("thread") && RegExp.$1).join(), "thread");
shouldBe(RegExp.$1, "main");

for (let i = 0; i < 10; ++i) {
    shouldBe(new Thread(() => {
        const left = `${RegExp.multiline}${RegExp.input}`;
        RegExp.multiline = /left/.test("left");
        return left;
    }).join(), "false");
}

// It has one in each realm.
const otherRealm = createGlobalObject();
inParallel(3, index => {
    for (let i = 0; i < 3; ++i) {
        /(here\d+)/.test(`here${index}${i}`);
        new otherRealm.RegExp("(there\\d+)").test(`there${index}${i}`);
        (i ? edenGC : fullGC)();
        shouldBe(RegExp.$1, `here${index}${i}`);
        shouldBe(otherRealm.RegExp.$1, `there${index}${i}`);
    }
});
shouldBe(otherRealm.RegExp.$1, "");

// A thread that cannot compile a pattern for lack of stack does not spoil it, for itself or for another.
const nested = new RegExp("(?:".repeat(200) + "(x)" + "|y)".repeat(200));
inParallel(2, () => {
    let attempts = 0;
    (function recurse() {
        try {
            recurse();
        } catch (error) {
            try {
                nested.exec("x");
            } catch { }
            if (++attempts < 10)
                throw error;
        }
    })();
    shouldBe(nested.exec("x")[1], "x");
});
