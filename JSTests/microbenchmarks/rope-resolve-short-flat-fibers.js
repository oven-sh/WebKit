function test(left, right)
{
    return (left + right).charCodeAt(4);
}
noInline(test);

for (var i = 0; i < 1e6; ++i) {
    if (test("100aa", "bb100") !== 97)
        throw new Error("bad character");
}
