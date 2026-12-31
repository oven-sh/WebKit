//@ requireOptions("--useJSThreads=1")
load("./resources/harness.js", "caller relative");

for (const [Stack, dispose] of [[DisposableStack, "dispose"], [AsyncDisposableStack, "disposeAsync"]]) {
    const adders = [
        (stack, callback) => stack.use({ [Symbol.dispose]: callback }),
        (stack, callback) => stack.adopt(0, callback),
        (stack, callback) => stack.defer(callback),
    ];

    // No resource is lost.
    {
        const stack = new Stack;
        let disposed = 0;
        inParallel(3, thread => {
            for (let i = 0; i < 3000; ++i)
                adders[thread](stack, () => { ++disposed; });
        });
        assert(!stack.disposed);
        new Thread(() => stack[dispose]()).join();
        assert(stack.disposed);
        shouldBe(disposed, 9000);
    }

    // A resource is either refused, or disposed of once.
    const shared = { stack: new Stack };
    const resources = inParallel(4, thread => {
        const resources = [];
        for (let i = 0; i < 2000; ++i) {
            const { stack } = shared;
            const resource = { added: 0, disposed: 0 };
            resources.push(resource);
            try {
                adders[i % 3](stack, () => { Atomics.add(resource, "disposed", 1); });
                resource.added = 1;
                if (i % 2)
                    (thread % 2 ? stack : stack.move())[dispose]();
            } catch (error) {
                assert(error instanceof ReferenceError, error);
            }
            if (stack.disposed)
                Atomics.compareExchange(shared, "stack", stack, new Stack);
        }
        return resources;
    });
    new Thread(() => shared.stack[dispose]()).join();
    for (const { added, disposed } of resources.flat())
        shouldBe(disposed, added);
}
