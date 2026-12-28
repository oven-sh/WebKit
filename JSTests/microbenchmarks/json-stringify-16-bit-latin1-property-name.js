// A name that the source spells is already an 8-bit atom, so these are made at run time.
const names = [0, 1, 2, 3].map(i => $vm.make16BitStringIfPossible(`column${i}`));
const rows = Array.from({ length: 200 }, (_, i) => Object.fromEntries(names.map(name => [name, `value${i}`])));

let length = 0;
for (let i = 0; i < 1000; i++)
    length = JSON.stringify(rows).length;
if (length !== 16761)
    throw new Error(`bad length: ${length}`);
