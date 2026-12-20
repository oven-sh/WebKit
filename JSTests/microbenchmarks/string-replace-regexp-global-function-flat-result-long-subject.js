(function() {
    // A subject of more than 4096 characters takes the string replace cache.
    var subject = "";
    for (var i = 0; i < 500; ++i)
        subject += "<b>" + i + "</b> & \"more\"; ";
    subject.charCodeAt(0);
    var entities = { "<": "&lt;", ">": "&gt;", "&": "&amp;", "\"": "&quot;" };
    var replacer = function(c) { return entities[c]; };
    var result;
    for (var i = 0; i < 300; ++i)
        result = subject.replace(/[<>&"]/g, replacer);
    if (result.length != subject.length + 500 * (4 * 3 + 4 + 2 * 5))
        throw "Error: bad result: " + result.length;
})();
