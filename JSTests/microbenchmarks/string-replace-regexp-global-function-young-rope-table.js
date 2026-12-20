(function() {
    // A table of ropes that is made before each call. Each is returned for many matches.
    var names = ["alpha", "beta", "gamma", "delta", "epsilon", "zeta", "eta", "theta", "iota", "kappa", "lambda", "mu"];
    var subject = "";
    for (var i = 0; i < 120; ++i)
        subject += "{" + names[i % 12] + "} ";
    subject.charCodeAt(0);
    var result;
    for (var i = 0; i < 8000; ++i) {
        var table = {};
        for (var j = 0; j < 12; ++j)
            table[names[j]] = "<b id=\"" + names[j] + (i & 7) + "\">" + names[j] + "</b>";
        result = subject.replace(/\{(\w+)\}/g, function(match, name) { return table[name]; });
    }
    if (result.length != 2900)
        throw "Error: bad result: " + result.length;
})();
