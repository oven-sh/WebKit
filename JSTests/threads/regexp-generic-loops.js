//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// These keep their position in lastIndex according to the specification, but threads do not move each other's.
function test(regExp, empty) {
    inParallel(4, index => {
        const gap = "-".repeat(1 + 3 * index);
        const subject = `${gap}a`.repeat(10);
        for (let i = 0; i < 100; ++i) {
            shouldBe(regExp[Symbol.replace](subject, "<$1>"), `${gap}<a>`.repeat(10));
            shouldBe(subject.replaceAll(regExp, () => ""), gap.repeat(10));
            shouldBe(subject.match(regExp).length, 10);
            shouldBe(subject.search(regExp), gap.length);
            shouldBe(subject.split(regExp).length, 21);
            shouldBe([...subject.matchAll(regExp)].length, 10);
            shouldBe(empty[Symbol.replace](`${gap}\u{1F600}`, "|"), `${"|-".repeat(gap.length)}|\u{1F600}|`);
        }
    });
    shouldBe(regExp.lastIndex, 0);
}

class Subclass extends RegExp { }
test(/(a)/g, /(?:)/gu);
test(new Subclass("(a)", "g"), new Subclass("", "gu"));

const { exec } = RegExp.prototype;
const positions = [];
RegExp.prototype.exec = function (subject) {
    positions.push(this.lastIndex);
    return exec.call(this, subject);
};
Subclass.prototype.exec = exec;
test(new Subclass("(a)", "g"), new Subclass("", "gu"));

// Any other exec sees every step.
shouldBe("-a-a".replace(/a/g, ""), "--");
shouldBe(positions.splice(0).join(), "0,2,4");
const withGetter = Object.defineProperty(/a/g, "exec", { get() { return positions.push(this.lastIndex), exec; } });
shouldBe("-a-a".match(withGetter).length, 2);
shouldBe(positions.splice(0).join(), "0,2,4");
const behindProxy = Object.setPrototypeOf(/a/g, new Proxy(Subclass.prototype, {
    get(target, key, receiver) {
        if (key === "exec")
            positions.push(receiver.lastIndex);
        return Reflect.get(target, key, receiver);
    },
}));
shouldBe("-a-a".replace(behindProxy, ""), "--");
shouldBe(positions.splice(0).join(), "0,2,4");

shouldThrow(() => "a".replace(Object.freeze(new Subclass("a", "g")), ""), TypeError);
