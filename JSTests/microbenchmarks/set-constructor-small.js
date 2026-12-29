function test(array)
{
    return new Set(array);
}
noInline(test);

var array = ["name_0", "name_1", "name_2", "name_3", "name_4"];

for (var i = 0; i < 2e5; ++i) {
    if (test(array).size !== 5)
        throw new Error("bad size");
}
