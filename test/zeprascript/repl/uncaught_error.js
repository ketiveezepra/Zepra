// The repl must report an uncaught error by name and message, and exit
// non-zero, so a script runner can tell a failed run from a finished one.
// Errors that *are* caught must not be reported, and the lines before the
// throw must still run.
try {
    null.x;
} catch (e) {
    console.log("caught " + e.name);
}

function thrower() {
    var o;
    return o.property;
}

console.log("before the throw");
thrower();
console.log("never reached");
