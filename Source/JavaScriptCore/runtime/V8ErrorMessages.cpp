/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"
#include "V8ErrorMessages.h"

#include "CodeBlock.h"
#include "Error.h"
#include "ErrorInstanceInlines.h"
#include "ExceptionHelpers.h"
#include "GetterSetter.h"
#include "JSCInlines.h"
#include "JSGlobalProxy.h"
#include "TopExceptionScope.h"
#include "TypeError.h"
#include <wtf/text/MakeString.h>
#include <wtf/text/StringBuilder.h>

namespace JSC {

namespace V8ErrorMessagesInternal {

// In `jsc`, % stands for any text. In `v8`, %1 is the text the first % stood for; as source text, %c1 is a callee, %n1 the operand of `new` and %q1 a literal.
// Of the running built-in function, $0 is the first argument ($T0: with its type), $t the receiver, $f the name, $mType the name as a method of Type
// and $e the element size of the typed array it constructs.
struct Rule {
    ASCIILiteral jsc;
    ASCIILiteral v8;
};

// Of an error that is about a value. The first one ends with the value.
static constexpr Rule valueRules[] = {
    { "% is not a function. (In '%)"_s, "%c1 is not a function"_s },
    { "% is not a function. (evaluating '% instanceof %')"_s, "Right-hand side of 'instanceof' is not callable"_s },
    { "% is not an object (evaluating 'Set.prototype.%"_s, "Method $mSet called on incompatible receiver $t"_s },
    { "% is not an object (evaluating 'Map.prototype.%"_s, "Method $mMap called on incompatible receiver $t"_s },
    { "% is not a function (near '%')"_s, "%1 is not a function"_s },
    { "% is not a constructor (evaluating 'new %')"_s, "%n2 is not a constructor"_s },
    { "% is not a constructor (evaluating '%')"_s, "%1 is not a constructor"_s },
    { "% is not an Object. (evaluating '% in %')"_s, "Cannot use 'in' operator to search for '%q2' in %q3"_s },
};

static constexpr Rule trapRules[] = {
    { "% a null reference%"_s, "dereferencing a null pointer"_s },
};

// A % at the start stands for the name of a built-in function.
static constexpr Rule runtimeRules[] = {
    { "Maximum call stack size exceeded."_s, "Maximum call stack size exceeded"_s },
    { "Cannot access '%' before initialization."_s, "Cannot access '%1' before initialization"_s },
    { "Attempted to assign to readonly property."_s, "Assignment to constant variable."_s },
    { "Cannot access private method or acessor%"_s, "Receiver must be an instance of class"_s },
    { "Promise constructor takes a function argument"_s, "Promise resolver $0 is not a function"_s },
    { "% requires that the second argument must be a function"_s, "$1 is not a function"_s },
    { "{} is not iterable"_s, "object is not iterable (cannot read property Symbol(Symbol.iterator))"_s },
    { "Spread syntax requires ...iterable not be null or undefined"_s, "Spread syntax requires ...iterable[Symbol.iterator] to be a function"_s },
    { "WeakMap keys must be objects or non-registered symbols"_s, "Invalid value used as weak map key"_s },
    { "WeakSet values must be objects or non-registered symbols"_s, "Invalid value used in weak set"_s },
    { "First argument to WeakRef should be an object or a non-registered symbol"_s, "WeakRef: invalid target"_s },
    { "Array length is not writable"_s, "Cannot assign to read only property 'length' of object '[object Array]'"_s },
    { "Attempting to change %"_s, "Cannot redefine property: $1"_s },
    { "Attempting to define property on object that is not extensible."_s, "Cannot define property $1, object is not extensible"_s },
    { "Properties can only be defined on Objects."_s, "Object.$f called on non-object"_s },
    { "Property description must be an object."_s, "Property description must be an object: $2"_s },
    { "Invalid property.  %"_s, "Invalid property descriptor. Cannot both specify accessors and a value or writable attribute, $2"_s },
    { "Object prototype may only be an Object or null."_s, "Object prototype may only be an Object or null: $0"_s },
    { "Prototype value can only be an object or null"_s, "Object prototype may only be an Object or null: $1"_s },
    { "Cannot set prototype of undefined or null"_s, "Object.setPrototypeOf called on null or undefined"_s },
    { "cyclic __proto__ value"_s, "Cyclic __proto__ value"_s },
    { "Cannot set prototype of immutable prototype object"_s, "Immutable prototype object 'Object.prototype' cannot have their prototype set"_s },
    { "Object.% requires that input parameter not be null or undefined"_s, "Cannot convert undefined or null to object"_s },
    { "String.raw requires template not be null or undefined"_s, "Cannot convert undefined or null to object"_s },
    { "Reflect.construct requires the first argument be a constructor"_s, "$0 is not a constructor"_s },
    { "Reflect.construct requires the second argument be an object"_s, "CreateListFromArrayLike called on non-object"_s },
    { "Reflect.apply requires the third argument be an object"_s, "CreateListFromArrayLike called on non-object"_s },
    { "Reflect.% requires the first argument be an object"_s, "Reflect.%1 called on non-object"_s },
    { "second argument to Function.prototype.apply must be an Array-like object%"_s, "CreateListFromArrayLike called on non-object"_s },
    { "|this| is not a function inside Function.prototype.bind"_s, "Bind must be called on a function"_s },
    { "Cannot convert a symbol to a %"_s, "Cannot convert a Symbol value to a %1"_s },
    { "Symbol.keyFor requires that the first argument be a symbol"_s, "$0 is not a symbol"_s },
    { "Symbol.prototype.% requires that |this| be a symbol or a symbol object"_s, "Symbol.prototype.%1 requires that 'this' be a Symbol"_s },
    { "Conversion from 'BigInt' to 'number' is not allowed."_s, "Cannot convert a BigInt value to a number"_s },
    { "Invalid mix of BigInt and other type in %"_s, "Cannot mix BigInt and other types, use explicit conversions"_s },
    { "Content types of source and %"_s, "Cannot mix BigInt and other types, use explicit conversions"_s },
    { "0 is an invalid divisor value."_s, "Division by zero"_s },
    { "BigInt does not support >>> operator"_s, "BigInts have no unsigned right shift, use >> instead"_s },
    { "Negative exponent is not allowed"_s, "Exponent must be positive"_s },
    { "Not an integer"_s, "The number $0 cannot be converted to a BigInt because it is not an integer"_s },
    { "Failed to parse String to BigInt"_s, "Cannot convert $0 to a BigInt"_s },
    { "number of bits %"_s, "Invalid value: not (convertible to) a safe integer"_s },
    { "No default value"_s, "Cannot convert object to primitive value"_s },
    { "Right hand side of instanceof is not an object"_s, "Right-hand side of 'instanceof' is not an object"_s },
    { "Cannot call a class constructor without |new|"_s, "Class constructors cannot be invoked without 'new'"_s },
    { "Cannot call a class constructor % without |new|"_s, "Class constructor %1 cannot be invoked without 'new'"_s },
    { "Cannot call a constructor % without |new|"_s, "%1 constructor cannot be invoked without 'new'"_s },
    { "calling % constructor without new is invalid"_s, "Constructor %1 requires 'new'"_s },
    { "'super()' must be called in derived constructor %"_s, "Must call super constructor in derived class before accessing 'this' or returning from derived constructor"_s },
    { "'super()' can't be called more than once in a constructor."_s, "Super constructor may only be called once"_s },
    { "Cannot return a non-object type in the constructor of a derived class%"_s, "Derived constructors may only return object or undefined"_s },
    { "Array length must be a positive integer of safe magnitude."_s, "Invalid array length"_s },
    { "Array size is not a small enough positive integer."_s, "Invalid array length"_s },
    { "reduce of empty array with no initial value"_s, "Reduce of empty array with no initial value"_s },
    { "reduceRight of empty array with no initial value"_s, "Reduce of empty array with no initial value"_s },
    { "Array.prototype.% callback must be a function"_s, "$T0 is not a function"_s },
    { "% requires the comparator argument to be a function or undefined"_s, "The comparison function must be either a function or undefined: $0"_s },
    { "Array index out of range"_s, "Invalid index : $0"_s },
    { "%.prototype.% requires that |this| not be null or undefined"_s, "%1.prototype.%2 called on null or undefined"_s },
    { "String.prototype.repeat argument must be %"_s, "Invalid count value: $0"_s },
    { "argument does not match any normalization form"_s, "The normalization form should be one of NFC, NFD, NFKC, NFKD."_s },
    { "Argument to String.prototype.% cannot be a RegExp"_s, "First argument to String.prototype.%1 must not be a regular expression"_s },
    { "String.prototype.% argument must not be a non-global regular expression"_s, "String.prototype.%1 called with a non-global RegExp argument"_s },
    { "Arguments contain a value that is out of range of code points"_s, "Invalid code point $0"_s },
    { "toFixed() argument must be between 0 and 100"_s, "toFixed() digits argument must be between 0 and 100"_s },
    { "thisNumberValue called on incompatible %"_s, "Number.prototype.$f requires that 'this' be a Number"_s },
    { "Invalid Date"_s, "Invalid time value"_s },
    { "Invalid flags supplied to RegExp constructor."_s, "Invalid flags supplied to RegExp constructor '$1'"_s },
    { "Builtin RegExp exec can only be called on a RegExp object"_s, "Method RegExp.prototype.exec called on incompatible receiver $t"_s },
    { "URI error"_s, "URI malformed"_s },
    { "String contained an illegal UTF-16 sequence."_s, "URI malformed"_s },
    { "JSON.stringify cannot serialize BigInt."_s, "Do not know how to serialize a BigInt"_s },
    { "JSON.stringify cannot serialize cyclic structures%"_s, "Converting circular structure to JSON"_s },
    { "ArrayBuffer length minus the byteOffset is not a multiple of the element size"_s, "byte length of $f should be a multiple of $e"_s },
    { "byteOffset modulo TypedArray.BYTES_PER_ELEMENT must be 0"_s, "start offset of $f should be a multiple of $e"_s },
    { "Range consisting of offset and length are out of bounds"_s, "offset is out of bounds"_s },
    { "Offset should not be negative"_s, "offset is out of bounds"_s },
    { "Receiver should be a typed array view"_s, "this is not a typed array."_s },
    { "Receiver must be ArrayBuffer"_s, "Method $mArrayBuffer called on incompatible receiver $t"_s },
    { "Buffer is already detached"_s, "Cannot perform Construct on a detached ArrayBuffer"_s },
    { "Receiver is detached"_s, "Cannot perform ArrayBuffer.prototype.$f on a detached ArrayBuffer"_s },
    { "Underlying ArrayBuffer has been detached from the view or out-of-bounds"_s, "Cannot perform %TypedArray%.prototype.$f on a detached or out-of-bounds ArrayBuffer"_s },
    { "Expected ArrayBuffer for the first argument."_s, "First argument to DataView constructor must be an ArrayBuffer"_s },
    { "byteOffset exceeds source ArrayBuffer byteLength"_s, "Start offset $1 is outside the bounds of the buffer"_s },
    { "Out of bounds access"_s, "Offset is outside the bounds of the DataView"_s },
    { "Argument needs to be a typed array."_s, "$0 is not an integer typed array."_s },
    { "|this| is not a Promise"_s, "Method Promise.prototype.then called on incompatible receiver $t"_s },
    { "% operation called on non-% object"_s, "Method $m%1 called on incompatible receiver $t"_s },
    { "Called % function on a non-% object"_s, "Method $m%1 called on incompatible receiver $t"_s },
    { "A Proxy's 'target' should be an Object"_s, "Cannot create proxy with a non-object as target or handler"_s },
    { "A Proxy's 'handler' should be an Object"_s, "Cannot create proxy with a non-object as target or handler"_s },
    { "Proxy object's '%' trap returned falsy value for property '%'"_s, "'%1' on proxy: trap returned falsish for property '%2'"_s },
    { "Proxy's '%' trap returned falsy value for property '%'"_s, "'%1' on proxy: trap returned falsish for property '%2'"_s },
    { "Proxy object's 'target' has the non-configurable property '%' that was not in the result from the 'ownKeys' trap"_s, "'ownKeys' on proxy: trap result did not include '%1'"_s },
    { "Proxy object's non-extensible 'target' has configurable property '%' that was not in the result from the 'ownKeys' trap"_s, "'ownKeys' on proxy: trap result did not include '%1'"_s },
    { "Generator is executing"_s, "Generator is already running"_s },
    { "'arguments', 'callee', and 'caller' cannot be accessed in this context."_s, "'caller', 'callee', and 'arguments' properties may not be accessed on strict mode functions or the arguments objects for calls to them"_s },
    { "invalid language tag: %"_s, "Invalid language tag: %1"_s },
    { "invalid time zone: %"_s, "Invalid time zone specified: %1"_s },
    { "currency must be a string"_s, "Currency code is required with currency style."_s },
    { "Can't create duplicate variable: '%'"_s, "Identifier '%1' has already been declared"_s },
    { "Can't create duplicate variable that shadows a global property: '%'"_s, "Identifier '%1' has already been declared"_s },
    { "Can't create duplicate variable in eval: '%'"_s, "Identifier '%1' has already been declared"_s },
    { "Out of bounds memory access%"_s, "memory access out of bounds"_s },
    { "Unreachable code should not be executed%"_s, "unreachable"_s },
    { "Division by zero%"_s, "divide by zero"_s },
    { "Unaligned memory access%"_s, "operation does not support unaligned accesses"_s },
    { "Out of bounds table access%"_s, "table index is out of bounds"_s },
    { "Out of bounds call_indirect%"_s, "table index is out of bounds"_s },
    { "call_indirect to a null table entry%"_s, "null function"_s },
    { "call_indirect to a signature that does not match%"_s, "function signature mismatch"_s },
    { "Out of bounds Trunc operation%"_s, "float unrepresentable in integer range"_s },
    { "Integer overflow%"_s, "divide result unrepresentable"_s },
    { "Out of bounds array.%"_s, "array element access out of bounds"_s },
    { "ref.cast failed %"_s, "illegal cast"_s },
    { "Error was suppressed during disposal"_s, "An error was suppressed during disposal"_s },
};

static constexpr Rule syntaxRules[] = {
    { "Unexpected end of script. Expected ')' to end an argument list."_s, "missing ) after argument list"_s },
    { "%. Expected ')' to end an argument list."_s, "missing ) after argument list"_s },
    { "%. const declared variable '%' must have an initializer."_s, "Missing initializer in const declaration"_s },
    { "%. Expected an initializer in destructuring variable declaration."_s, "Missing initializer in destructuring declaration"_s },
    { "%. Try statements must have at least a catch or finally block."_s, "Missing catch or finally after try"_s },
    { "%. import call expects %"_s, "Cannot use import statement outside a module"_s },
    { "%. Attempted to redeclare the label '%'."_s, "Label '%2' has already been declared"_s },
    { "Unexpected token '='. Expected a ':' following the property name %"_s, "Invalid shorthand property initializer"_s },
    { "%. getter functions must have no parameters."_s, "Getter must not have any formal parameters."_s },
    { "%. setter functions must have one parameter."_s, "Setter must have exactly one formal parameter."_s },
    { "%. Rest parameter should be the last parameter %"_s, "Rest parameter must be last formal parameter"_s },
    { "%. Ambiguous unary expression in the left hand side of the exponentiation %"_s, "Unary operator used immediately before exponentiation expression. Parenthesis must be used to disambiguate operator precedence"_s },
    { "%. Cannot use 'let' as an identifier name for a LexicalDeclaration."_s, "let is disallowed as a lexically bound name"_s },
    { "Unexpected keyword 'default'. Expected '}' to end a body of a 'switch'."_s, "More than one default clause in switch statement"_s },
    { "Unexpected identifier '%'. can only declare a single variable in an enumeration."_s, "Invalid left-hand side in for-%1 loop: Must have a single binding."_s },
    { "Unexpected end of script%"_s, "Unexpected end of input"_s },
    { "Unexpected token '%'. %"_s, "Unexpected token '%1'"_s },
    { "Unexpected identifier '%'. %"_s, "Unexpected identifier '%1'"_s },
    { "Unexpected keyword '%'%"_s, "Unexpected token '%1'"_s },
    { "Unexpected number %"_s, "Unexpected number"_s },
    { "Unexpected string literal %"_s, "Unexpected string"_s },
    { "Unexpected use of reserved word '%' in strict mode%"_s, "Unexpected strict mode reserved word"_s },
    { "Unexpected use of reserved word %"_s, "Unexpected reserved word"_s },
    { "Unexpected private name %"_s, "Unexpected identifier '%1'"_s },
    { "Cannot use the keyword '%' as %"_s, "Unexpected token '%1'"_s },
    { "Cannot use the reserved word '%' as % in strict mode."_s, "Unexpected strict mode reserved word"_s },
    { "Cannot use the reserved word %"_s, "Unexpected reserved word"_s },
    { "Cannot use 'yield' as % in strict mode."_s, "Unexpected strict mode reserved word"_s },
    { "Cannot use 'await' as %"_s, "Unexpected reserved word"_s },
    { "Cannot declare a % twice: '%'."_s, "Identifier '%2' has already been declared"_s },
    { "Cannot declare a % that shadows %: '%'."_s, "Identifier '%3' has already been declared"_s },
    { "Cannot declare an imported binding name twice: '%'."_s, "Identifier '%1' has already been declared"_s },
    { "Cannot declare a parameter named '%' in strict mode as it has already been declared."_s, "Duplicate parameter name not allowed in this context"_s },
    { "Duplicate parameter '%' not allowed in %"_s, "Duplicate parameter name not allowed in this context"_s },
    { "Return statements are only valid inside functions."_s, "Illegal return statement"_s },
    { "'break' is only valid inside a switch or loop statement."_s, "Illegal break statement"_s },
    { "'continue' is only valid inside a loop statement."_s, "Illegal continue statement: no surrounding iteration statement"_s },
    { "Cannot use the undeclared label '%'."_s, "Undefined label '%1'"_s },
    { "Left side of assignment is not a reference."_s, "Invalid left-hand side in assignment"_s },
    { "Postfix % operator applied to value that is not a reference."_s, "Invalid left-hand side expression in postfix operation"_s },
    { "Prefix % operator applied to value that is not a reference."_s, "Invalid left-hand side expression in prefix operation"_s },
    { "The % operator requires a reference expression."_s, "Invalid left-hand side expression in prefix operation"_s },
    { "Unterminated regular expression literal %"_s, "Invalid regular expression: missing /"_s },
    { "Invalid regular expression: invalid flags"_s, "Invalid regular expression flags"_s },
    { "Multiline comment was not closed properly"_s, "Invalid or unexpected token"_s },
    { "Invalid character%"_s, "Invalid or unexpected token"_s },
    { "Incomplete unicode escape in identifier%"_s, "Invalid or unexpected token"_s },
    { "Invalid unicode escape in identifier%"_s, "Invalid or unexpected token"_s },
    { "No identifiers allowed directly after numeric literal"_s, "Invalid or unexpected token"_s },
    { "No % digits after %"_s, "Invalid or unexpected token"_s },
    { "Unterminated string literal%"_s, "Invalid or unexpected token"_s },
    { "Decimal integer literals with a leading zero are forbidden in strict mode"_s, "Octal literals are not allowed in strict mode."_s },
    { "The only valid numeric escape in strict mode is '\\0'"_s, "Octal escape sequences are not allowed in strict mode."_s },
    { "'with' statements are not valid in strict mode."_s, "Strict mode code may not include a with statement"_s },
    { "Cannot delete unqualified property '%' in strict mode."_s, "Delete of an unqualified identifier in strict mode."_s },
    { "Cannot declare a variable named % in strict mode."_s, "Unexpected eval or arguments in strict mode"_s },
    { "Cannot modify '%' in strict mode."_s, "Unexpected eval or arguments in strict mode"_s },
    { "import.meta is only valid inside modules."_s, "Cannot use 'import.meta' outside a module"_s },
    { "for-await-of can only be used in an async function or async generator."_s, "Unexpected reserved word"_s },
    { "new.target is %"_s, "new.target expression is not allowed here"_s },
    { "super is not valid in this context."_s, "'super' keyword unexpected here"_s },
    { "Cannot declare multiple constructors in a single class."_s, "A class may only have one constructor"_s },
    { "Cannot declare a getter or setter named 'constructor'."_s, "Class constructor may not be an accessor"_s },
    { "Cannot declare a static % named 'prototype'."_s, "Classes may not have a static property named 'prototype'"_s },
    { "Cannot reference undeclared private names: \"%\"%"_s, "Private field '%1' must be declared in an enclosing class"_s },
    { "Cannot delete private field %"_s, "Private fields can not be deleted"_s },
    { "Function statements must have a name."_s, "Function statements require a function name"_s },
    { "Attempted to redefine __proto__ property."_s, "Duplicate __proto__ fields are not allowed in object literals"_s },
    { "'use strict' directive not allowed inside a function with a non-simple parameter list."_s, "Illegal 'use strict' directive in function with non-simple parameter list"_s },
    { "Cannot call constructor in an optional chain."_s, "Invalid optional chain from new expression"_s },
    { "Cannot use tagged templates in an optional chain."_s, "Invalid tagged template on optional chain"_s },
    { "Cannot have a newline after 'throw'."_s, "Illegal newline after throw"_s },
    { "Cannot assign to the loop variable inside a for-% loop header."_s, "for-%1 loop variable declaration may not have an initializer."_s },
    { "\\u can only be followed by a Unicode character sequence"_s, "Invalid Unicode escape sequence"_s },
    { "\\x can only be followed by a hex character sequence"_s, "Invalid hexadecimal escape sequence"_s },
};

static constexpr Rule regExpRules[] = {
    { "regular expression too large"_s, "Regular expression too large"_s },
    { "nothing to repeat"_s, "Nothing to repeat"_s },
    { "incomplete {} quantifier for Unicode pattern"_s, "Incomplete quantifier"_s },
    { "invalid quantifier"_s, "Invalid quantifier"_s },
    { "missing )"_s, "Unterminated group"_s },
    { "unmatched ] or } bracket for Unicode pattern"_s, "Lone quantifier brackets"_s },
    { "unmatched parentheses"_s, "Unmatched ')'"_s },
    { "unrecognized character after (\?"_s, "Invalid group"_s },
    { "invalid group specifier name"_s, "Invalid capture group name"_s },
    { "duplicate group specifier name"_s, "Duplicate capture group name"_s },
    { "missing terminating ] for character class"_s, "Unterminated character class"_s },
    { "range out of order in character class"_s, "Range out of order in character class"_s },
    { "invalid range in character class for Unicode pattern"_s, "Invalid character class"_s },
    { "missing terminating } for class string disjunction"_s, "Invalid escape"_s },
    { "invalid Unicode %"_s, "Invalid Unicode escape"_s },
    { "invalid backreference for Unicode pattern"_s, "Invalid escape"_s },
    { "invalid \\k<> named backreference"_s, "Invalid named capture referenced"_s },
    { "invalid escaped character for Unicode pattern"_s, "Invalid escape"_s },
    { "invalid octal escape for Unicode pattern"_s, "Invalid decimal escape"_s },
    { "invalid \\c escape for Unicode pattern"_s, "Invalid unicode escape"_s },
    { "invalid property expression"_s, "Invalid property name"_s },
    { "invalid operation in class set"_s, "Invalid set operation in character class"_s },
    { "negated class set may contain strings"_s, "Negated character class may contain strings"_s },
    { "invalid class set character"_s, "Invalid character in character class"_s },
    { "invalid regular expression modifier"_s, "Invalid group"_s },
    { "too many captures"_s, "Too many captures"_s },
};

using Captures = Vector<StringView, 4>;

// Each literal is at the first place where it fits, the last one at the end. A % at the start stands for `lengthToSkip` characters or more.
static bool matches(StringView pattern, StringView text, Captures& captures, unsigned lengthToSkip = 0)
{
    size_t wildcard = pattern.find('%');
    if (wildcard == notFound)
        return pattern == text;
    StringView tail = pattern.substring(pattern.reverseFind('%') + 1);
    if (text.length() < wildcard + tail.length() || !text.startsWith(pattern.left(wildcard)) || !text.endsWith(tail))
        return false;
    text = text.substring(wildcard, text.length() - wildcard - tail.length());
    for (pattern = pattern.substring(wildcard + 1); (wildcard = pattern.find('%')) != notFound; pattern = pattern.substring(wildcard + 1)) {
        size_t end = text.find(pattern.left(wildcard), std::exchange(lengthToSkip, 0));
        if (end == notFound)
            return false;
        captures.append(text.left(end));
        text = text.substring(end + wildcard);
    }
    captures.append(text);
    return true;
}

static bool isIdentifierPart(char16_t character)
{
    return isASCIIAlphanumeric(character) || character == '_' || character == '$' || !isASCII(character);
}

static bool isIdentifier(StringView text)
{
    if (text.isEmpty() || isASCIIDigit(text[0]))
        return false;
    for (auto character : text.codeUnits()) {
        if (!isIdentifierPart(character))
            return false;
    }
    return true;
}

static size_t indexAfterClosingBracket(StringView text, size_t start)
{
    unsigned depth = 0;
    for (size_t i = start; i < text.length(); i++) {
        char16_t character = text[i];
        if (character == '"' || character == '\'' || character == '`') {
            for (i++; i < text.length() && text[i] != character; i++) {
                if (text[i] == '\\')
                    i++;
            }
        } else if (character == '(' || character == '[' || character == '{')
            depth++;
        else if ((character == ')' || character == ']' || character == '}') && !--depth)
            return i + 1;
    }
    return text.length();
}

// CallPrinter
static void appendExpression(StringBuilder& builder, StringView source, unsigned depth = 0)
{
    source = source.trim(isASCIIWhitespace<char16_t>);
    for (size_t i = 0; i < source.length();) {
        char16_t character = source[i];
        if (isASCIIWhitespace(character) && i && !(isIdentifierPart(source[i - 1]) && isIdentifierPart(source[i + 1]))) {
            i++;
            continue;
        }
        if (character != '(' && character != '[' && character != '{') {
            builder.append(character);
            i++;
            continue;
        }
        size_t end = indexAfterClosingBracket(source, i);
        StringView inside = source.substring(i + 1, end - i - 2);
        if (character == '(' && i)
            builder.append("(...)"_s);
        else if (character == '[' && i && inside.length() > 2 && (inside[0] == '"' || inside[0] == '\'') && isIdentifier(inside.substring(1, inside.length() - 2)))
            builder.append('.', inside.substring(1, inside.length() - 2));
        else if (character == '{' || depth == 8 || inside.contains('{') || inside.contains("=>"_s))
            builder.append("(intermediate value)"_s);
        else if (character == '[' && !i) {
            builder.append('[');
            appendExpression(builder, inside, depth + 1);
            builder.append(']');
        } else
            builder.append(source.substring(i, end - i));
        i = end;
    }
}

static StringView stripCallArguments(StringView source)
{
    if (!source.endsWith(')'))
        return source;
    for (size_t i = 0; i < source.length(); i++) {
        if (source[i] != '(' && source[i] != '[')
            continue;
        size_t end = indexAfterClosingBracket(source, i);
        if (end == source.length())
            return i ? source.left(i) : source;
        i = end - 1;
    }
    return source;
}

static CallFrame* runningBuiltinFrame(VM& vm)
{
    CallFrame* callFrame = vm.topCallFrame;
    if (!callFrame || callFrame->isEmptyTopLevelCallFrameForDebugger() || callFrame->isZombieFrame() || callFrame->isNativeCalleeFrame() || vm.hasCompiledCode())
        return nullptr;
    if (static_cast<void*>(callFrame) == vm.topEntryFrame)
        return nullptr;
    CodeBlock* codeBlock = callFrame->codeBlock();
    if (!codeBlock)
        return callFrame;
    return codeBlock->unlinkedCodeBlock()->isBuiltinFunction() && !callFrame->codeOrigin().inlineCallFrame() ? callFrame : nullptr;
}

static String calleeDisplayName(VM& vm, CallFrame* callFrame)
{
    return getCalculatedDisplayName(vm, callFrame->jsCallee());
}

static String expand(JSGlobalObject* globalObject, StringView text, const Captures& captures)
{
    StringBuilder builder(OverflowPolicy::RecordOverflow);
    auto appendCapture = [&](size_t& i) {
        char16_t kind = isASCIIDigit(text[i + 1]) ? 0 : text[i + 1];
        size_t digit = i + (kind ? 2 : 1);
        if (digit >= text.length() || !isASCIIDigit(text[digit]))
            return false;
        StringView capture = captures[text[digit] - '1'];
        if (kind == 'c')
            appendExpression(builder, capture);
        else if (kind == 'n')
            appendExpression(builder, stripCallArguments(capture));
        else if (kind == 'q' && capture.length() > 1 && (capture[0] == '"' || capture[0] == '\''))
            builder.append(capture.substring(1, capture.length() - 2));
        else
            builder.append(capture);
        i = digit;
        return true;
    };
    for (size_t i = 0; i < text.length(); i++) {
        if (text[i] == '%' && i + 1 < text.length() && appendCapture(i))
            continue;
        if (text[i] != '$') {
            builder.append(text[i]);
            continue;
        }
        VM& vm = globalObject->vm();
        CallFrame* callFrame = runningBuiltinFrame(vm);
        if (!callFrame)
            return { };
        switch (char16_t kind = text[++i]) {
        case 't':
            builder.append(describeAsV8(globalObject, callFrame->thisValue()));
            break;
        case 'f':
            builder.append(calleeDisplayName(vm, callFrame));
            break;
        case 'e': {
            String name = calleeDisplayName(vm, callFrame);
            builder.append(name.contains("64"_s) ? '8' : name.contains("32"_s) ? '4' : '2');
            break;
        }
        case 'm': {
            String name = calleeDisplayName(vm, callFrame);
            bool isGetter = name.startsWith("get "_s);
            if (isGetter)
                builder.append("get "_s);
            if (text[++i] == '%')
                appendCapture(i);
            else {
                size_t end = text.find(' ', i);
                builder.append(text.substring(i, end - i));
                i = end - 1;
            }
            builder.append(".prototype."_s, StringView(name).substring(isGetter ? 4 : 0));
            break;
        }
        case 'T': {
            JSValue value = callFrame->argument(text[++i] - '0');
            if (value.isObject())
                builder.append("object"_s);
            else if (value.isUndefined())
                builder.append("undefined"_s);
            else if (value.isString())
                builder.append("string \""_s, describeAsV8(globalObject, value), '"');
            else
                builder.append(jsTypeStringForValue(globalObject, value)->tryGetValue().data, ' ', describeAsV8(globalObject, value));
            break;
        }
        default:
            builder.append(describeAsV8(globalObject, callFrame->argument(kind - '0')));
        }
    }
    return builder.hasOverflowed() ? String() : builder.toString();
}

static bool isBuiltinNameCharacter(char16_t character)
{
    return isASCIIAlphanumeric(character) || character == '.' || character == '%';
}

// By the first character of a message, modulo 32, a bit for each rule that may match it.
using RuleIndex = std::array<std::array<uint64_t, 2>, 32>;

static constexpr RuleIndex indexRules(std::span<const Rule> rules)
{
    RuleIndex index { };
    for (size_t i = 0; i < rules.size(); i++) {
        char first = *rules[i].jsc.characters();
        for (unsigned character = 0; character < index.size(); character++) {
            if (first == '%' || static_cast<unsigned>(first) % index.size() == character)
                index[character][i / 64] |= 1ULL << (i % 64);
        }
    }
    return index;
}

static String applyRules(JSGlobalObject* globalObject, std::span<const Rule> rules, const RuleIndex& index, StringView message, unsigned lengthToSkip, bool startsWithName)
{
    if (message.isEmpty())
        return { };
    char16_t first = message[0];
    char16_t last = message[message.length() - 1];
    Captures captures;
    const auto& candidates = index[first % index.size()];
    for (size_t word = 0; word < candidates.size(); word++) {
        for (uint64_t bits = candidates[word]; bits; bits &= bits - 1) {
            const Rule& rule = rules[word * 64 + std::countr_zero(bits)];
            auto pattern = rule.jsc.span8();
            if (pattern.back() != last && pattern.back() != '%')
                continue;
            captures.shrink(0);
            if (!matches(rule.jsc, message, captures, lengthToSkip))
                continue;
            if (!startsWithName || pattern.front() != '%' || captures[0].containsOnly<isBuiltinNameCharacter>())
                return expand(globalObject, rule.v8, captures);
        }
    }
    return { };
}

template<const auto& rules>
static String applyRules(JSGlobalObject* globalObject, StringView message, unsigned lengthToSkip = 0, bool startsWithName = false)
{
    static_assert(std::size(rules) <= 128);
    static constexpr RuleIndex index = indexRules(rules);
    return applyRules(globalObject, rules, index, message, lengthToSkip, startsWithName);
}

static StringView lastPrivateName(StringView source, bool& isWrite)
{
    size_t start = source.reverseFind(".#"_s);
    if (start == notFound)
        return { };
    size_t end = start + 2;
    while (end < source.length() && isIdentifierPart(source[end]))
        end++;
    isWrite = source.substring(end).trim(isASCIIWhitespace<char16_t>).startsWith('=');
    return source.substring(start + 1, end - start - 1);
}

static String specialCaseMessage(JSGlobalObject* globalObject, StringView message)
{
    VM& vm = globalObject->vm();
    bool isLengthError = message == "Out of memory"_s || message.startsWith("length "_s) || message.startsWith("Length "_s);
    CallFrame* callFrame = isLengthError ? runningBuiltinFrame(vm) : nullptr;
    String name = callFrame ? calleeDisplayName(vm, callFrame) : String();
    bool constructsArrayBuffer = name.endsWith("ArrayBuffer"_s);
    bool constructsTypedArray = name.endsWith("Array"_s) && name != "Array"_s;
    if (message == "Out of memory"_s && constructsTypedArray && callFrame->argument(0).isNumber() && callFrame->argument(0).asNumber() > static_cast<double>(MAX_ARRAY_BUFFER_SIZE))
        return expand(globalObject, "Invalid typed array length: $0"_s, { });
    if (message == "Out of memory"_s)
        return constructsArrayBuffer || constructsTypedArray ? "Array buffer allocation failed"_s : "Invalid string length"_s;
    if (message == "length cannot be negative"_s || message == "length larger than (2 ** 53) - 1"_s || message == "length too large"_s) {
        if (constructsArrayBuffer)
            return "Invalid array buffer length"_s;
        if (constructsTypedArray)
            return expand(globalObject, callFrame->argument(0).isObject() ? "Invalid typed array length: $2"_s : "Invalid typed array length: $0"_s, { });
    }
    if (message == "Length out of range of buffer"_s && constructsTypedArray)
        return expand(globalObject, callFrame->argument(2).isUndefined() ? "Start offset $1 is outside the bounds of the buffer"_s : "Invalid typed array length: $2"_s, { });
    if (message.startsWith("undefined is not an object"_s) || message.startsWith("null is not an object"_s))
        return "Cannot convert undefined or null to object"_s;
    Captures captures;
    if (message.endsWith(')') && matches("Cannot access invalid private field (evaluating '%')"_s, message, captures)) {
        bool isWrite = false;
        StringView member = lastPrivateName(captures[0], isWrite);
        if (!member.isEmpty())
            return tryMakeString(isWrite ? "Cannot write private member "_s : "Cannot read private member "_s, member, isWrite ? " to"_s : " from"_s, " an object whose class did not declare it"_s);
    }
    return { };
}

static void setMessage(VM& vm, JSObject* error, const String& message)
{
    error->putDirect(vm, Identifiers::messageAtom(), jsString(vm, message.impl()), static_cast<unsigned>(PropertyAttribute::DontEnum));
}

static String describeKey(PropertyName propertyName)
{
    auto* uid = propertyName.uid();
    if (!uid->isSymbol() || static_cast<SymbolImpl*>(uid)->isPrivate())
        return uid;
    return tryMakeString("Symbol("_s, StringView(uid), ')');
}

static JSValue dataProperty(JSGlobalObject* globalObject, JSObject* object, PropertyName propertyName)
{
    PropertySlot slot(object, PropertySlot::InternalMethodType::VMInquiry, &globalObject->vm());
    if (!object->getPropertySlot(globalObject, propertyName, slot) || !(slot.isValue() || (slot.isCustom() && !(slot.attributes() & PropertyAttribute::CustomAccessor))))
        return { };
    slot.disallowVMEntry.reset();
    return slot.getValue(globalObject, propertyName);
}

} // namespace V8ErrorMessagesInternal

String describeAsV8(JSGlobalObject* globalObject, JSValue value)
{
    using namespace V8ErrorMessagesInternal;
    VM& vm = globalObject->vm();
    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    auto describe = [&]() -> String {
        if (value.isSymbol())
            return asSymbol(value)->tryGetDescriptiveString().value_or("Symbol()"_s);
        if (!value.isObject())
            return value.toWTFString(globalObject);
        JSObject* object = asObject(value);
        if (object->inherits<JSScope>())
            return "undefined"_s;
        if (auto* function = dynamicDowncast<JSFunction>(object)) {
            JSString* source = function->toString(globalObject);
            return source ? String(source->value(globalObject)->get()) : String();
        }
        if (auto* function = dynamicDowncast<InternalFunction>(object))
            return tryMakeString("function "_s, function->name(), "() { [native code] }"_s);
        if (auto* error = dynamicDowncast<ErrorInstance>(object))
            return error->sanitizedToString(globalObject);
        if (object->type() == ProxyObjectType)
            return "#<Object>"_s;
        JSValue toString = dataProperty(globalObject, object, Identifiers::toStringAtom());
        if (scope.exception())
            return { };
        if (JSGlobalObject* realm = object->realmMayBeNull(); realm && toString == realm->objectProtoToStringFunction()) {
            JSValue constructor = dataProperty(globalObject, object, Identifiers::constructorAtom());
            if (scope.exception())
                return { };
            if (constructor && constructor.isCallable()) {
                String name = getCalculatedDisplayName(vm, asObject(constructor));
                if (JSValue property = name.isEmpty() ? asObject(constructor)->getDirect(vm, Identifiers::nameAtom()) : JSValue(); property && property.isString())
                    name = asString(property)->value(globalObject)->get();
                if (!name.isEmpty())
                    return tryMakeString("#<"_s, name, '>');
            }
        }
        JSValue tag = dataProperty(globalObject, object, Identifiers::toStringTagSymbol());
        if (scope.exception())
            return { };
        if (tag && tag.isString())
            return tryMakeString("[object "_s, asString(tag)->value(globalObject).data, ']');
        switch (object->type()) {
        case ArrayType:
        case DerivedArrayType:
            return "[object Array]"_s;
        case JSDateType:
            return "[object Date]"_s;
        case RegExpObjectType:
            return "[object RegExp]"_s;
        case StringObjectType:
        case DerivedStringObjectType:
            return "[object String]"_s;
        case NumberObjectType:
            return "[object Number]"_s;
        case BooleanObjectType:
            return "[object Boolean]"_s;
        default:
            return "[object Object]"_s;
        }
    };
    String result = describe();
    if (scope.exception()) [[unlikely]] {
        (void)scope.tryClearException();
        return emptyString();
    }
    return result.isNull() ? emptyString() : result;
}

JSObject* createErrorWithV8Message(JSGlobalObject* globalObject, ErrorType type, const String& message)
{
    return ErrorInstance::create(globalObject->vm(), globalObject->errorStructure(type), (message.isNull() ? "<error>"_s : message).impl(), JSValue(), nullptr, TypeNothing, type, true);
}

JSObject* rewordAsV8(JSGlobalObject* globalObject, JSObject* error, std::optional<StringView> valueDescription)
{
    using namespace V8ErrorMessagesInternal;
    VM& vm = globalObject->vm();
    JSValue value = error->getDirect(vm, Identifiers::messageAtom());
    if (!value || !value.isString() || vm.exceptionForInspection())
        return error;
    String message = asString(value)->tryGetValue()->get();
    String reworded = specialCaseMessage(globalObject, message);
    ErrorType type = uncheckedDowncast<ErrorInstance>(error)->errorType();
    unsigned valueDescriptionLength = valueDescription && message.startsWith(*valueDescription) ? valueDescription->length() : 0;
    if (reworded.isNull() && valueDescription)
        reworded = applyRules<valueRules>(globalObject, message, valueDescriptionLength);
    if (reworded.isNull() && !valueDescriptionLength)
        reworded = applyRules<runtimeRules>(globalObject, message, 0, true);
    if (reworded.isNull() && type == ErrorType::Error)
        reworded = applyRules<trapRules>(globalObject, message);
    if (reworded.isNull() && type == ErrorType::SyntaxError && !message.contains("JSON"_s))
        reworded = applyRules<syntaxRules>(globalObject, message, 0, !message.startsWith("Unexpected "_s));
    if (!reworded.isNull())
        setMessage(vm, error, reworded);
    return error;
}

String v8SyntaxErrorMessage(const String& message, StringView source, unsigned tokenStart, unsigned tokenEnd)
{
    using namespace V8ErrorMessagesInternal;
    if (tokenStart > tokenEnd || tokenEnd > source.length())
        return message;
    StringView token = source.substring(tokenStart, tokenEnd - tokenStart);
    if (message == "Unexpected EOF"_s)
        return token.startsWith('"') || token.startsWith('\'') ? "Invalid or unexpected token"_s : "Unexpected end of input"_s;
    if (message == "Parser error"_s || message == "Class statements must have a name."_s) {
        String result = tryMakeString("Unexpected token '"_s, token, '\'');
        return result.isNull() ? message : result;
    }
    if (message.startsWith("Unexpected "_s) && !message.startsWith("Unexpected end"_s) && !message.startsWith("Unexpected token"_s)) {
        StringView before = source.left(tokenStart).trim(isASCIIWhitespace<char16_t>);
        if (before.endsWith("await"_s) && (before.length() == 5 || (!isIdentifierPart(before[before.length() - 6]) && before[before.length() - 6] != '.')))
            return message.contains("to end an argument list"_s) ? "missing ) after argument list"_s : "await is only valid in async functions and the top level bodies of modules"_s;
    }
    return message;
}

String v8RegExpErrorMessage(ASCIILiteral message, StringView pattern, StringView flags)
{
    using namespace V8ErrorMessagesInternal;
    constexpr auto prefix = "Invalid regular expression: "_s;
    StringView reason = StringView(message).substring(prefix.length());
    if (reason == "invalid flags"_s)
        return message;
    String reworded = applyRules<regExpRules>(nullptr, reason);
    String result = tryMakeString(prefix, '/', pattern, '/', flags, ": "_s, reworded.isNull() ? reason : StringView(reworded));
    return result.isNull() ? String(message) : result;
}

namespace V8ErrorMessagesInternal {

// Finds the first error as JsonParser does.
class JSONErrorFinder {
public:
    explicit JSONErrorFinder(StringView source)
        : m_source(source)
    {
    }

