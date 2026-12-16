// An error class that sets no `name` is still known by what made it, which is
// how test262's own Test262Error reports itself.
function Test262Error(message) {
    this.message = message || "";
}
Test262Error.prototype.toString = function () {
    return "Test262Error: " + this.message;
};

throw new Test262Error("the thing under test is wrong");
