//@ requireOptions("--useJSThreads=1", "--verifyPublication=2")
load("./resources/harness.js", "caller relative");
load("./resources/publication-routes.js", "caller relative");

asyncTestStart(1);
(async () => {
    for (const route of Object.values(publicationRoutes()))
        await takePublicationRoute(route, fullGC);
    asyncTestPassed();
})().catch(print);
