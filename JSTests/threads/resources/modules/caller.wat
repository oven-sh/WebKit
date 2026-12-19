(module
    (import "./body.js" "value" (func $value (result i32)))
    (func (export "call") (result i32)
        (i32.store (i32.const 0) (call $value))
        (i32.load (i32.const 0)))
    (memory (export "memory") 1))