    String run()
    {
        Vector<Latin1Character, 16> containers;
        auto parseKey = [&](ASCIILiteral expectation) {
            skipWhitespace();
            if (peek() != '"')
                return fail(expectation);
            if (!parseString())
                return false;
            skipWhitespace();
            if (peek() != ':')
                return fail("Expected ':' after property name"_s);
            m_position++;
            return true;
        };
        for (;;) {
            skipWhitespace();
            char32_t character = peek();
            if (character == '{' || character == '[') {
                m_position++;
                skipWhitespace();
                if (peek() != (character == '{' ? '}' : ']')) {
                    if (!containers.tryAppend(static_cast<Latin1Character>(character)))
                        return { };
                    if (character == '{' && !parseKey("Expected property name or '}'"_s))
                        return m_message;
                    continue;
                }
                m_position++;
            } else if (!parsePrimitive())
                return m_message;
            for (;;) {
                skipWhitespace();
                if (containers.isEmpty()) {
                    if (peek() != end)
                        fail(isASCIIDigit(peek()) && m_lastValueWasZero ? "Unexpected number"_s : "Unexpected non-whitespace character after JSON"_s);
                    return m_message;
                }
                bool isInObject = containers.last() == '{';
                if (peek() == ',') {
                    m_position++;
                    if (isInObject && !parseKey("Expected double-quoted property name"_s))
                        return m_message;
                    break;
                }
                if (peek() != (isInObject ? '}' : ']')) {
                    fail(isInObject ? "Expected ',' or '}' after property value"_s : "Expected ',' or ']' after array element"_s);
                    return m_message;
                }
                m_position++;
                containers.removeLast();
            }
        }
    }

private:
    static constexpr char32_t end = 0x110000;
    char32_t peek() const { return m_position < m_source.length() ? m_source[m_position] : end; }

