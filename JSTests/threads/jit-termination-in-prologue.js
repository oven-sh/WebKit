//@ requireOptions("--useJSThreads=1", "--useJSThreadsJIT=1", "--fireNoThreadsWatchpointAtStart=1", "--ignoreDFGRefusalsForThreads=1", "--watchdog=200", "--watchdog-exception-ok")

// Optimized code without a loop finds the trap in its stack check, before it has a frame.
function tree(self, depth) {
    return depth ? self(self, depth - 1) + self(self, depth - 1) : 0;
}

for (let i = 0; i < 4; i++)
    new Thread(tree, tree, 100);
tree(tree, 100);
throw new Error("not terminated");
