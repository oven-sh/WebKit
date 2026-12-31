//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--fireNoThreadsWatchpointAtStart=0")
load("./resources/rounds.js", "caller relative");

// Code that calls these is optimized before the first Thread too.
optimized("a", "return a.shift() + 1;", func => shouldBe(func(Array.of(1, 2, 3)), 2));
optimized("a", "return a.sort((x, y) => x - y)[0];", func => shouldBe(func(Array.of(3, 2, 1)), 1));