    void skipWhitespace()
    {
        while (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r') {
            m_position++;
            m_lastValueWasZero = false;
        }
    }

    bool fail(ASCIILiteral expectation)
    {
        unsigned line = 1;
        unsigned lineStart = 0;
        for (unsigned i = 0; i < m_position; i++) {
            if (m_source[i] == '\n' || (m_source[i] == '\r' && (i + 1 == m_position || m_source[i + 1] != '\n'))) {
                line++;
                lineStart = i + 1;
            }
        }
        m_message = makeString(expectation, StringView(expectation).endsWith("JSON"_s) ? ""_s : " in JSON"_s, " at position "_s, m_position, " (line "_s, line, " column "_s, m_position - lineStart + 1, ')');
        return false;
    }

    bool failAtToken()
    {
        constexpr unsigned context = 10;
        unsigned length = m_source.length();
        if (peek() == end)
            m_message = "Unexpected end of JSON input"_s;
        else if (isASCIIDigit(peek()) || peek() == '-')
            fail("Unexpected number"_s);
        else if (peek() == '"')
            fail("Unexpected string"_s);
        else if (m_source == "NaN"_s || m_source == "Infinity"_s || m_source == "undefined"_s || m_source == "[object Object]"_s)
            m_message = makeString('"', m_source, "\" is not valid JSON"_s);
        else {
            bool isShort = length < 2 * context + 1;
            bool isStartTruncated = !isShort && m_position >= context;
            bool isEndTruncated = !isShort && m_position < length - context;
            unsigned start = isStartTruncated ? m_position - context : 0;
            unsigned stop = isEndTruncated ? m_position + context : length;
            m_message = makeString("Unexpected token '"_s, m_source[m_position], "', "_s, isStartTruncated ? "..."_s : ""_s, '"', m_source.substring(start, stop - start), '"', isEndTruncated ? "..."_s : ""_s, " is not valid JSON"_s);
        }
        return false;
    }

