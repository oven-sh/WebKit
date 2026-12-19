//@ skip unless $isWasmPlatform
//@ requireOptions("--useJSThreads=1", "--useBBQJIT=0", "--useOMGJIT=0", "--alwaysUseShadowChicken=1")
load("./buffers-wasm-polls.js", "caller relative");
