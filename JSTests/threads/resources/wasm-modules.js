var wasmBytes = {
    // (module
    //   (type $f (func (result i32)))
    //   (import "env" "callback" (func $callback (param i32) (result i32)))
    //   (memory (export "memory") 1 64)
    //   (table (export "table") 1 funcref)
    //   (func (export "answer") (type $f) (i32.const 42))
    //   (func (export "callBack") (param i32) (result i32) (call $callback (local.get 0)))
    //   (func (export "keep") (param externref) (result externref) (drop (call $callback (i32.const 0))) (local.get 0))
    //   (func (export "callIndirect") (result i32) (call_indirect (type $f) (i32.const 0)))
    //   (func (export "tailCallIndirect") (result i32) (return_call_indirect (type $f) (i32.const 0)))
    //   (func (export "callRef") (param (ref $f)) (result i32) (call_ref $f (local.get 0)))
    //   (func (export "tailCallRef") (param (ref $f)) (result i32) (return_call_ref $f (local.get 0)))
    //   (func (export "grow") (result i32) (memory.grow (i32.const 1))))
    own: Uint8Array.fromBase64("AGFzbQEAAAABlYCAgAAEYAABf2ABfwF/YAFvAW9gAWQAAX8CkICAgAABA2VudghjYWxsYmFjawABA4mAgIAACAABAgAAAwMABISAgIAAAXAAAQWEgICAAAEBAUAH7oCAgAAKBm1lbW9yeQIABXRhYmxlAQAGYW5zd2VyAAEIY2FsbEJhY2sAAgRrZWVwAAMMY2FsbEluZGlyZWN0AAQQdGFpbENhbGxJbmRpcmVjdAAFB2NhbGxSZWYABgt0YWlsQ2FsbFJlZgAHBGdyb3cACArcgICAAAiEgICAAABBKguGgICAAAAgABAAC4mAgIAAAEEAEAAaIAALh4CAgAAAQQARAAALh4CAgAAAQQATAAALhoCAgAAAIAAUAAuGgICAAAAgABUAC4aAgIAAAEEBQAAL"),
    // (module
    //   (import "env" "callback" (func $callback))
    //   (func (export "catches") (result i32)
    //     (try (result i32) (do (call $callback) (i32.const 0)) (catch_all (i32.const 1)))))
    catcher: Uint8Array.fromBase64("AGFzbQEAAAABCAJgAABgAAF/AhABA2VudghjYWxsYmFjawAAAwIBAQcLAQdjYXRjaGVzAAEKDgEMAAZ/EABBABlBAQsL"),
    // (module (func $recurse (export "recurse") (call $recurse)))
    endless: Uint8Array.fromBase64("AGFzbQEAAAABBAFgAAADAgEABwsBB3JlY3Vyc2UAAAoGAQQAEAAL"),
    // (module
    //   (type $a (array (mut i16)))
    //   (import "wasm:js-string" "fromCharCodeArray" (func $read (param (ref null $a) i32 i32) (result (ref extern))))
    //   (func (export "make") (param i32 i32) (result (ref null $a)) (array.new $a (local.get 0) (local.get 1)))
    //   (func (export "setFirst") (param (ref null $a) i32) (array.set $a (local.get 0) (i32.const 0) (local.get 1)))
    //   (func (export "read") (param (ref null $a) i32 i32) (result (ref extern)) (call $read (local.get 0) (local.get 1) (local.get 2))))
    characters: Uint8Array.fromBase64("AGFzbQEAAAABGgRedwFgA2MAf38BZG9gAn9/AWMAYAJjAH8AAiQBDndhc206anMtc3RyaW5nEWZyb21DaGFyQ29kZUFycmF5AAEDBAMCAwEHGgMEbWFrZQABCHNldEZpcnN0AAIEcmVhZAADCiIDCQAgACAB+wYACwsAIABBACAB+w4ACwoAIAAgASACEAAL"),
    // (module (import "env" "table" (table 1 funcref)) (import "env" "memory" (memory 1)))
    importer: Uint8Array.fromBase64("AGFzbQEAAAACnYCAgAACA2VudgV0YWJsZQFwAAEDZW52Bm1lbW9yeQIAAQ=="),
    // (module
    //   (import "env" "memory" (memory 1 64 shared))
    //   (func $isDone (result i32)
    //     (i32.atomic.store (i32.const 4) (i32.const 1))
    //     (i32.atomic.load (i32.const 0)))
    //   (func (export "loop") (param $object externref) (result externref) (local $count i64) (local $float f64)
    //     (loop $again
    //       (local.set $count (i64.add (local.get $count) (i64.const 1)))
    //       (local.set $float (f64.add (local.get $float) (f64.const 1)))
    //       (i32.atomic.store (i32.const 4) (i32.const 1))
    //       (br_if $again (i32.eqz (i32.atomic.load (i32.const 0)))))
    //     (if (i64.ne (local.get $count) (i64.trunc_f64_s (local.get $float))) (then (unreachable)))
    //     (local.get $object))
    //   (func $tailCall (export "tailCall") (param externref) (result externref)
    //     (if (call $isDone) (then (return (local.get 0))))
    //     (return_call $tailCall (local.get 0)))
    //   (func $tree (param i32)
    //     (br_if 0 (i32.or (i32.eqz (local.get 0)) (call $isDone)))
    //     (call $tree (i32.sub (local.get 0) (i32.const 1)))
    //     (call $tree (i32.sub (local.get 0) (i32.const 1))))
    //   (func (export "recurse") (param externref) (result externref) (call $tree (i32.const 60)) (local.get 0))
    //   (func (export "wait") (param externref) (result externref)
    //     (drop (call $isDone))
    //     (drop (memory.atomic.wait32 (i32.const 0) (i32.const 0) (i64.const -1)))
    //     (local.get 0))
    //   (func (export "add") (param i32) (drop (i32.atomic.rmw.add (local.get 0) (i32.const 1))))
    //   (func (export "grow") (result i32) (memory.grow (i32.const 1))))
    shared: Uint8Array.fromBase64("AGFzbQEAAAABDgNgAAF/YAFvAW9gAX8AAhABA2VudgZtZW1vcnkCAwFAAwkIAAEBAgEBAgAHMQYEbG9vcAABCHRhaWxDYWxsAAIHcmVjdXJzZQAEBHdhaXQABQNhZGQABgRncm93AAcKpQEIEABBBEEB/hcCAEEA/hACAAs7AgF+AXwDQCABQgF8IQEgAkQAAAAAAADwP6AhAkEEQQH+FwIAQQD+EAIARQ0ACyABIAKwUgRAAAsgAAsOABAABEAgAA8LIAASAgsYACAARRAAcg0AIABBAWsQAyAAQQFrEAMLCABBPBADIAALEgAQABpBAEEAQn/+AQIAGiAACwsAIABBAf4eAgAaCwYAQQFAAAs="),
    // (module
    //   (type $node (struct (field i32) (field (mut (ref null $node)))))
    //   (func (export "make") (param $count i32) (result anyref) (local $list (ref null $node))
    //     (loop $again
    //       (local.set $list (struct.new $node (local.get $count) (local.get $list)))
    //       (br_if $again (local.tee $count (i32.sub (local.get $count) (i32.const 1)))))
    //     (local.get $list))
    //   (func (export "setNext") (param anyref anyref)
    //     (struct.set $node 1 (ref.cast (ref $node) (local.get 0)) (ref.cast (ref $node) (local.get 1))))
    //   (func (export "sum") (param anyref) (result i32) (local $list (ref null $node)) (local $sum i32)
    //     (local.set $list (ref.cast (ref $node) (local.get 0)))
    //     (loop $again
    //       (local.set $sum (i32.add (local.get $sum) (struct.get $node 0 (local.get $list))))
    //       (br_if $again (i32.eqz (ref.is_null (local.tee $list (struct.get $node 1 (local.get $list)))))))
    //     (local.get $sum)))
    lists: Uint8Array.fromBase64("AGFzbQEAAAABl4CAgAAEXwJ/AGMAAWABfwFuYAJubgBgAW4BfwOEgICAAAMBAgMHmICAgAADBG1ha2UAAAdzZXROZXh0AAEDc3VtAAIK5oCAgAADnICAgAABAWMAA0AgACAB+wAAIQEgAEEBayIADQALIAELkICAgAAAIAD7FgAgAfsWAPsFAAELqoCAgAACAWMAAX8gAPsWACEBA0AgAiAB+wIAAGohAiAB+wIAASIB0UUNAAsgAgs="),
};
