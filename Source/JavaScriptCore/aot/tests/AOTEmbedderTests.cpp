/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTLoadedProgramTestSupport.h"
#include "AOTModuleHost.h"
#include "AOTOperationCallScope.h"
#include "AOTRuntimeTable.h"
#include "AOTSchemaRuntimeOperations.h"
#include "HeapAnalyzer.h"
#include "HeapProfiler.h"
#include "JSCInlines.h"
#include "JSGenericTypedArrayViewInlines.h"
#include "JSPropertyNameEnumerator.h"
#include "JSTypedArrays.h"
#include "ObjectConstructor.h"
#include "TypedArrayInlines.h"

namespace JSC { namespace AOT {

namespace {

constexpr ASCIILiteral programText = R"IR(module m0 path="/main.js" displayPath="main.js" body=f0
entry module=m0
function f0 name="main" kind=Module results=[{type=anything}] {
    v0 = Builtin builtin=GlobalThis
    v1 = PropGet v0 key="captured" [isFreeName]
    v2 = NewClosure v1 function=f1
    v3 = PropGet v0 key="publish" [isFreeName]
    v4 = Call v3, -, v2
    Return
}
function f1 kind=Arrow captures=[{type=anything variableName="captured"}] results=[{type=anything}] {
    Return v0
}
)IR"_s;

// It has no storage. The embedder says how long it is, and each element is its index.
class ArrayOfEmbedder final : public JSArray {
public:
    using Base = JSArray;
    static constexpr unsigned StructureFlags = Base::StructureFlags | OverridesGetOwnPropertyNames | InterceptsGetOwnPropertySlotByIndexEvenWhenLengthIsNotZero | ProhibitsPropertyCaching;

    template<typename, SubspaceAccess>
    static CompleteSubspace* subspaceFor(VM& vm) { return &vm.cellSpace(); }

    DECLARE_INFO;

    static ArrayOfEmbedder* create(JSGlobalObject* realm)
    {
        VM& vm = realm->vm();
        Structure* structure = Structure::create(vm, realm, realm->arrayPrototype(), TypeInfo(DerivedArrayType, StructureFlags), info(), NonArray);
        auto* array = new (NotNull, allocateCell<ArrayOfEmbedder>(vm)) ArrayOfEmbedder(vm, structure);
        array->finishCreation(vm);
        return array;
    }

    void resize(unsigned count) { m_count = count; }

    static bool getOwnPropertySlot(JSObject* object, JSGlobalObject* realm, PropertyName name, PropertySlot& slot)
    {
        if (std::optional<uint32_t> index = parseIndex(name))
            return getOwnPropertySlotByIndex(object, realm, *index, slot);
        if (name != realm->vm().propertyNames->length)
            return false;
        slot.setValue(object, PropertyAttribute::DontDelete | PropertyAttribute::DontEnum, jsNumber(countOf(object)));
        return true;
    }

    static bool getOwnPropertySlotByIndex(JSObject* object, JSGlobalObject*, unsigned index, PropertySlot& slot)
    {
        if (index >= countOf(object))
            return false;
        slot.setValue(object, 0, jsNumber(index));
        return true;
    }

    static void getOwnPropertyNames(JSObject* object, JSGlobalObject*, PropertyNameArrayBuilder& names, DontEnumPropertiesMode)
    {
        for (unsigned index = 0; index < countOf(object); ++index)
            names.add(index);
    }

private:
    ArrayOfEmbedder(VM& vm, Structure* structure)
        : Base(vm, structure, nullptr)
    {
    }

    static unsigned countOf(JSObject* object) { return uncheckedDowncast<ArrayOfEmbedder>(object)->m_count; }

