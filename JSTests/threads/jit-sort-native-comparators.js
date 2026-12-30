//@ requireOptions("--useJSThreads=1", "--useDollarVM=1")
load("./resources/rounds.js", "caller relative");

// The code is invalidated in a sort() that is the comparator of another.
var folded = 1;
const isArmed = Int8Array.of(0);
const sortsAnother = Array.prototype.sort.bind(filled(17, 1), () => (isArmed[0] && (folded = 2), 0));
const sort = optimized("a", "return [a.sort(sortsAnother), folded][0];", func => func(Array.of(2, 1)));
isArmed[0] = 1;
const array = Array.of(2, 1);
shouldBe(sort(array), array);

const searches = Array.prototype.indexOf.bind(Array.of(2, 3, 4));
optimized("a", "return a.sort(searches).join();", func => shouldBe(func(Array.of(2, 1)), "1,2"));