    bool parsePrimitive()
    {
        m_lastValueWasZero = false;
        if (peek() == '"')
            return parseString();
        if (peek() == '-' || isASCIIDigit(peek()))
            return parseNumber();
        for (auto literal : { "true"_s, "false"_s, "null"_s }) {
            if (peek() != static_cast<char32_t>(literal.characters()[0]))
                continue;
            for (auto character : literal.span8()) {
                if (peek() != character)
                    return failAtToken();
                m_position++;
            }
            return true;
        }
        return failAtToken();
    }

    bool parseNumber()
    {
        auto skipDigits = [&] {
            while (isASCIIDigit(peek()))
                m_position++;
        };
        if (peek() == '-') {
            m_position++;
            if (!isASCIIDigit(peek()))
                return fail("No number after minus sign"_s);
        }
        if (peek() == '0') {
            m_position++;
            if (isASCIIDigit(peek()))
                return fail("Unexpected number"_s);
        } else
            skipDigits();
        if (peek() == '.') {
            m_position++;
            if (!isASCIIDigit(peek()))
                return fail("Unterminated fractional number"_s);
            skipDigits();
        }
        if (peek() == 'e' || peek() == 'E') {
            m_position++;
            if (peek() == '-' || peek() == '+')
                m_position++;
            if (!isASCIIDigit(peek()))
                return fail("Exponent part is missing a number"_s);
            skipDigits();
        }
        return true;
    }

