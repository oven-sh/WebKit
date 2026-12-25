//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

// indexOf() on an array of atoms that another thread made.
const ofMain = ["alpha", "beta", "gamma"];
shouldBe(new Thread((array, word) => array.indexOf(word), ofMain, "gamma").join(), 2);
shouldBe(new Thread((array, word) => array.indexOf(word), ofMain, "omega").join(), -1);

const [literal, split] = new Thread(() => [["delta", "epsilon"], "zeta eta theta".split(" ")]).join();
shouldBe(literal.indexOf(["epsi", "lon"].join("")), 1);
shouldBe(split.indexOf(["the", "ta"].join("")), 2);
