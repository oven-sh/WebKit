#pragma once

#if USE(BUN_JSC_ADDITIONS)

namespace JSC {

class VM;

// Interpreter::withEvalOrigin() remembers what VM::onComputeErrorInfo() said of the place that last called eval.
// The host calls this when it would now say something else.
JS_EXPORT_PRIVATE void forgetLastEvalOrigin(VM&);

} // namespace JSC

#endif // USE(BUN_JSC_ADDITIONS)
