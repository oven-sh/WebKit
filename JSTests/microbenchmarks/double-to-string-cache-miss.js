function test(i)
{
    return ("n" + (i + 0.5)).length;
}
noInline(test);

let acc = 0;
for (let i = 1000000; i < 3000000; ++i)
    acc += test(i);
if (acc !== 20000000)
    throw new Error("bad result: " + acc);