    bool parseString()
    {
        for (m_position++;; m_position++) {
            char32_t character = peek();
            if (character == end)
                return fail("Unterminated string"_s);
            if (character == '"') {
                m_position++;
                return true;
            }
            if (character < 0x20)
                return fail("Bad control character in string literal"_s);
            if (character != '\\')
                continue;
            m_position++;
            if (peek() == end)
                return failAtToken();
            if (peek() == 'u') {
                for (unsigned i = 0; i < 4; i++) {
                    m_position++;
                    if (!isASCIIHexDigit(peek()))
                        return fail("Bad Unicode escape"_s);
                }
            } else if (!StringView("\"\\/bfnrt"_s).contains(static_cast<char16_t>(peek())))
                return fail("Bad escaped character"_s);
        }
    }

    StringView m_source;
    String m_message;
    unsigned m_position { 0 };
    bool m_lastValueWasZero { false };
};

} // namespace V8ErrorMessagesInternal

String v8JSONSyntaxErrorMessage(StringView source)
{
    return V8ErrorMessagesInternal::JSONErrorFinder(source).run();
}

JSObject* createRejectedPropertyError(JSGlobalObject* globalObject, ASCIILiteral message, RejectedPropertyOperation operation, JSValue receiver, PropertyName propertyName)
{
    if (!usesV8ErrorMessages()) [[likely]]
        return createTypeError(globalObject, message);

    VM& vm = globalObject->vm();
    String key = V8ErrorMessagesInternal::describeKey(propertyName);
    if (operation == RejectedPropertyOperation::Define)
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, message == NonExtensibleObjectPropertyDefineError ? tryMakeString("Cannot define property "_s, key, ", object is not extensible"_s) : tryMakeString("Cannot redefine property: "_s, key));
    if (operation == RejectedPropertyOperation::Delete && receiver.isObject() && asObject(receiver)->type() == ProxyObjectType)
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("'deleteProperty' on proxy: trap returned falsish for property '"_s, key, '\''));
    if (receiver.isObject() && asObject(receiver)->isGlobalObject())
        receiver = uncheckedDowncast<JSGlobalObject>(receiver)->globalThis();
    String description = describeAsV8(globalObject, receiver);
    if (operation == RejectedPropertyOperation::Delete)
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("Cannot delete property '"_s, key, "' of "_s, description));

    auto scope = DECLARE_TOP_EXCEPTION_SCOPE(vm);
    PropertySlot slot(receiver, PropertySlot::InternalMethodType::VMInquiry, &vm);
    bool hasProperty = receiver.getPropertySlot(globalObject, propertyName, slot);
    if (scope.exception()) [[unlikely]]
        (void)scope.tryClearException();
    bool isAccessor = hasProperty && (slot.attributes() & (PropertyAttribute::Accessor | PropertyAttribute::CustomAccessor));
    bool isReadOnly = hasProperty && (slot.attributes() & PropertyAttribute::ReadOnly);
    bool isOpaque = slot.isTaintedByOpaqueObject();
    slot.disallowVMEntry.reset();
    String type = jsTypeStringForValue(globalObject, receiver)->tryGetValue()->get();
    if (isAccessor)
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("Cannot set property "_s, key, " of "_s, description, " which has only a getter"_s));
    if (!isReadOnly && !receiver.isObject())
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("Cannot create property '"_s, key, "' on "_s, type, " '"_s, description, '\''));
    if (!isReadOnly && !isOpaque && !asObject(receiver)->isStructureExtensible())
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("Cannot add property "_s, key, ", object is not extensible"_s));
    return createErrorWithV8Message(globalObject, ErrorType::TypeError, tryMakeString("Cannot assign to read only property '"_s, key, "' of "_s, type, " '"_s, description, '\''));
}

