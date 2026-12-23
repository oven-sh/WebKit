import * as b from "bun-builtins-table";

const arrayBufferView = b.union(b.instance("TypedArray"), b.instance("DataView"));
const anyArrayBuffer = b.union(b.instance("ArrayBuffer"), b.instance("SharedArrayBuffer"));
const converted = [b.runs("ToPrimitive")];
const madeOfAnything = (name: string) =>
  ({
    args: { operands: b.any.rest },
    returns: b.instance(name).fresh,
    capability: "js",
    throws: true,
    uses: { operands: [b.everything] },
    implementation: b.generic,
  }) satisfies b.FunctionField;

const readsState = [b.readsContents()];
// A class whose constructor uses IntlCollation for one text of its first operand alone, as the stream that decodes one of several formats uses one decoder. The tests are in AOTNativeTestsOfStandInHost.cpp.
const streamOfFormat = (name: string, options: b.ClassOptions = {}) => [
  b.class(name, {
    call: { returns: b.never, capability: "none", throws: true, implementation: b.hostCall },
    construct: {
      args: { format: b.string },
      returns: b.instance(name).fresh,
      capability: "heap",
      throws: true,
      implementation: b.hostCall,
    },
    ...options,
  }),
  ...b.extend(name, {
    usesFeature: ["IntlOther", { feature: "IntlCollation", when: b.whenOperand("format", "brotli") }],
  }),
];
// What hands out an instance of such a class without a call of its constructor.
const madeByHost = { capability: "heap", throws: true, implementation: b.hostCall } satisfies Partial<b.FunctionField>;
const component = {
  getter: b.string,
  capability: "heap",
  uses: { this: readsState },
  implementation: b.hostCall,
} satisfies b.FunctionField;
const askedByName = (returns: b.TableType) =>
  ({
    args: { name: b.string },
    returns,
    capability: "heap",
    uses: { this: readsState },
    implementation: b.hostCall,
  }) satisfies b.FunctionField;
const listed = {
  returns: b.object.fresh,
  capability: "heap",
  uses: { this: [b.retained] },
  implementation: b.hostCall,
} satisfies b.FunctionField;

