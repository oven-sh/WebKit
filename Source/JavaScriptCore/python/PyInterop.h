#pragma once

#include "BuiltinNames.h"
#include "GetterSetter.h"
#include "JSWeakMapInlines.h"
#include "ObjectConstructor.h"
#include "PyStaticCode.h"
#include "WeakMapImplInlines.h"

namespace JSC::Py {

JSValue supportAttr(JSString*);
JSValue goOnAwaiting(JSObject* thenable);
inline const CommonIdentifiers& names() { return *vm().propertyNames; }
inline JSValue checked(JSValue result) { return didCallJS(), hasError() ? JSValue() : (noticeChangesOfClasses(), result); }
inline JSString* strOf(PropertyName name) { return jsString(vm(), String(name.uid())); }
inline bool isDunder(StringView name) { return name.length() > 4 && name.startsWith("__"_s) && name.endsWith("__"_s); }
inline JSValue hidden(JSObject* object, Symbol* key) { return object->getDirect(vm(), &key->uid()); }
#define HIDDEN_KEY as<Symbol>(LAZY(Symbol::create(vm(), PrivateSymbolImpl::create(*StringImpl::empty()))))
#define WEAK_MAP as<JSWeakMap>(LAZY(JSWeakMap::create(vm(), global()->weakMapStructure())))
constexpr unsigned dontEnum = static_cast<unsigned>(PropertyAttribute::DontEnum);

JSValue peek(JSObject*, PropertyName); // An own property as it is stored, or the object if that takes code.
JSValue getProperty(JSValue object, PropertyName);
struct SlotOfJS : PropertySlot { // It looks past the prototypes of Python classes.
    SlotOfJS() : PropertySlot(None, InternalMethodType::VMInquiry, &vm()) { }
};
// What Python means by the property that it asks a proxy of one of its objects for.
struct Request {
    enum Kind { Attribute, GenericAttribute, SpecialMethod, Item, ItemOfInstanceDict };
    JSObject* proxy;
    JSObject* target;
    PropertyName name; // All of them if null.
    Kind kind;
    JSValue newKey { }, answer { };
    Held<PyException*> error { };
    SetForScope<Request*> current { rt().request, target ? this : nullptr };
};
bool meansAttribute(JSObject*, JSString* name, bool isStore); // To JavaScript.
bool canBeSelf(JSObject* proxy); // In the methods of its target.
JSValue reboundTo(JSObject* proxy, JSValue method);
JSValue getFor(const Request&, JSValue receiver);
bool setFor(Request&, JSValue receiver, JSValue valueOrEmpty);
JSValue callJS(JSValue function, JSValue thisValue, const Args&, JSValue newTarget = { });
JSValue invokeJS(JSValue object, PropertyName, const Args& = { });
JSString* nameOfKey(JSValue); // Of the property that stands for it, if any.
Maybe existingKey(JSObject* mapping, JSValue);
bool hasKeywords(JSValue); // Python has made it of them.
PyDict* keywordsIn(JSObject*);
bool isConstructedByPython(PyType*); // JavaScript adds nothing.
bool isMixin(PyType*);
void addCompiledFrames(PyException*, JSPromise* toReject = nullptr);
bool isMadeByKw(JSValue keywords);
JSValue asStaticMember(JSValue);
void noteOverride(JSValue function, PyType*, JSString* name);
JSValue overriddenBy(JSValue function);
bool isErrorPrototype(JSObject*);
JSObject* firstOfPython(JSValue); // In the prototype chain that begins there.
inline bool derivesFromPython(JSValue object) { return firstOfPython(object); }
JSValue lookUpPastJS(PyType*, JSString* name); // And what stands in for it.
bool isViewOfClass(JSObject*);
bool isZeroForC(JSObject* scalar);
bool canBeFound(JSObject*, PropertyName);
bool isFoundBeforePython(JSObject*, PropertyName);
inline bool worksOnAnyObject(PyType* type) { return type->layout.classInfo == PyInstance::info() && !type->native; }
PyType* typeForPrototype(JSValue);
PyType* variantOf(PyType*, Values moreBases, PyDict* members = nullptr);
JSObject* prototypeFor(PyType*);
JSObject* overlayOf(JSObject*);
bool hasInstanceAttr(JSObject*, JSString* name);
bool derivesFromTable(PyType*);
bool didDefineClass(JSObject* constructor);
bool publishName(PyType*);
void catchUpWithJS();
bool setName(PyType*, JSValue);
inline bool hasPlainLayout(JSValue value) { return hasJSType(value, FinalObjectType) || hasJSType(value, CompiledObjectType); }
JSValue methodToDecorate(JSValue function, bool isStatic);
// Methods that have a name in each language. Twins call JavaScript, translations call Python.
JSValue keyOfTwin(JSValue);
bool isTranslation(JSValue);
bool isMethodOfJS(JSValue member);
String displayNameOfMember(JSValue);
bool canSend(PyType*, bool isAsync);
JSString* specialFor(PyType*, PropertyName);
JSValue definedBy(PyType*, JSString* name); // Itself, in earnest.
JSValue applyTo(JSValue method, JSValue self, const Args&);
JSValue invokeAbove(JSObject*, PropertyName, JSObject* prototype, const Args&);
JSValue formOf(JSValue descriptor, JSString* name = nullptr); // A function or an accessor that applies it to `this`.
JSValue descriptorOfForm(JSValue);
bool takesSelf(JSValue foreignFunction); // If Python puts it in a class.
JSValue memberFor(JSValue); // If JavaScript does.
JSValue assignedValueOf(JSValue member, bool isStatic);
bool isStaticMember(JSValue);
bool isStaticField(JSValue member); // That cannot be called.
struct StaticRole {
    bool isListed { true };
    bool isShared { false }; // With the instances, in JavaScript too.
    bool prefersInstance { false }; // As `this`.
    bool isInOverlay { false };
};
JSValue staticMemberFor(JSValue functionOrOverlay, StaticRole, JSString* nameInOverlay = nullptr);
StaticRole roleOf(JSValue member);
JSValue originOf(PyType*, JSString* name, JSValue given); // The member that has given it.
bool ignoresInstance(JSValue member);
bool isForInstances(PyType*, JSString* name);
bool standsForBase(JSValue);
JSValue namesakeIn(PyType*, JSString* name); // The method of Python, if JavaScript has another under the name.
JSValue namesakeOf(JSValue twin);
JSValue twinOfNamesake(JSString* name, JSValue namesake);
JSValue bindOwnMethod(JSValue value, JSObject*, JSValue name);
JSValue modelOf(JSValue function);
JSObject* wrappedBy(JSValue mock); // Which inherits from it.
PyType* baseBehind(JSValue); // The first.
PyTuple* knownBasesBehind(JSValue); // If they are several.
void followOrder(JSObject* home, PyType* owner); // In `super`.
PyType* restAfter(PyType* home, PyType* inOrderOf, bool evenIfParentWillDo);
JSValue ownerOfMethod(JSValue function); // The class that has it under its name.
bool isSurelyForInstances(JSValue member);
JSValue newWindow(JSObject* classOrPrototype, JSString* name); // An accessor for what Python has in a class of JavaScript.
JSValue holderOfWindow(JSValue);
bool isGivenByPython(JSObject* face, PropertyName);
bool standsForMember(JSObject* face, PropertyName, JSValue orWill);
bool isListed(JSObject*, JSString* name, JSValue);
JSObject* constructorIn(JSValue initializer); // If JavaScript has it.
PyType* metatypeFor(JSObject* holder, JSValue heir);
inline PyType* firstOf(PyType* type) { return type->follows ? asType(type->bases->at(0)) : type; }
bool needsThis(JSValue);
bool isPlainFunction(JSValue);
bool initializeAs(PyType*, JSObject*, const Args&, PyType* firstCaller = nullptr);
bool hasConstructor(PyType*); // Which does more than to pass the call on.
PyType* knownClass(JSCell*);
bool addForeignTypes(PyModule*);
bool shareVariables();
JSValue valueOfResult(JSValue);

} // namespace JSC::Py
