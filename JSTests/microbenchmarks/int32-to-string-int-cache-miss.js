function test(i)
{
    return ("n" + i).length;
}
noInline(test);

let acc = 0;
for (let i = 1000000; i < 6000000; ++i)
    acc += test(i);
if (acc !== 40000000)
    throw new Error("bad result: " + acc);