JSObject* createRejectedPropertyError(JSGlobalObject* globalObject, ASCIILiteral message, RejectedPropertyOperation operation, JSValue receiver, JSValue key)
{
    if (!usesV8ErrorMessages()) [[likely]]
        return createTypeError(globalObject, message);
    VM& vm = globalObject->vm();
    Identifier name = key.isSymbol() ? Identifier::fromUid(asSymbol(key)->privateName()) : Identifier::fromString(vm, describeAsV8(globalObject, key));
    return createRejectedPropertyError(globalObject, message, operation, receiver, name);
}

bool rejectProperty(JSGlobalObject* globalObject, ThrowScope& scope, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation operation, JSValue receiver, PropertyName propertyName)
{
    if (shouldThrow)
        throwException(globalObject, scope, createRejectedPropertyError(globalObject, message, operation, receiver, propertyName));
    return false;
}

bool rejectProperty(JSGlobalObject* globalObject, ThrowScope& scope, bool shouldThrow, ASCIILiteral message, RejectedPropertyOperation operation, JSValue receiver, uint64_t index)
{
    if (shouldThrow)
        throwException(globalObject, scope, createRejectedPropertyError(globalObject, message, operation, receiver, jsNumber(index)));
    return false;
}

JSObject* createV8NotIterableError(JSGlobalObject* globalObject, JSValue value)
{
    auto appender = [](StringImpl* message, StringView source, RuntimeType, ErrorInstance::SourceTextWhereErrorOccurred occurrence) -> RefPtr<StringImpl> {
        size_t start = source.find(" of "_s);
        if (occurrence != ErrorInstance::SourceTextWhereErrorOccurred::FoundExactSource || start == notFound)
            return message;
        StringBuilder builder(OverflowPolicy::RecordOverflow);
        V8ErrorMessagesInternal::appendExpression(builder, source.substring(start + 4));
        builder.append(" is not iterable"_s);
        return builder.hasOverflowed() ? message : builder.toString().impl();
    };
    String type = jsTypeStringForValue(globalObject, value)->tryGetValue()->get();
    bool showsValue = !value.isObject() && !value.isUndefined();
    String message = tryMakeString(type, showsValue ? " "_s : ""_s, showsValue ? describeAsV8(globalObject, value) : String(), " is not iterable (cannot read property Symbol(Symbol.iterator))"_s);
    if (message.isNull() || V8ErrorMessagesInternal::runningBuiltinFrame(globalObject->vm()))
        return createErrorWithV8Message(globalObject, ErrorType::TypeError, message);
    return ErrorInstance::create(globalObject->vm(), globalObject->errorStructure(ErrorType::TypeError), message.impl(), JSValue(), appender, TypeNothing, ErrorType::TypeError, true);
}

