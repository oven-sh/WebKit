function shouldRequest(source, ...expected) {
    const actual = JSON.stringify($vm.specifiersOfRequestsWithAttributes(source));
    if (actual !== JSON.stringify(expected))
        throw new Error(`bad requests of ${source}: ${actual}`);
}

shouldRequest(`import "a"; import "a" with { }; export * from "a"`, "a");
shouldRequest(`import "a"; import "a" with { k: "v" }; import "a" with { k: "w" }`, "a", "a", "a");
shouldRequest(`import "a" with { k: "v", l: "w" }; export { x } from "a" with { l: "w", k: "v" }`, "a");
shouldRequest(String.raw`import "a" with { k: "v" }; import "a\0k\0v"`, "a", "a\0k\0v");
shouldRequest(String.raw`import "a" with { k: "v", l: "w" }; import "a" with { k: "v\0l\0w" }; import "a\0k\0v" with { l: "w" }`, "a", "a", "a\0k\0v");
shouldRequest(String.raw`import "a" with { "k\0v": "w" }; import "a" with { k: "v\0w" }`, "a", "a");
shouldRequest(String.raw`import "a" with { k: "v" }; import "a\x001:k1:v\x001"; import "\x000"; import ""`, "a", "a\x001:k1:v\x001", "\x000", "");