export default b.declarations(
  b.class("File", { call: madeOfAnything("File"), construct: madeOfAnything("File") }),
  b.class("URL", {
    call: madeOfAnything("URL"),
    construct: madeOfAnything("URL"),
    proto: {
      pathname: component,
      search: component,
      searchParams: { ...component, getter: b.instance("URLSearchParams") },
    },
  }),
  b.class("URLSearchParams", {
    call: madeOfAnything("URLSearchParams"),
    construct: madeOfAnything("URLSearchParams"),
    proto: {
      entries: listed,
      keys: listed,
      values: listed,
      get: askedByName(b.union(b.string, b.null)),
      has: askedByName(b.bool),
      size: { ...component, getter: b.u32 },
      toString: { returns: b.string, capability: "heap", uses: { this: readsState }, implementation: b.hostCall },
    },
  }),
  b.class("TextEncoder", {
    call: madeOfAnything("TextEncoder"),
    construct: madeOfAnything("TextEncoder"),
    proto: {
      encode: {
        args: { input: b.string.optional },
        returns: b.instance("Uint8Array").exactly.fresh,
        capability: "heap",
        throws: true,
        uses: { this: b.inspected },
        implementation: b.hostCall,
      },
      encodeInto: {
        args: { source: b.string, destination: b.instance("Uint8Array") },
        returns: b.object.fresh,
        capability: "heap",
        throws: true,
        uses: { this: b.inspected, destination: [b.writesContents()] },
        implementation: b.hostCall,
      },
    },
  }),
  ...streamOfFormat("DecompressionStream"),
  ...streamOfFormat("StreamOfResult"),
  ...streamOfFormat("StreamInField"),
  b.layout("HolderOfStream", { stream: b.instance("StreamInField") }),
  ...streamOfFormat("StreamInProperty"),
  ...streamOfFormat("StreamOfEntry", {
    proto: { read: { returns: b.u32, capability: "heap", uses: { this: readsState }, implementation: b.hostCall } },
  }),
  ...streamOfFormat("StreamOfNamingMaker"),
  ...streamOfFormat("StreamWithCopy", {
    static: {
      supports: { args: { format: b.string }, returns: b.bool, capability: "none", implementation: b.hostCall },
    },
    proto: {
      copy: {
        returns: b.instance("StreamWithCopy").fresh,
        capability: "heap",
        throws: true,
        uses: { this: readsState },
        implementation: b.hostCall,
      },
    },
  }),
  b.extend("StreamWithCopy", { usesFeature: [{ feature: "Interpreter", when: b.whenBuildAdmitsRuntimeCode }] }),
  b.namespace("Bun", {
    streamOfResult: { ...madeByHost, returns: b.instance("StreamOfResult").fresh },
    holderOfStream: { ...madeByHost, returns: b.ordinaryObjectOf("HolderOfStream").fresh },
    streamInProperty: { ...madeByHost, returns: b.object.fresh, resultProperties: { stream: b.instance("StreamInProperty") } },
    streamOfNamingMaker: { ...madeByHost, returns: b.instance("StreamOfNamingMaker").fresh, usesFeature: ["IntlOther", "IntlCollation"] },
    main: {
      getter: b.any,
      capability: "heap",
      implementation: b.generic,
      setter: { value: b.any, capability: "heap", throws: true, uses: { value: [b.retained] }, implementation: b.generic },
    },
    serve: {
      args: { options: b.object },
      returns: b.object.fresh,
      capability: "js",
      throws: true,
      runsUnseenCode: b.whenOperandHasProperty("options", "app"),
      uses: {
        options: [
          b.runsTransitively(b.named("fetch", "websocket", "message", "close")),
          b.memberCalled(["fetch"], { times: "PerEvent", this: b.undefined, args: [b.any, b.result], result: "Escapes" }),
          b.memberCalled(["websocket", "message"], { times: "PerEvent", this: b.undefined, args: [b.any, b.any], result: "Ignored" }),
          b.memberCalled(["websocket", "close"], { times: "PerEvent", this: b.undefined, args: [b.any, b.any, b.any], result: "Ignored" }),
        ],
      },
      implementation: b.hostCall,
    },
  }),
  b.extend("Bun.main", { marks: ["HoldsPathOfMainModule"] }),
  b.namespace("Bun.FFI", {}),
  b.namespace("Bun.streamOfEntry", {}),
  b.inherits("Bun.streamOfEntry", "StreamOfEntry.prototype"),
  b.namespace("%bun:bundle%", {
    feature: {
      args: { flag: b.string },
      returns: b.bool,
      capability: "none",
      throws: true,
      implementation: b.generic,
    },
  }),
  b.namespace("%NativeFunctions%", {}),
  b.class("Buffer", {
    extends: "Uint8Array",
    jsType: "Uint8ArrayType",
    isNeverPristine: true,
    pristineTest: "InstanceStructure",
    instanceStructureCppExpression: "nullptr",
    types: [b.exactType("Buffer")],
    call: madeOfAnything("Buffer"),
    construct: madeOfAnything("Buffer"),
    static: {
      byteLength: [
        {
          args: { string: b.string, encoding: b.any.optional },
          returns: b.int(0, 3 * (2 ** 31 - 1)),
          capability: "heap",
          throws: true,
          uses: { string: b.inspected, encoding: b.inspected },
          implementation: b.inline("StringUTF8ByteLength", { otherwise: b.hostCall }),
        },
        {
          args: { bytes: b.union(arrayBufferView, anyArrayBuffer) },
          returns: b.int(0, b.checked(2 ** 32, "MAX_ARRAY_BUFFER_SIZE")),
          capability: "none",
          uses: { bytes: b.inspected },
          reads: ["TypedArrayStorage"],
          implementation: b.hostCall,
        },
      ],
    },
    proto: {
      toString: {
        this: b.instance("Uint8Array"),
        args: { encoding: b.any.optional, start: b.any.optional, end: b.any.optional },
        returns: b.string,
        capability: "js",
        throws: true,
        runsOnlyOperandCode: true,
        uses: { this: [b.readsContents()], encoding: converted, start: converted, end: converted },
        implementation: b.hostCall,
      },
    },
  }),
  b.instancesWithoutOwnNames("Buffer", "TextEncoder", "URL", "URLSearchParams"),
);