    unsigned m_count { 0 };
};

const ClassInfo ArrayOfEmbedder::s_info = { "Array"_s, &Base::s_info, nullptr, nullptr, CREATE_METHOD_TABLE(ArrayOfEmbedder) };

void testApplyAsksADerivedArrayForItsLength(LoadedProgram& program)
{
    auto* list = ArrayOfEmbedder::create(program.realm());
    list->resize(3);
    JSValue max = program.realms().evaluate(program.realm(), "Math.max"_s);
    auto result = callOperationFromTest(program.vm(), operationAOTApply, &program.instance(), JSValue::encode(max), JSValue::encode(jsUndefined()), JSValue::encode(list));
    AOT_TEST_CHECK(!result.exception && JSValue::decode(result.value).asNumber() == 2);
}

void testForInAsksAnArrayThatProhibitsCachingEachTime(LoadedProgram& program)
{
    auto* list = ArrayOfEmbedder::create(program.realm());
    for (unsigned count : { 0, 0, 2, 0, 3 }) {
        list->resize(count);
        auto result = callOperationFromTest(program.vm(), operationAOTGetPropertyEnumerator, &program.instance(), JSValue::encode(list));
        AOT_TEST_CHECK(!result.exception);
        auto* enumerator = downcast<JSPropertyNameEnumerator>(result.value);
        AOT_TEST_CHECK(enumerator->indexedLength() + enumerator->sizeOfPropertyNames() == count);
    }
}

// With GC_VALIDATION, finishCreation() asserts that the VM expects the cell.
void testShortBigIntsFromTheFreeList(LoadedProgram& program)
{
    auto bigInt = [&](int64_t value) { return JSValue::encode(JSBigInt::createFrom(program.realm(), value)); };
    constexpr int64_t large = int64_t { 1 } << 40;
    for (int64_t operand = 1; operand < 100; ++operand) {
        auto product = callOperationFromTest(program.vm(), operationAOTValueMul, &program.instance(), bigInt(large), bigInt(operand));
        AOT_TEST_CHECK(JSBigInt::toBigInt64(JSValue::decode(product.value)) == large * operand);
        auto difference = callOperationFromTest(program.vm(), operationAOTValueSub, &program.instance(), bigInt(large), bigInt(operand));
        AOT_TEST_CHECK(JSBigInt::toBigInt64(JSValue::decode(difference.value)) == large - operand);
    }
}

class EdgeFinder final : public HeapAnalyzer {
public:
    EdgeFinder(JSCell* from, JSCell* to)
        : m_from(from)
        , m_to(to)
    {
    }

    bool findsEdge()
    {
        m_from->methodTable()->analyzeHeap(m_from, *this);
        return std::exchange(m_found, false);
    }

private:
    void analyzeEdge(JSCell* from, JSCell* to, RootMarkReason) final
    {
        if (from == m_from && to == m_to)
            m_found = true;
    }

    void analyzeVariableNameEdge(JSCell* from, JSCell* to, UniquedStringImpl*) final { analyzeEdge(from, to, RootMarkReason::None); }
    void analyzeIndexEdge(JSCell* from, JSCell* to, uint32_t) final { analyzeEdge(from, to, RootMarkReason::None); }
    void analyzeNode(JSCell*) final { }
    void analyzePropertyNameEdge(JSCell*, JSCell*, UniquedStringImpl*) final { }
    void setOpaqueRootReachabilityReasonForCell(JSCell*, ASCIILiteral) final { }
    void setWrappedObjectForCell(JSCell*, void*) final { }
    void setLabelForCell(JSCell*, const String&) final { }

