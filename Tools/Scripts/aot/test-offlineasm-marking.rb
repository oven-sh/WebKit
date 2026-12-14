#!/usr/bin/env ruby
# What offlineasm marks with BRANCH_TARGET_IDENTIFICATION.

$: << File.expand_path("../../../Source/JavaScriptCore/offlineasm", __dir__)
require "arm64"
require "instructions"

def label(name, isGlobal: true, alignTo: nil)
    result = Label.forName(nil, name, true)
    alignTo ? result.setAligned(alignTo) : (result.setGlobal if isGlobal)
    result
end
def instruction(opcode, *operands) Instruction.new(nil, opcode, operands) end
def marked(*nodes) arm64MarkBranchTargets(nodes).map { | node | node.is_a?(Instruction) ? node.opcode : "label" }.join(" ") end

register = RegisterID.forName(nil, "t0")
tag = Immediate.new(nil, 1)
taken = label("_taken", isGlobal: false)
failures = {
    "label markTargetOfCallsAndJumps nop" => marked(label("_function"), instruction("nop")),
    "label markTargetOfJumps nop" => marked(label("_llint_op_add"), instruction("nop")),
    "label markTargetOfJumps ret" => marked(label("_slot", alignTo: 64), instruction("ret")),
    "label label markTargetOfJumps nop" => marked(label("_llint_op_sub"), label("_llint_op_sub_wide16"), instruction("nop")),
    "label label markTargetOfCallsAndJumps nop" => marked(label("_called"), label("_llint_op_mul"), instruction("nop")),
    "label nop" => marked(label("_private", isGlobal: false), instruction("nop")),
    "jmp label nop" => marked(instruction("jmp", LabelReference.new(nil, taken)), taken, instruction("nop")),
    "pcrtoaddr label markTargetOfCallsAndJumps nop" => marked(instruction("pcrtoaddr", LabelReference.new(nil, taken), register), taken, instruction("nop")),
    "jmp" => marked(instruction("jmp", register)),
    "move jumpToTargetOfCalls" => marked(instruction("jmp", register, tag)),
    "loadp jumpToTargetOfCalls" => marked(instruction("jmp", Address.new(nil, register, Immediate.new(nil, 8)), tag)),
}.reject { | expected, got | expected == got }
failures.each { | expected, got | puts "FAIL\n  expected #{expected}\n  got      #{got}" }
puts "offlineasm: #{failures.size} failed"
exit failures.empty?
