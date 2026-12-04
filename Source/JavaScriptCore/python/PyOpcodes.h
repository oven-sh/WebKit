#pragma once

#include <cstdint>

// The instruction set of `co_code`, as Lib/opcode.py and Lib/dis.py know it. It is never interpreted: see PyTranslator.cpp.

namespace JSC::Py {

// (name, number, flags, cache entries, popped, pushed)
#define FOR_EACH_PY_OPCODE(macro) \
    macro(CACHE, 0, 0, 0, 0, 0) \
    macro(BINARY_SLICE, 1, 0, 0, 3, 1) \
    macro(BUILD_TEMPLATE, 2, 0, 0, 2, 1) \
    macro(CALL_FUNCTION_EX, 4, HasEvalBreak, 1, 4, 1) \
    macro(CHECK_EG_MATCH, 5, 0, 0, 2, 2) \
    macro(CHECK_EXC_MATCH, 6, 0, 0, 2, 2) \
    macro(CLEANUP_THROW, 7, 0, 0, 4, 3) \
    macro(DELETE_SUBSCR, 8, 0, 0, 2, 0) \
    macro(END_FOR, 9, 0, 0, 1, 0) \
    macro(END_SEND, 10, 0, 0, 3, 1) \
    macro(EXIT_INIT_CHECK, 11, 0, 0, 1, 0) \
    macro(FORMAT_SIMPLE, 12, 0, 0, 1, 1) \
    macro(FORMAT_WITH_SPEC, 13, 0, 0, 2, 1) \
    macro(GET_AITER, 14, 0, 0, 1, 1) \
    macro(GET_ANEXT, 15, 0, 0, 1, 2) \
    macro(GET_LEN, 16, 0, 0, 1, 2) \
    macro(RESERVED, 17, 0, 0, 0, 0) \
    macro(INTERPRETER_EXIT, 18, 0, 0, 1, 0) \
    macro(LOAD_BUILD_CLASS, 19, 0, 0, 0, 1) \
    macro(LOAD_LOCALS, 20, 0, 0, 0, 1) \
    macro(MAKE_FUNCTION, 21, 0, 0, 1, 1) \
    macro(MATCH_KEYS, 22, 0, 0, 2, 3) \
    macro(MATCH_MAPPING, 23, 0, 0, 1, 2) \
    macro(MATCH_SEQUENCE, 24, 0, 0, 1, 2) \
    macro(NOP, 25, 0, 0, 0, 0) \
    macro(NOT_TAKEN, 26, 0, 0, 0, 0) \
    macro(POP_EXCEPT, 27, 0, 0, 1, 0) \
    macro(POP_ITER, 28, 0, 0, 2, 0) \
    macro(POP_TOP, 29, 0, 0, 1, 0) \
    macro(PUSH_EXC_INFO, 30, 0, 0, 1, 2) \
    macro(PUSH_NULL, 31, 0, 0, 0, 1) \
    macro(RETURN_GENERATOR, 32, 0, 0, 0, 1) \
    macro(RETURN_VALUE, 33, 0, 0, 1, 1) \
    macro(SETUP_ANNOTATIONS, 34, 0, 0, 0, 0) \
    macro(STORE_SLICE, 35, 0, 0, 4, 0) \
    macro(STORE_SUBSCR, 36, 0, 1, 3, 0) \
    macro(TO_BOOL, 37, 0, 3, 1, 1) \
    macro(UNARY_INVERT, 38, 0, 0, 1, 1) \
    macro(UNARY_NEGATIVE, 39, 0, 0, 1, 1) \
    macro(UNARY_NOT, 40, 0, 0, 1, 1) \
    macro(WITH_EXCEPT_START, 41, 0, 0, 5, 6) \
    macro(BINARY_OP, 42, HasArg, 5, 2, 1) \
    macro(BUILD_INTERPOLATION, 43, HasArg, 0, 2 + (oparg & 1), 1) \
    macro(BUILD_LIST, 44, HasArg, 0, oparg, 1) \
    macro(BUILD_MAP, 45, HasArg, 0, oparg * 2, 1) \
    macro(BUILD_SET, 46, HasArg, 0, oparg, 1) \
    macro(BUILD_SLICE, 47, HasArg, 0, oparg, 1) \
    macro(BUILD_STRING, 48, HasArg, 0, oparg, 1) \
    macro(BUILD_TUPLE, 49, HasArg, 0, oparg, 1) \
    macro(CALL, 50, HasArg | HasEvalBreak, 3, 2 + oparg, 1) \
    macro(CALL_INTRINSIC_1, 51, HasArg, 0, 1, 1) \
    macro(CALL_INTRINSIC_2, 52, HasArg, 0, 2, 1) \
    macro(CALL_KW, 53, HasArg, 3, 3 + oparg, 1) \
    macro(COMPARE_OP, 54, HasArg, 1, 2, 1) \
    macro(CONTAINS_OP, 55, HasArg, 1, 2, 1) \
    macro(CONVERT_VALUE, 56, HasArg, 0, 1, 1) \
    macro(COPY, 57, HasArg, 0, oparg, oparg + 1) \
    macro(COPY_FREE_VARS, 58, HasArg, 0, 0, 0) \
    macro(DELETE_ATTR, 59, HasArg | HasName, 0, 1, 0) \
    macro(DELETE_DEREF, 60, HasArg | HasFree, 0, 0, 0) \
    macro(DELETE_FAST, 61, HasArg | HasLocal, 0, 0, 0) \
    macro(DELETE_GLOBAL, 62, HasArg | HasName, 0, 0, 0) \
    macro(DELETE_NAME, 63, HasArg | HasName, 0, 0, 0) \
    macro(DICT_MERGE, 64, HasArg, 0, oparg + 4, oparg + 3) \
    macro(DICT_UPDATE, 65, HasArg, 0, oparg + 1, oparg) \
    macro(END_ASYNC_FOR, 66, HasArg | HasJump, 0, 2, 0) \
    macro(EXTENDED_ARG, 67, HasArg, 0, 0, 0) \
    macro(FOR_ITER, 68, HasArg | HasJump, 1, 2, 3) \
    macro(GET_AWAITABLE, 69, HasArg, 0, 1, 1) \
    macro(GET_ITER, 70, HasArg, 1, 1, 2) \
    macro(IMPORT_FROM, 71, HasArg | HasName, 0, 1, 2) \
    macro(IMPORT_NAME, 72, HasArg | HasName, 0, 2, 1) \
    macro(IS_OP, 73, HasArg, 0, 2, 1) \
    macro(JUMP_BACKWARD, 74, HasArg | HasJump | HasEvalBreak, 1, 0, 0) \
    macro(JUMP_BACKWARD_NO_INTERRUPT, 75, HasArg | HasJump, 0, 0, 0) \
    macro(JUMP_FORWARD, 76, HasArg | HasJump, 0, 0, 0) \
    macro(LIST_APPEND, 77, HasArg, 0, oparg + 1, oparg) \
    macro(LIST_EXTEND, 78, HasArg, 0, oparg + 1, oparg) \
    macro(LOAD_ATTR, 79, HasArg | HasName, 9, 1, 1 + (oparg & 1)) \
    macro(LOAD_COMMON_CONSTANT, 80, HasArg, 0, 0, 1) \
    macro(LOAD_CONST, 81, HasArg | HasConst, 0, 0, 1) \
    macro(LOAD_DEREF, 82, HasArg | HasLocal, 0, 0, 1) \
    macro(LOAD_FAST, 83, HasArg | HasLocal, 0, 0, 1) \
    macro(LOAD_FAST_AND_CLEAR, 84, HasArg | HasLocal, 0, 0, 1) \
    macro(LOAD_FAST_BORROW, 85, HasArg | HasLocal, 0, 0, 1) \
    macro(LOAD_FAST_BORROW_LOAD_FAST_BORROW, 86, HasArg | HasLocal, 0, 0, 2) \
    macro(LOAD_FAST_CHECK, 87, HasArg | HasLocal, 0, 0, 1) \
    macro(LOAD_FAST_LOAD_FAST, 88, HasArg | HasLocal, 0, 0, 2) \
    macro(LOAD_FROM_DICT_OR_DEREF, 89, HasArg | HasFree, 0, 1, 1) \
    macro(LOAD_FROM_DICT_OR_GLOBALS, 90, HasArg | HasName, 0, 1, 1) \
    macro(LOAD_GLOBAL, 91, HasArg | HasName, 4, 0, 1 + (oparg & 1)) \
    macro(LOAD_NAME, 92, HasArg | HasName, 0, 0, 1) \
    macro(LOAD_SMALL_INT, 93, HasArg, 0, 0, 1) \
    macro(LOAD_SPECIAL, 94, HasArg, 0, 1, 2) \
    macro(LOAD_SUPER_ATTR, 95, HasArg | HasName, 1, 3, 1 + (oparg & 1)) \
    macro(MAKE_CELL, 96, HasArg | HasFree, 0, 0, 0) \
    macro(MAP_ADD, 97, HasArg, 0, oparg + 2, oparg) \
    macro(MATCH_CLASS, 98, HasArg, 0, 3, 1) \
    macro(POP_JUMP_IF_FALSE, 99, HasArg | HasJump, 1, 1, 0) \
    macro(POP_JUMP_IF_NONE, 100, HasArg | HasJump, 1, 1, 0) \
    macro(POP_JUMP_IF_NOT_NONE, 101, HasArg | HasJump, 1, 1, 0) \
    macro(POP_JUMP_IF_TRUE, 102, HasArg | HasJump, 1, 1, 0) \
    macro(RAISE_VARARGS, 103, HasArg, 0, oparg, 0) \
    macro(RERAISE, 104, HasArg, 0, 1 + oparg, oparg) \
    macro(SEND, 105, HasArg | HasJump, 1, 3, 3) \
    macro(SET_ADD, 106, HasArg, 0, oparg + 1, oparg) \
    macro(SET_FUNCTION_ATTRIBUTE, 107, HasArg, 0, 2, 1) \
    macro(SET_UPDATE, 108, HasArg, 0, oparg + 1, oparg) \
    macro(STORE_ATTR, 109, HasArg | HasName, 4, 2, 0) \
    macro(STORE_DEREF, 110, HasArg | HasFree, 0, 1, 0) \
    macro(STORE_FAST, 111, HasArg | HasLocal, 0, 1, 0) \
    macro(STORE_FAST_LOAD_FAST, 112, HasArg | HasLocal, 0, 1, 1) \
    macro(STORE_FAST_STORE_FAST, 113, HasArg | HasLocal, 0, 2, 0) \
    macro(STORE_GLOBAL, 114, HasArg | HasName, 0, 1, 0) \
    macro(STORE_NAME, 115, HasArg | HasName, 0, 1, 0) \
    macro(SWAP, 116, HasArg, 0, oparg, oparg) \
    macro(UNPACK_EX, 117, HasArg, 0, 1, 1 + (oparg & 0xFF) + (oparg >> 8)) \
    macro(UNPACK_SEQUENCE, 118, HasArg, 1, 1, oparg) \
    macro(YIELD_VALUE, 119, HasArg, 0, 1, 1) \
    macro(RESUME, 128, HasArg | HasEvalBreak, 1, 0, 0) \
    macro(ANNOTATIONS_PLACEHOLDER, 256, 0, 0, 0, 0) \
    macro(JUMP, 257, HasArg | HasJump | HasEvalBreak, 0, 0, 0) \
    macro(JUMP_IF_FALSE, 258, HasArg | HasJump, 0, 1, 1) \
    macro(JUMP_IF_TRUE, 259, HasArg | HasJump, 0, 1, 1) \
    macro(JUMP_NO_INTERRUPT, 260, HasArg | HasJump, 0, 0, 0) \
    macro(LOAD_CLOSURE, 261, HasArg | HasLocal, 0, 0, 1) \
    macro(POP_BLOCK, 262, 0, 0, 0, 0) \
    macro(SETUP_CLEANUP, 263, HasArg, 0, 0, 2) \
    macro(SETUP_FINALLY, 264, HasArg, 0, 0, 1) \
    macro(SETUP_WITH, 265, HasArg, 0, 0, 1) \
    macro(STORE_FAST_MAYBE_NULL, 266, HasArg | HasLocal, 0, 1, 0) \

// Never generated. `opcode` still asks about them. (number, flags, base)
#define FOR_EACH_PY_SPECIALIZED_OPCODE(macro) \
    macro(3, HasLocal, 42) macro(129, 0, 42) macro(130, 0, 42) macro(131, 0, 42) macro(132, 0, 42) \
    macro(133, 0, 42) macro(134, 0, 42) macro(135, 0, 42) macro(136, 0, 42) macro(137, 0, 42) \
    macro(138, 0, 42) macro(139, 0, 42) macro(140, 0, 42) macro(141, 0, 42) macro(142, 0, 42) \
    macro(143, 0, 42) macro(144, HasArg, 50) macro(145, HasArg, 50) macro(146, HasArg, 50) macro(147, HasArg | HasEvalBreak, 50) \
    macro(148, HasArg | HasEvalBreak, 50) macro(149, HasArg | HasEvalBreak, 50) macro(150, HasArg | HasEvalBreak, 50) macro(151, HasEvalBreak, 4) macro(152, HasArg, 4) \
    macro(153, 0, 50) macro(154, HasArg, 53) macro(155, HasArg | HasEvalBreak, 53) macro(156, HasArg, 53) macro(157, 0, 50) \
    macro(158, HasArg, 50) macro(159, HasArg | HasEvalBreak, 50) macro(160, HasArg | HasEvalBreak, 50) macro(161, HasArg | HasEvalBreak, 50) macro(162, HasArg | HasEvalBreak, 50) \
    macro(163, HasArg | HasEvalBreak, 50) macro(164, HasArg, 50) macro(165, HasArg, 50) macro(166, HasArg | HasEvalBreak, 50) macro(167, HasArg | HasEvalBreak, 50) \
    macro(168, HasArg, 50) macro(169, HasArg, 54) macro(170, HasArg, 54) macro(171, HasArg, 54) macro(172, HasArg, 55) \
    macro(173, HasArg, 55) macro(174, HasArg, 68) macro(175, HasArg | HasJump, 68) macro(176, HasArg | HasJump, 68) macro(177, HasArg | HasJump, 68) \
    macro(178, HasArg | HasJump, 68) macro(179, 0, 70) macro(180, 0, 70) macro(181, HasArg | HasJump | HasEvalBreak, 74) macro(182, HasArg | HasJump | HasEvalBreak, 74) \
    macro(183, HasArg, 79) macro(184, HasArg, 79) macro(185, HasArg | HasName, 79) macro(186, HasArg, 79) macro(187, HasArg, 79) \
    macro(188, HasArg, 79) macro(189, HasArg, 79) macro(190, HasArg, 79) macro(191, HasArg, 79) macro(192, HasArg, 79) \
    macro(193, HasArg, 79) macro(194, HasArg, 79) macro(195, HasArg | HasName, 79) macro(196, HasArg, 91) macro(197, HasArg, 91) \
    macro(198, HasArg | HasName, 95) macro(199, HasArg | HasName, 95) macro(200, 0, 128) macro(201, HasArg, 128) macro(202, HasArg | HasJump, 105) \
    macro(203, HasArg, 105) macro(204, HasArg | HasJump, 105) macro(205, 0, 109) macro(206, 0, 109) macro(207, HasArg | HasName, 109) \
    macro(208, 0, 36) macro(209, 0, 36) macro(210, 0, 37) macro(211, 0, 37) macro(212, 0, 37) \
    macro(213, 0, 37) macro(214, 0, 37) macro(215, 0, 37) macro(216, HasArg, 118) macro(217, HasArg, 118) \
    macro(218, HasArg, 118) macro(233, 0, 233) macro(234, 0, 234) macro(235, 0, 235) macro(236, HasArg | HasJump, 236) \
    macro(237, 0, 237) macro(238, HasArg, 238) macro(239, 0, 239) macro(240, HasArg, 240) macro(241, HasArg, 241) \
    macro(242, HasArg, 242) macro(243, HasArg, 243) macro(244, HasArg | HasEvalBreak, 244) macro(245, 0, 245) macro(246, HasArg, 246) \
    macro(247, HasArg | HasJump, 247) macro(248, HasArg | HasName, 248) macro(249, HasArg | HasEvalBreak, 249) macro(250, HasArg, 250) macro(251, HasEvalBreak, 251) \
    macro(252, HasArg | HasEvalBreak, 252) macro(253, 0, 253) macro(254, HasArg, 254) macro(255, HasArg, 255) \

enum OpcodeFlag : uint8_t { HasArg = 1, HasConst = 2, HasName = 4, HasJump = 8, HasFree = 16, HasLocal = 32, HasEvalBreak = 64, IsValid = 128 };

enum class Op : uint16_t {
#define DEFINE(name, number, flags, caches, popped, pushed) name = number,
    FOR_EACH_PY_OPCODE(DEFINE)
#undef DEFINE
};
constexpr unsigned opcodeLimit = 267;

struct OpcodeTables {
    uint8_t flags[opcodeLimit] { };
    uint8_t caches[opcodeLimit] { };
    uint8_t base[256] { };
    constexpr OpcodeTables()
    {
        std::ranges::iota(base, 0);
#define DEFINE(name, number, opcodeFlags, cacheCount, popped, pushed) flags[number] = IsValid | opcodeFlags; caches[number] = cacheCount;
        FOR_EACH_PY_OPCODE(DEFINE)
#undef DEFINE
#define DEFINE(number, opcodeFlags, baseNumber) base[number] = baseNumber;
        FOR_EACH_PY_SPECIALIZED_OPCODE(DEFINE)
#undef DEFINE
    }
};
inline constexpr OpcodeTables opcodeTables;

inline bool has(Op op, OpcodeFlag flag) { return opcodeTables.flags[static_cast<unsigned>(op)] & flag; }
inline int cacheEntries(Op op) { return opcodeTables.caches[static_cast<unsigned>(op)]; }
inline bool isBlockPush(Op op) { return op == Op::SETUP_FINALLY || op == Op::SETUP_WITH || op == Op::SETUP_CLEANUP; }
inline bool isScopeExit(Op op) { return op == Op::RETURN_VALUE || op == Op::RAISE_VARARGS || op == Op::RERAISE; }
constexpr bool isConditionalJump(Op op) { return op >= Op::POP_JUMP_IF_FALSE && op <= Op::POP_JUMP_IF_TRUE; }
constexpr bool isUnconditionalJump(Op op) { return op == Op::JUMP || op == Op::JUMP_NO_INTERRUPT || (op >= Op::JUMP_BACKWARD && op <= Op::JUMP_FORWARD); }

struct StackEffect {
    int popped;
    int pushed;
};
ALWAYS_INLINE StackEffect stackEffect(Op op, int oparg)
{
    switch (op) {
#define CASE(name, number, flags, caches, popped, pushed) case Op::name: return { popped, pushed };
    FOR_EACH_PY_OPCODE(CASE)
#undef CASE
    }
    return { -1, -1 };
}

enum BinaryOparg : uint8_t {
    NB_ADD, NB_AND, NB_FLOOR_DIVIDE, NB_LSHIFT, NB_MATRIX_MULTIPLY, NB_MULTIPLY, NB_REMAINDER, NB_OR, NB_POWER, NB_RSHIFT, NB_SUBTRACT, NB_TRUE_DIVIDE, NB_XOR,
    NB_INPLACE, // Added to the above.
    NB_SUBSCR = 26,
};
enum FunctionAttribute : uint8_t { MAKE_FUNCTION_DEFAULTS = 1, MAKE_FUNCTION_KWDEFAULTS = 2, MAKE_FUNCTION_ANNOTATIONS = 4, MAKE_FUNCTION_CLOSURE = 8, MAKE_FUNCTION_ANNOTATE = 16 };
enum CommonConstant : uint8_t {
    CONSTANT_ASSERTIONERROR, CONSTANT_NOTIMPLEMENTEDERROR, CONSTANT_BUILTIN_TUPLE, CONSTANT_BUILTIN_ALL, CONSTANT_BUILTIN_ANY, CONSTANT_BUILTIN_LIST, CONSTANT_BUILTIN_SET,
    CONSTANT_NONE, CONSTANT_EMPTY_STR, CONSTANT_TRUE, CONSTANT_FALSE, CONSTANT_MINUS_ONE, NUM_COMMON_CONSTANTS,
};
enum ResumeOparg : uint8_t { RESUME_AT_FUNC_START, RESUME_AFTER_YIELD, RESUME_AFTER_YIELD_FROM, RESUME_AFTER_AWAIT, RESUME_AT_GEN_EXPR_START, RESUME_OPARG_LOCATION_MASK = 7, RESUME_OPARG_DEPTH1_MASK = 8 };
enum UnaryIntrinsic : uint8_t {
    INTRINSIC_1_INVALID, INTRINSIC_PRINT, INTRINSIC_IMPORT_STAR, INTRINSIC_STOPITERATION_ERROR, INTRINSIC_ASYNC_GEN_WRAP, INTRINSIC_UNARY_POSITIVE, INTRINSIC_LIST_TO_TUPLE,
    INTRINSIC_TYPEVAR, INTRINSIC_PARAMSPEC, INTRINSIC_TYPEVARTUPLE, INTRINSIC_SUBSCRIPT_GENERIC, INTRINSIC_TYPEALIAS,
};
enum BinaryIntrinsic : uint8_t {
    INTRINSIC_2_INVALID, INTRINSIC_PREP_RERAISE_STAR, INTRINSIC_TYPEVAR_WITH_BOUND, INTRINSIC_TYPEVAR_WITH_CONSTRAINTS, INTRINSIC_SET_FUNCTION_TYPE_PARAMS, INTRINSIC_SET_TYPEPARAM_DEFAULT,
};
enum SpecialMethod : uint8_t { SPECIAL___ENTER__, SPECIAL___EXIT__, SPECIAL___AENTER__, SPECIAL___AEXIT__ };
enum Conversion : uint8_t { FVC_NONE, FVC_STR, FVC_REPR, FVC_ASCII };
enum LocalKind : uint8_t { CO_FAST_ARG_POS = 2, CO_FAST_ARG_KW = 4, CO_FAST_ARG_VAR = 8, CO_FAST_HIDDEN = 16, CO_FAST_LOCAL = 32, CO_FAST_CELL = 64, CO_FAST_FREE = 128 };
enum LocationInfoKind : uint8_t { LOCATION_SHORT0 = 0, LOCATION_ONE_LINE0 = 10, LOCATION_NO_COLUMNS = 13, LOCATION_LONG = 14, LOCATION_NONE = 15 };
constexpr int CO_MAXBLOCKS = 21;

} // namespace JSC::Py
