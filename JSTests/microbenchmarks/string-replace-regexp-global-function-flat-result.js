(function() {
    var subjects = ["<b>bold</b>", "a < b && b > c", "\"quoted\" & <tagged>"];
    var entities = { "<": "&lt;", ">": "&gt;", "&": "&amp;", "\"": "&quot;" };
    var replacer = function(c) { return entities[c]; };
    var result;
    for (var i = 0; i < 600000; ++i)
        result = subjects[i % 3].replace(/[<>&"]/g, replacer);
    if (result != "&quot;quoted&quot; &amp; &lt;tagged&gt;")
        throw "Error: bad result: " + result;
})();
