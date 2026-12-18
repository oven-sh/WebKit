//@ runDefault
//@ run("no-regexp-jit", "--useRegExpJIT=0", "--useRegExpFlatProgram=0")
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpImageMode=1", "--useRegExpJIT=0")
//@ run("no-sample-timer", "--useRegExpSampleTimer=0", "--regExpSampleInterval=1")

// Each match takes linear time, but reads the long rest of the subject.

load("./resources/regexp-time-limit.js", "caller relative");

function shouldBe(actual, expected, what) {
    if (JSON.stringify(actual) !== JSON.stringify(expected))
        throw new Error(`${what}: expected ${JSON.stringify(expected)} but got ${JSON.stringify(actual)}`);
}

const count = 400000;
shouldBe((";".repeat(count) + " ".repeat(100000)).split(/;(?![^(]*\))/).length, count + 1, "split");

// With few matches and a long rest, each way to search takes less time to pass than it would above, and as long to fail.
const few = 20000;
const subject = "a".repeat(few) + "-".repeat(count) + "\nbc";
const regExp = /a(?![a-]*b)()/g;

function countWhile(condition) {
    let count = 0;
    while (condition())
        ++count;
    return count;
}

shouldBe(subject.match(regExp).length, few, "match");
shouldBe(subject.replace(regExp, "[$1]").length, subject.length + few, "replace");
shouldBe(subject.replace(regExp, match => match + match).length, subject.length + few, "replace with a function");
shouldBe(subject.matchAll(regExp).toArray().length, few, "matchAll");
shouldBe(countWhile(() => regExp.exec(subject)), few, "exec");
shouldBe(countWhile(() => regExp.test(subject)), few, "test");
shouldBe(subject.slice(100).match(regExp).length, few - 100, "substring");

// A lexer tries several patterns at each position.
const tokens = [/[a-]*b/y, /[a-]*c/y, /a/y];
let position = 0;
shouldBe(countWhile(() => tokens.some(token => (token.lastIndex = position, token.test(subject))) && ++position), few, "lexer");

// Each of these reaches Yarr::matchLimit, and is made again with a table of failed searches for all of the subject.
const blocks = `${"a".repeat(40)}${"-=".repeat(2000)}!`.repeat(400) + "b";
shouldBe(blocks.matchAll(/(?:a+)+b|(a+)(?:(-)|(=))*!/g).toArray().length, 400, "tables");

shouldNotHaveTakenMinutes();
