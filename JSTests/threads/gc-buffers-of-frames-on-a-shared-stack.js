//@ requireOptions("--useJSThreads=1", "--useDollarVM=1", "--jsThreadCarriers=1", "--jsThreadSpareCarriers=0", "--jsThreadStacksPerCarrier=1", "--scribbleFreeCells=1")
load("./gc-buffers-of-copied-frames.js", "caller relative");
