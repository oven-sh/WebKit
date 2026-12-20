(function() {
    // One call with a million matches: the results are not all held until the end.
    var subject = "ab!".repeat(1000000);
    subject.charCodeAt(0);
    var result;
    for (var i = 0; i < 3; ++i)
        result = subject.replace(/(!)/g, function(match, capture, offset) { return "%" + capture; });
    if (result.length != 4000000)
        throw "Error: bad result: " + result.length;
    for (var i = 0; i < 3; ++i)
        result = subject.replaceAll("!", function(match) { return "%" + match; });
    if (result.length != 4000000)
        throw "Error: bad result: " + result.length;
})();
