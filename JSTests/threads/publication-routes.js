//@ requireOptions("--useJSThreads=1", "--verifyPublication=2")
load("./resources/harness.js", "caller relative");
load("./resources/publication-routes.js", "caller relative");

// FIXME: The publisher does not follow these weak references.
const knownHoles = ["bufferOfView", "viewOfBuffer", "errorFrames"];

asyncTestStart(1);
(async () => {
    for (const [name, route] of Object.entries(publicationRoutes())) {
        if (!knownHoles.includes(name))
            await takePublicationRoute(route, fullGC);
    }
    asyncTestPassed();
})().catch(print);
