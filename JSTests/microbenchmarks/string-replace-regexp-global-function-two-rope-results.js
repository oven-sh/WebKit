(function() {
    // Two ropes that are made before each call and returned in turn.
    var replacer;
    var result;
    for (var i = 0; i < 100000; ++i) {
        var open = "<span class=\"" + (i & 7) + "\">";
        var close = "</span><!--" + (i & 7) + "-->";
        var turn = 0;
        replacer = function() { return turn++ & 1 ? close : open; };
        result = "a*b*c*d*e*f*g*h*i".replace(/\*/g, replacer);
    }
    if (result != "a<span class=\"7\">b</span><!--7-->c<span class=\"7\">d</span><!--7-->e<span class=\"7\">f</span><!--7-->g<span class=\"7\">h</span><!--7-->i")
        throw "Error: bad result: " + result;
})();
