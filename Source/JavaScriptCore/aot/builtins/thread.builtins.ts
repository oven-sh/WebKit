import * as b from "bun-builtins-table";

const requiresNew = {
  returns: b.never,
  capability: "heap",
  throws: true,
  implementation: b.generic,
} satisfies b.FunctionField;

/** What other threads have written is visible afterwards, as if every function that waits for its turn had run here. */
const synchronizes = {
  capability: "js",
  throws: true,
  marks: ["RunsWaitingJobs"],
  implementation: b.hostCall,
} satisfies b.FunctionField;

const callback = { afterwards: "TouchesOnlyWhatRowNames", this: b.undefined, args: [] } as const;

const withoutArguments = (className: string) =>
  ({ returns: b.instance(className).fresh, capability: "heap", implementation: b.generic }) satisfies b.FunctionField;

const synchronizationClass = (name: string) => b.cppClass(name, "ThreadSynchronization.h");

const notifies = { ...synchronizes, returns: b.u32, uses: { this: b.inspected } } satisfies b.FunctionField;

const newError = {
  args: { message: b.string.loose.optional, options: b.any.optional },
  returns: b.instance("ConcurrentAccessError").unaliased,
  capability: "js",
  throws: b.propagated,
  runsOnlyOperandCode: true,
  uses: { options: [b.readByKey(b.keysNamed("cause"), b.nativeMemory), b.contentsStoredIn(b.nativeMemory)] },
  implementation: b.generic,
} satisfies b.FunctionField;

// Not configurable. A box of the program also has a `value`, and a store to one that the compiler knows nothing about would open this one.
const unreplaceableMembers = ["ThreadLocal.value"];

const threadClass = (name: string, options: b.ClassOptions) => {
  const proto = options.extends ? { ...options.proto } : { ...options.proto, "@@toStringTag": b.property(b.string) };
  return [
    ...b.class(name, { mutability: "AlwaysLocked", constructorCallee: "Function", call: requiresNew, prototypeListsAllMembers: true, ...options, proto }),
    ...b.extend(name, { marks: ["NeedsThreads", "IsAddedByOption", "MayBeAbsent"] }),
    ...[
      "prototype",
      "prototype.constructor",
      ...Object.keys(options.static ?? {}),
      ...Object.keys(proto).map(member => `prototype.${member}`),
    ].flatMap(member => b.extend(`${name}.${member}`, { marks: ["NeedsThreads"] })),
    ...(options.lockedMembers ? ["constructor", ...Object.keys(options.proto!)] : []).flatMap(member =>
      b.extend(`${name}.prototype.${member}`, {
        mutability: unreplaceableMembers.includes(`${name}.${member}`) ? "AlwaysLocked" : "ConstantUnlessWritten",
      }),
    ),
  ];
};

export default b.declarations(
  threadClass("Thread", {
    instanceCppClass: b.cppClass("JSThread"),
    construct: {
      ...synchronizes,
      args: { function: b.callable, passed: b.any.rest },
      // Not fresh, and the result is not kept in a slot: Thread.current is another way to the same object.
      returns: b.instance("Thread"),
      uses: {
        function: [b.called({ ...callback, times: "Later", args: [b.operand("passed")], result: "Escapes" })],
        passed: b.inspected,
      },
      implementation: b.generic,
    },
    static: {
      current: { getter: b.instance("Thread"), capability: "js", implementation: b.generic },
      restrict: {
        args: { object: b.object },
        returns: b.operand("object"),
        capability: "js",
        throws: true,
        uses: { object: [b.everything] },
        implementation: b.hostCall,
      },
    },
    proto: {
      join: { ...synchronizes, returns: b.any, uses: { this: b.inspected } },
      asyncJoin: { ...synchronizes, returns: b.instance("Promise"), uses: { this: [b.retained] } },
      id: { getter: b.f64, capability: "heap", uses: { this: b.inspected }, implementation: b.generic },
    },
  }),

  b.instancesWithoutOwnNames("Thread"),

  threadClass("Lock", {
    instanceCppClass: synchronizationClass("JSThreadLock"),
    types: [b.exactType("Lock")],
    lockedMembers: ["prototype"],
    construct: withoutArguments("Lock"),
    proto: {
      hold: {
        ...synchronizes,
        args: { function: b.callable },
        returns: b.callbackResult("function"),
        uses: { this: b.inspected, function: [b.called({ ...callback, times: "Once", result: "Returned" })] },
        implementation: b.compiled("prelude/threads", "hold"),
      },
      asyncHold: {
        ...synchronizes,
        args: { function: b.any.optional },
        returns: b.instance("Promise"),
        uses: { this: [b.retained], function: [b.called({ ...callback, times: "Later", result: "Escapes" })] },
      },
    },
  }),

  threadClass("Condition", {
    instanceCppClass: synchronizationClass("JSThreadCondition"),
    types: [b.exactType("Condition")],
    lockedMembers: ["prototype"],
    construct: withoutArguments("Condition"),
    proto: {
      wait: { ...synchronizes, args: { lock: b.instance("Lock") }, uses: { this: b.inspected, lock: b.inspected } },
      asyncWait: {
        ...synchronizes,
        args: { lock: b.instance("Lock") },
        returns: b.instance("Promise"),
        uses: { this: [b.retained], lock: [b.retained] },
      },
      notify: notifies,
      notifyAll: notifies,
    },
  }),

  threadClass("ThreadLocal", {
    instanceCppClass: synchronizationClass("JSThreadLocal"),
    lockedMembers: ["prototype"],
    construct: withoutArguments("ThreadLocal"),
    proto: {
      value: {
        getter: b.any,
        capability: "js",
        uses: { this: b.inspected },
        implementation: b.hostCall,
        setter: {
          value: b.any,
          capability: "js",
          uses: { this: b.inspected, value: [b.everything] },
          implementation: b.hostCall,
        },
      },
    },
  }),

  b.instancesWithoutOwnNames("Lock", "Condition", "ThreadLocal"),

  threadClass("ConcurrentAccessError", {
    extends: "Error",
    constructorCallee: "InternalFunction",
    call: newError,
    construct: newError,
    proto: { name: b.property(b.string), message: b.property(b.string) },
  }),
);
