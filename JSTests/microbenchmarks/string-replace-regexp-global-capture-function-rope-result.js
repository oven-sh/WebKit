(function() {
    var subjects = ["width: 10px; height: 20px", "a1b22c333d4444", "1-2-3-4-5-6-7-8-9-10-11-12"];
    var replacer = function(match, digits, offset) { return "<" + digits + "@" + offset + ">"; };
    var result;
    for (var i = 0; i < 300000; ++i)
        result = subjects[i % 3].replace(/(\d+)/g, replacer);
    if (result != "<1@0>-<2@2>-<3@4>-<4@6>-<5@8>-<6@10>-<7@12>-<8@14>-<9@16>-<10@18>-<11@21>-<12@24>")
        throw "Error: bad result: " + result;
})();
