(function() {
    var subjects = ["a1b22c333", "width: 10px; height: 20px", "1-2-3-4-5-6-7-8-9-10-11-12-13-14-15-16-17-18-19-20"];
    var replacer = function(digits, offset) { return digits * 2 + offset / 4; };
    var result;
    for (var i = 0; i < 300001; ++i)
        result = subjects[i % 3].replace(/\d+/g, replacer);
    if (result != "a2.25b44.75c667.5")
        throw "Error: bad result: " + result;
})();
