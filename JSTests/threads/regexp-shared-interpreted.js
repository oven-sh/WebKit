//@ requireOptions("--useJSThreads=1", "--useRegExpJIT=0")
load("./resources/harness.js", "caller relative");
load("./resources/regexp-matching.js", "caller relative");

matchInParallel(8, 100);
