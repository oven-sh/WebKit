/*
 * Copyright (C) 2026 Oven, Inc. All rights reserved.
 * SPDX-License-Identifier: BSD-2-Clause
 */

#include "config.h"

#if ENABLE(AOT)

#include "AOTMachineBuilder.h"
#include "AOTMachineGuardProver.h"
#include "AOTTestHarness.h"
#include <wtf/HashMap.h>
#include <wtf/text/StringHash.h>
#include <wtf/text/StringToIntegerConversion.h>

namespace JSC { namespace AOT {

namespace Machine {

// The top of Tools/Scripts/aot/check-guard-prover.py describes the text. The first line names the procedure.
static void proveGuardsOfProcedureText(PrintStream& out, std::span<const Vector<String>> lines)
{
    HeapTree tree;
    auto newHeap = [&](ASCIILiteral name, ptrdiff_t offset) { return AbstractHeap(tree.add(rootHeapIndex, name), offset); };
    HashMap<String, AbstractHeap> heaps;
    for (auto [name, offset] : { std::pair("type"_s, 5), { "shape"_s, 12 }, { "length"_s, 16 }, { "vector"_s, 24 }, { "other"_s, 32 } })
        heaps.add(name, newHeap(name, offset));
    const std::array fields {
        TrackedField { heaps.get("type"_s).index(), Load8Z, 5, TrackedField::neverWritten },
        TrackedField { heaps.get("shape"_s).index(), Load, 12, TrackedField::neverWritten, 4 },
        TrackedField { heaps.get("length"_s).index(), Load, 16, 0 },
        TrackedField { heaps.get("vector"_s).index(), Load, 24, 1 },
    };
    Arena arena;
    Procedure procedure(arena, tree, { });
    Builder builder(procedure);

    HashMap<String, Block*> blocks;
    HashMap<String, Operation*> values;
    auto typeNamed = [](const String& bits) -> Type { return bits == "32"_s ? Int32 : Int64; };
    Block* block = nullptr;
    for (const Vector<String>& words : lines) {
        if (words[0] == "Block"_s)
            blocks.add(words[1], block = block ? builder.newBlock() : procedure.addEntrypoint(0));
        else if (words.size() == 4 && words[2] == "Phi"_s)
            values.add(words[0], builder.phiIn(block, typeNamed(words[3])));
    }

    Vector<Guard> guards;
    Vector<String> names;
    for (const Vector<String>& words : lines.subspan(1)) {
        auto value = [&](size_t index) {
            if (std::optional<int64_t> number = parseIntegerAllowingTrailingJunk<int64_t>(words[index]))
                return builder.constantOfType(words[index].endsWith('L') ? Int64 : Int32, *number);
            RELEASE_ASSERT(values.contains(words[index]));
            return values.get(words[index]);
        };
        auto edge = [&](size_t index) { return Edge(blocks.get(words[index])); };
        auto patch = [&](Type type) {
            PatchOperation* made = builder.patch(type);
            made->effects = Effects::none();
            return made;
        };
        const String& name = words[words.size() > 2 && words[1] == "="_s ? 2 : 0];
        if (name == "Block"_s)
            builder.appendTo(blocks.get(words[1]));
        else if (name == "Jump"_s)
            builder.jump(edge(1));
        else if (name == "Branch"_s)
            builder.branch(value(1), edge(2), edge(3));
        else if (name == "Switch"_s)
            builder.switchOn(value(1), std::array { SwitchCase { value(2)->asInt(), edge(3) } }, edge(4));
        else if (name == "Return"_s)
            builder.retVoid();
        else if (name == "Upsilon"_s)
            builder.upsilon(value(1), value(2));
        else if (name == "Store"_s)
            builder.store(Store, value(3), value(2), heaps.get(words[1]).offset(), heaps.get(words[1]));
        else if (name == "Call"_s && words.size() == 1)
            patch(Void)->writesAreInferred = true;
        else if (name == "Call"_s)
            patch(Void)->effects.writes = procedure.heapSet(heaps.find(words[1])->value);
        else if (name == "Guard"_s) {
            PatchOperation* check = patch(Void);
            guards.append({ check->owner(), check->indexInBlock(), value(1), check });
            names.append(words[1]);
        } else if (name == "Any"_s)
            values.add(words[0], patch(typeNamed(words[3])));
        else if (name == "Load"_s)
            values.add(words[0], builder.loadForGuard(words[3] == "type"_s ? Load8Z : Load, words[3] == "vector"_s ? Int64 : Int32, value(4), heaps.get(words[3])));
        else if (name == "Select"_s)
            values.add(words[0], builder.select(value(3), value(4), value(5)));
        else if (name != "Phi"_s) {
            auto found = std::ranges::find_if(descriptionsOfOpcodes, [&](const OpcodeDescription& description) { return name == description.name; });
            RELEASE_ASSERT(found != descriptionsOfOpcodes.end());
            Opcode opcode = static_cast<Opcode>(found - descriptionsOfOpcodes.begin());
            values.add(words[0], words.size() == 4 ? builder.unary(opcode, value(3)) : builder.binary(opcode, value(3), value(4)));
        }
    }

    proveGuards(procedure, fields, guards.mutableSpan());
    for (size_t index = 0; index < guards.size(); ++index)
        out.println(lines[0][1], " ", names[index], guards[index].isProven ? " proven" : " kept");
}

} // namespace Machine

namespace Typed {

static void runProveGuardsCommand(TestCommandContext& context)
{
    const TestSection* section = context.findSection("code"_s);
    if (!section) {
        context.out.println("no code section");
        return;
    }
    Vector<Vector<Vector<String>>> procedures;
    for (const String& line : section->text.split('\n')) {
        Vector<String> words = line.split(' ');
        if (words.isEmpty())
            continue;
        if (words[0] == "Procedure"_s)
            procedures.append({ });
        procedures.last().append(WTF::move(words));
    }
    for (const auto& lines : procedures)
        Machine::proveGuardsOfProcedureText(context.out, lines.span());
}

std::span<const TestCommand> guardProverTestCommands()
{
    static constexpr TestCommand commands[] {
        { "prove-guards"_s, runProveGuardsCommand, ProgramOfCommand::None },
    };
    return commands;
}

} // namespace Typed

} } // namespace JSC::AOT

#endif // ENABLE(AOT)
