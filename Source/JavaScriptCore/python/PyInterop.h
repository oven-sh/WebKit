#pragma once

#include "BuiltinNames.h"
#include "GetterSetter.h"
#include "JSWeakMapInlines.h"
#include "ObjectConstructor.h"
#include "PyStaticCode.h"
#include "WeakMapImplInlines.h"

namespace JSC::Py {

JSValue supportAttr(JSString*);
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
JSValue callJS(JSValue function, JSValue thisValue, const Args&, JSValue newTarget = { });
JSValue invokeJS(JSValue object, PropertyName, const Args& = { });
JSString* nameOfKey(JSValue); // Of the property that stands for it, if any.
Maybe existingKey(JSObject* mapping, JSString* name);
bool hasKeywords(JSValue); // Python has made it of them.
PyDict* keywordsIn(JSObject*);
bool isConstructedByPython(PyType*); // JavaScript adds nothing.
bool isMixin(PyType*);
bool isErrorPrototype(JSObject*);
inline bool worksOnAnyObject(PyType* type) { return type->layout.classInfo == PyInstance::info() && !type->native; }
PyType* typeForPrototype(JSValue);
PyType* variantOf(PyType*, Values moreBases);
JSObject* prototypeFor(PyType*);
JSObject* overlayOf(JSObject*);
bool hasInstanceAttr(JSObject*, JSString* name);
bool isUpToToString(PyType*); // What str() gives.
JSValue formOf(JSValue descriptor); // A function or an accessor that applies it to `this`.
JSValue descriptorOfForm(JSValue);
bool takesSelf(JSValue foreignFunction); // If Python puts it in a class.
JSValue memberFor(JSValue assigned, bool isStatic); // If JavaScript does.
JSValue assignedValueOf(JSValue member, bool isStatic);
bool isStaticMember(JSValue);
bool initializeAs(PyType*, JSObject*, const Args&);
bool addForeignTypes(PyModule*);
JSValue valueOfResult(JSValue);

} // namespace JSC::Py
