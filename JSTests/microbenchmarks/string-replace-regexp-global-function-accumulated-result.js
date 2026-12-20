(function() {
    // A replacer that returns its last result plus the match.
    var result;
    for (var i = 0; i < 60000; ++i) {
        var path = "";
        result = "usr/local/lib/node/bin/tool".replace(/\w+/g, function(part) { return path += "/" + part; });
    }
    if (result != "/usr//usr/local//usr/local/lib//usr/local/lib/node//usr/local/lib/node/bin//usr/local/lib/node/bin/tool")
        throw "Error: bad result: " + result;
})();
