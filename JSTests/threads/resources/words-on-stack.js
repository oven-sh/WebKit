// Leaves words on the stack that point at CodeBlocks, as stale ones can. Needs WebAssembly and $vm.

// The 16 KB around the CodeBlock of a function, with those that were made at about the same time. This installs the compilations of the current thread.
const regionOfCode = func => BigInt(/\[(0x[0-9a-f]+)->/i.exec($vm.codeBlockFor(func))[1]) >> 14n;

// A full collection, with a word on the stack for every 128 bytes of the last few regions.
const collectWithWordsFor = (() => {
    // (func $f (param i64 i32) (result i64)
    //     (if (local.get 1) (then (drop (call $f (i64.add (local.get 0) (i64.const 128)) (i32.sub (local.get 1) (i32.const 1))))) (else (call $t)))
    //     (local.get 0))
    const body = [0, 0x20, 1, 4, 0x40, 0x20, 0, 0x42, 0x80, 1, 0x7c, 0x20, 1, 0x41, 1, 0x6b, 0x10, 1, 0x1a, 5, 0x10, 0, 0x0b, 0x20, 0, 0x0b];
    const bytes = new Uint8Array([0, 0x61, 0x73, 0x6d, 1, 0, 0, 0, 1, 10, 2, 0x60, 0, 0, 0x60, 2, 0x7e, 0x7f, 1, 0x7e, 2, 7, 1, 1, 0x65, 1, 0x74, 0, 0, 3, 2, 1, 1, 7, 5, 1, 1, 0x66, 0, 1, 10, body.length + 2, 1, body.length, ...body]);
    let left;
    const next = () => { left.length ? keepWords(left.pop() << 14n, 127) : fullGC(); };
    const keepWords = new WebAssembly.Instance(new WebAssembly.Module(bytes), { e: { t: next } }).exports.f;
    return regions => {
        left = [...new Set(regions)].slice(-8);
        next();
    };
})();
