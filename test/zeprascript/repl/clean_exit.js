// A script that runs to the end exits zero and reports nothing.
var total = 0;
for (var i = 0; i < 10; i++) total += i;
if (total !== 45) throw new Error("arithmetic is broken");
console.log("finished");
