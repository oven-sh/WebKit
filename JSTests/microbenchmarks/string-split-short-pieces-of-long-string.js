// The fields of one text of 64 KiB, of 3 to 8 code units each. Each is a copy (JSRopeString::shouldMakeSubstringRope), and
// most are the same as an earlier one.
function makeText() {
    const words = ["abc", "delta", "foxtrot", "hotel", "kilo", "juliett", "mike", "november"];
    let text = "";
    for (let i = 0; text.length < 65536; ++i)
        text += words[i % words.length] + (i % 29 ? "" : i % 97) + ",";
    Symbol(text);
    return text;
}

function run(text) {
    let total = 0;
    for (let i = 0; i < 40; ++i) {
        const fields = text.split(",");
        total += fields.length + fields[i].length;
    }
    return total;
}
noInline(run);

const text = makeText();
const expected = text.split(",");
let expectedTotal = 0;
for (let i = 0; i < 40; ++i)
    expectedTotal += expected.length + expected[i].length;
if (run(text) !== expectedTotal)
    throw new Error("bad total");