static JSObject* createNullishAccessError(JSGlobalObject* globalObject, JSValue base, NullishAccess access, const String& key)
{
    auto name = base.isNull() ? "null"_s : "undefined"_s;
    bool isRead = access == NullishAccess::Read;
    String message = key.isNull() ? String() : tryMakeString(isRead ? "Cannot read properties of "_s : "Cannot set properties of "_s, name, isRead ? " (reading '"_s : " (setting '"_s, key, "')"_s);
    return createErrorWithV8Message(globalObject, ErrorType::TypeError, message.isNull() ? makeString(isRead ? "Cannot read properties of "_s : "Cannot set properties of "_s, name) : message);
}

JSObject* createNullishAccessError(JSGlobalObject* globalObject, JSValue base, NullishAccess access, JSValue key)
{
    if (!usesV8ErrorMessages()) [[likely]]
        return createNotAnObjectError(globalObject, base);
    return createNullishAccessError(globalObject, base, access, key.isObject() ? String() : describeAsV8(globalObject, key));
}

JSObject* createNullishAccessError(JSGlobalObject* globalObject, JSValue base, NullishAccess access, PropertyName propertyName)
{
    if (!usesV8ErrorMessages()) [[likely]]
        return createNotAnObjectError(globalObject, base);
    if (propertyName == Identifiers::iteratorSymbol())
        return createV8NotIterableError(globalObject, base);
    return createNullishAccessError(globalObject, base, access, V8ErrorMessagesInternal::describeKey(propertyName));
}

} // namespace JSC
