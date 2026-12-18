//@ requireOptions("--regExpSampleInterval=1000", "--regExpLinearEngineTimeShare=1", "--useRegExpLastTurn=0")
//@ runDefault
//@ run("image", "--useRegExpImageMode=1")
//@ run("flat-program", "--useRegExpJIT=0")

// The first alternative reaches Yarr::matchLimit before a race begins. With a table of failed searches, the second then takes quadratic time.

load("./resources/regexp-linear-counts.js", "caller relative");
load("./resources/regexp-time-limit.js", "caller relative");

const subject = "-".repeat(40) + "a".repeat(600000) + "\n!";
const counts = countsOf(() => shouldBeWithin(subject.search(/(?:-+)+[xy]|(?=a*\n)(?=\w*\n)\w\d|!/), subject.length - 1, subject.length - 1, "index"));
shouldBeWithin(counts.answeredByLinearEngine, 1, 1, "answers");

shouldNotHaveTakenMinutes();
