/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#pragma once

#if ENABLE(JIT)

#include "Opcode.h"
#include "ThreadsEnabled.h"

namespace JSC {

// What the Baseline JIT does with an opcode when threads share objects. An entry also answers for the operations that it calls.
enum class OpcodeWithThreads : uint8_t {
    Safe,
    HasForm,
    Generic,
    Refused, // The function stays in the interpreter.
};

#pragma GCC diagnostic push
#pragma GCC diagnostic error "-Wswitch"

constexpr OpcodeWithThreads opcodeWithThreads(OpcodeID opcode)
{
    switch (opcode) {
    // They use the frame, the metadata of the thread's own CodeBlock, or what never changes in a cell.
    case op_argument_count:
    case op_below:
    case op_beloweq:
    case op_check_tdz:
    case op_get_argument:
    case op_get_parent_scope:
    case op_get_scope:
    case op_identity_with_profile:
    case op_is_boolean:
    case op_is_empty:
    case op_is_number:
    case op_is_object:
    case op_is_undefined_or_null:
    case op_jbelow:
    case op_jbeloweq:
    case op_jeq_ptr:
    case op_jmp:
    case op_jneq_ptr:
    case op_jnundefined_or_null:
    case op_jundefined_or_null:
    case op_mov:
    case op_nop:
    case op_not:
    case op_switch_imm:
    case op_unsigned:
        return OpcodeWithThreads::Safe;

    // They load each word that can change once, as the handler of the interpreter does.
    case op_enumerator_has_own_property:
    case op_enumerator_in_by_val:
    case op_enumerator_next:
    case op_eq_null:
    case op_get_from_arguments:
    case op_get_internal_field:
    case op_get_property_enumerator:
    case op_get_prototype_of:
    case op_has_structure_with_flags:
    case op_is_cell_with_type:
    case op_iterator_close_check:
    case op_jeq_null:
    case op_jfalse:
    case op_jneq_null:
    case op_jtrue:
    case op_neq_null:
    case op_resolve_scope:
    case op_switch_char:
    case op_to_object:
    case op_to_primitive:
    case op_to_property_key:
    case op_to_property_key_or_number:
    case op_to_string:
    case op_to_this:
    case op_typeof_is_function:
    case op_typeof_is_object:
    case op_typeof_is_undefined:
        return OpcodeWithThreads::Safe;

    // One thread at a time runs a generator.
    case op_restore_generator_locals:
    case op_save_generator_locals:
        return OpcodeWithThreads::Safe;

    // They leave the heap to the C++ that the interpreter calls.
    case op_create_async_generator:
    case op_create_cloned_arguments:
    case op_create_direct_arguments:
    case op_create_generator:
    case op_create_lexical_environment:
    case op_create_promise:
    case op_create_rest:
    case op_create_scoped_arguments:
    case op_debug:
    case op_define_accessor_property:
    case op_define_data_property:
    case op_eq:
    case op_is_callable:
    case op_is_constructor:
    case op_jeq:
    case op_jneq:
    case op_neq:
    case op_new_array:
    case op_new_array_buffer:
    case op_new_array_with_size:
    case op_new_array_with_species:
    case op_new_array_with_spread:
    case op_new_async_func:
    case op_new_async_func_exp:
    case op_new_async_function_generator:
    case op_new_async_generator_func:
    case op_new_async_generator_func_exp:
    case op_new_func:
    case op_new_func_exp:
    case op_new_generator_func:
    case op_new_generator_func_exp:
    case op_new_promise:
    case op_new_reg_exp:
    case op_new_reg_exp_shared:
    case op_push_with_scope:
    case op_put_by_id_with_this:
    case op_put_by_val_with_this:
    case op_put_getter_by_id:
    case op_put_getter_by_val:
    case op_put_getter_setter_by_id:
    case op_put_setter_by_id:
    case op_put_setter_by_val:
    case op_resolve_scope_for_hoisting_func_decl_in_eval:
    case op_set_function_name:
    case op_spread:
    case op_strcat:
    case op_throw_static_error:
    case op_typeof:
    case op_unreachable:
        return OpcodeWithThreads::Safe;

    // They compare numbers or the character of a flat string.
    case op_greater:
    case op_greatereq:
    case op_jgreater:
    case op_jgreatereq:
    case op_jless:
    case op_jlesseq:
    case op_jngreater:
    case op_jngreatereq:
    case op_jnless:
    case op_jnlesseq:
    case op_less:
    case op_lesseq:
        return OpcodeWithThreads::Safe;

    // They write to a log of the VM, or to a counter that may lose a count.
    case op_log_shadow_chicken_prologue:
    case op_log_shadow_chicken_tail:
    case op_profile_control_flow:
    case op_super_sampler_begin:
    case op_super_sampler_end:
        return OpcodeWithThreads::Safe;

    // Their profiles are in the UnlinkedCodeBlock, which threads share.
    case op_add:
    case op_bitand:
    case op_bitnot:
    case op_bitor:
    case op_bitxor:
    case op_dec:
    case op_div:
    case op_inc:
    case op_lshift:
    case op_mod:
    case op_mul:
    case op_negate:
    case op_pow:
    case op_rshift:
    case op_sub:
    case op_to_number:
    case op_to_numeric:
    case op_urshift:
        return OpcodeWithThreads::HasForm;

    // Calls, returns and polls.
    case op_async_iterator_next:
    case op_call:
    case op_call_direct_eval:
    case op_call_ignore_result:
    case op_call_varargs:
    case op_call_varargs_with_spread:
    case op_catch:
    case op_check_traps:
    case op_construct:
    case op_construct_varargs:
    case op_enter:
    case op_loop_hint:
    case op_ret:
    case op_super_construct:
    case op_super_construct_varargs:
    case op_tail_call:
    case op_tail_call_varargs:
    case op_throw:
        return OpcodeWithThreads::HasForm;

    // They reach the heap through a PropertyInlineCache, whose access cases have a table of their own.
    case op_async_iterator_open:
    case op_check_private_brand:
    case op_del_by_id:
    case op_del_by_val:
    case op_get_by_id:
    case op_get_by_id_direct:
    case op_get_by_id_with_this:
    case op_get_by_val_with_this:
    case op_get_length:
    case op_get_private_name:
    case op_has_private_brand:
    case op_has_private_name:
    case op_in_by_id:
    case op_in_by_val:
    case op_instanceof:
    case op_iterator_open:
    case op_put_by_id:
    case op_put_by_val:
    case op_put_by_val_direct:
    case op_put_private_name:
    case op_set_private_brand:
        return OpcodeWithThreads::HasForm;

    // They validate a read.
    case op_enumerator_get_by_val:
    case op_get_from_scope:
        return OpcodeWithThreads::HasForm;

    // They lock the object to store a property, and fence a cell before it goes into a slot that needs no lock.
    case op_enumerator_put_by_val:
    case op_put_internal_field:
    case op_put_to_arguments:
    case op_put_to_scope:
        return OpcodeWithThreads::HasForm;

    // AssemblyHelpers::branchIfNotAtomStringImpl().
    case op_jnstricteq:
    case op_jstricteq:
    case op_nstricteq:
    case op_stricteq:
    case op_switch_string:
        return OpcodeWithThreads::HasForm;

    // They allocate from the thread's own heap, and fence the cell.
    case op_create_this:
    case op_new_object:
        return OpcodeWithThreads::HasForm;

    // They skip the access in line.
    case op_get_by_val:
    case op_iterator_next:
        return OpcodeWithThreads::Generic;

    // The type profiler belongs to one VM.
    case op_profile_type:
        return OpcodeWithThreads::Refused;

    // No instruction that is compiled has one of these.
    case op_wide16:
    case op_wide32:
    case op_yield:
#define JSC_HELPER_CASE(name, length) case name:
    FOR_EACH_LLINT_OPCODE_EXTENSION(JSC_HELPER_CASE)
#undef JSC_HELPER_CASE
        return OpcodeWithThreads::Refused;
    }
    return OpcodeWithThreads::Refused;
}

#pragma GCC diagnostic pop

inline bool isGenericBecauseOfThreads(OpcodeID opcode)
{
    return threadsEnabled() && opcodeWithThreads(opcode) == OpcodeWithThreads::Generic;
}

} // namespace JSC

#endif // ENABLE(JIT)
