(function() {
    var subjects = ["!'()*", "my-file(1)-copy.jpg", "a-b-c-d-e-f-g-h-i-j"];
    var replacer = function(prefix, c) { return prefix + c.charCodeAt(0).toString(16).toUpperCase(); }.bind(null, "%");
    var result;
    for (var i = 0; i < 300000; ++i)
        result = subjects[i % 3].replace(/[!'()*-]/g, replacer);
    if (result != "a%2Db%2Dc%2Dd%2De%2Df%2Dg%2Dh%2Di%2Dj")
        throw "Error: bad result: " + result;
})();
