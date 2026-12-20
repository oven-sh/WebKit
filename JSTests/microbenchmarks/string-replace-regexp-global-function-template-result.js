(function() {
    // A template with seven placeholders makes a rope of more than twenty strings for each match, none of them long.
    var replacer = function(match, name, offset) {
        return `<a href="/${name}" id="${name}-${offset}" class="${name}" title="${match}" data-at="${offset}">${name}</a>`;
    };
    var result;
    for (var i = 0; i < 150000; ++i)
        result = "see {home}, {about} and {contact}".replace(/\{(\w+)\}/g, replacer);
    if (result.length != 263)
        throw "Error: bad result: " + result.length;
})();