    JSCell* m_from;
    JSCell* m_to;
    bool m_found { false };
};

void testOnlyAProfilerSeesAScopeInFrontOfCaptures(LoadedProgram& program)
{
    VM& vm = program.vm();
    Strong<JSObject> captured(vm, program.realms().object(program.realm(), "globalThis.published = []; globalThis.publish = Array.prototype.push.bind(published); globalThis.captured = {}"_s));
    importModule(program.realm(), ModuleID(0u), std::nullopt);
    vm.drainMicrotasks();
    Strong<JSObject> closure(vm, program.realms().object(program.realm(), "published[0]"_s));
    EdgeFinder finder(closure.get(), captured.get());

    HeapProfiler& profiler = vm.ensureHeapProfiler();
    profiler.setActiveHeapAnalyzer(&finder);
    AOT_TEST_CHECK(!finder.findsEdge());
    profiler.setActiveHeapAnalyzer(nullptr);

    // The scopes are still listed.
    vm.setActiveHeapAnalyzer(&finder);
    AOT_TEST_CHECK(finder.findsEdge());
    vm.setActiveHeapAnalyzer(nullptr);
}

#if USE(BUN_JSC_ADDITIONS)

constinit std::array<uint8_t, 4> lentBytes { };
constinit unsigned numberOfLentBuffers = 0;

JSUint8Array* createBorrower(JSGlobalObject* realm, int32_t id)
{
    lentBytes = { 1, 2, 3, 4 };
    numberOfLentBuffers = 0;
    JSArrayBufferView::setVectorLender([](JSArrayBufferView* view) {
        ++numberOfLentBuffers;
        return ArrayBuffer::createFromBytesInPlace(view->span(), createSharedTask<void(void*)>([](void*) { }));
    });
    auto* view = JSUint8Array::createWithFastVector(realm, realm->typedArrayStructure(TypeUint8, false), 0, nullptr);
    view->borrowVector(lentBytes.data(), lentBytes.size(), id);
    return view;
}

void testViewBorrowsItsVectorUntilItNeedsABuffer()
{
    Realms realms;
    VM& vm = realms.vm();
    JSUint8Array* view = createBorrower(realms.plain(), 7);
    realms.plain()->putDirect(vm, Identifier::fromString(vm, "view"_s), view);

    vm.heap.collectNow(Sync, CollectionScope::Full);
    realms.evaluate(realms.plain(), "view[0] = view[1] + view.length"_s);
    AOT_TEST_CHECK(lentBytes[0] == 6 && view->borrowsVector() && !numberOfLentBuffers);

    realms.evaluate(realms.plain(), "new Uint8Array(view.buffer)[1] = view.buffer.byteLength"_s);
    AOT_TEST_CHECK(lentBytes[1] == 4 && !view->borrowsVector() && numberOfLentBuffers == 1);
    AOT_TEST_CHECK(view->vector() == lentBytes.data() && view->embedderID() == 7);
}

void testPinningEndsTheBorrowing()
{
    Realms realms;
    JSUint8Array* view = createBorrower(realms.plain(), 7);
    AOT_TEST_CHECK(view->pinStorage() && view->hasArrayBuffer() && numberOfLentBuffers == 1);
    AOT_TEST_CHECK(!view->possiblySharedBuffer()->isDetachable());
    view->unpinStorage();
    AOT_TEST_CHECK(view->possiblySharedBuffer()->isDetachable());
}

void testBorrowedVectorIsNotFreed()
{
    {
        Realms realms;
        createBorrower(realms.plain(), 7);
    }
    AOT_TEST_CHECK((lentBytes == std::array<uint8_t, 4> { 1, 2, 3, 4 }));
}

void testViewOfCompiledCodeHasNoID()
{
    Realms realms;
    auto* view = downcast<JSUint8Array>(realms.object(realms.plain(), "new Uint8Array(4)"_s));
    // Compiled code leaves what is behind the mode as the allocator had it.
    memsetSpan(unsafeMakeSpan(std::bit_cast<uint8_t*>(view), sizeof(JSArrayBufferView)).subspan(JSArrayBufferView::offsetOfMode() + sizeof(TypedArrayMode)), 0xff);
    AOT_TEST_CHECK(view->mode() == FastTypedArray && !view->embedderID() && !view->borrowsVector());
    AOT_TEST_CHECK(view->possiblySharedBuffer() && !view->embedderID());
}

#endif // USE(BUN_JSC_ADDITIONS)

template<LoadedProgramTest body>
constexpr void (*withProgram)() = runNativeTestWithLoadedProgram<embedderTests, programText, body>;

} // namespace

std::span<const NativeTest> embedderTests()
{
    static constexpr NativeTest tests[] = {
        { "embedder/apply-asks-a-derived-array-for-its-length"_s, withProgram<testApplyAsksADerivedArrayForItsLength> },
        { "embedder/for-in-asks-an-array-that-prohibits-caching-each-time"_s, withProgram<testForInAsksAnArrayThatProhibitsCachingEachTime> },
        { "embedder/short-bigints-from-the-free-list"_s, withProgram<testShortBigIntsFromTheFreeList> },
        { "embedder/only-a-profiler-sees-a-scope-in-front-of-captures"_s, withProgram<testOnlyAProfilerSeesAScopeInFrontOfCaptures> },
#if USE(BUN_JSC_ADDITIONS)
        { "embedder/a-view-borrows-its-vector-until-it-needs-a-buffer"_s, testViewBorrowsItsVectorUntilItNeedsABuffer },
        { "embedder/pinning-ends-the-borrowing"_s, testPinningEndsTheBorrowing },
        { "embedder/a-borrowed-vector-is-not-freed"_s, testBorrowedVectorIsNotFreed },
        { "embedder/a-view-of-compiled-code-has-no-id"_s, testViewOfCompiledCodeHasNoID },
#endif
    };
    return tests;
}

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
