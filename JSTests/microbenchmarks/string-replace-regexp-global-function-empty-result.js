(function() {
    var subjects = ["!'()*", "my-file(1)-copy.jpg", "a-b-c-d-e-f-g-h-i-j"];
    var replacer = function() { return ""; };
    var result;
    for (var i = 0; i < 600001; ++i)
        result = subjects[i % 3].replace(/[!'()*-]/g, replacer);
    if (result != "")
        throw "Error: bad result: " + result;
})();
