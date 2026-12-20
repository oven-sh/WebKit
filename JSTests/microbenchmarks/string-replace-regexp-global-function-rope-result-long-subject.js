(function() {
    // A subject of more than 4096 characters takes the string replace cache.
    var subject = "";
    for (var i = 0; i < 500; ++i)
        subject += "word" + i + " and more; ";
    subject.charCodeAt(0);
    var replacer = function(c) { return "%" + c.charCodeAt(0).toString(16).toUpperCase(); };
    var result;
    for (var i = 0; i < 400; ++i)
        result = subject.replace(/[;d]/g, replacer);
    if (result.length != subject.length + 2 * 1500)
        throw "Error: bad result: " + result.length;
})();
