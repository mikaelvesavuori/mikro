// switch semantics: order, fall-through, default, break/continue binding.
// Output must match test/switch.expected byte-for-byte.

let out = "";
switch (2) {
  case 1: out += "one";
  case 2: out += "two";
  case 3: out += "three"; break;
  case 4: out += "four";
  default: out += "def";
}
console.log(out);

// no match: the default clause runs
switch ("zzz") {
  case "a": console.log("A"); break;
  default: console.log("DEFAULT");
}

// no match, no default: nothing runs and the stack stays balanced
switch (99) { case 1: console.log("1"); }
console.log("after-empty");

// the discriminant evaluates exactly once
let evals = 0;
function disc() { evals++; return 3; }
switch (disc()) {
  case 1: case 2: case 3: console.log("three!", evals); break;
  default: console.log("nope");
}

// clause tests after the match never evaluate — but flow falls through
// into the matched clause's neighbors' bodies
let probe = 0;
switch (1) {
  case 1: console.log("match-first");
  case probe++: console.log("after", probe);
}

// a default clause may sit between cases
switch (5) {
  case 1: console.log("mid-1"); break;
  default: console.log("mid-default"); break;
  case 2: console.log("mid-2");
}

// break binds to the switch, continue to the enclosing loop
let log = "";
for (const w of ["a", "b", "c"]) {
  switch (w) {
    case "a": log += "A"; continue;
    case "b": log += "B"; break;
    default: log += "D";
  }
  log += "!";
}
console.log("interplay:", log);

// nesting: an inner switch leaves the outer clause flow intact
switch (1) {
  case 1:
    switch (2) {
      case 2: console.log("nested-hit"); break;
      default: console.log("nested-miss");
    }
    console.log("outer-after");
    break;
  default: console.log("outer-default");
}

// captures inside case bodies close at the block boundary (fresh cells)
const keep = [];
switch (3) {
  case 3: { let cap = 30; keep.push(() => cap); }
  case 4: { let cap2 = 40; keep.push(() => cap2); break; }
}
console.log("caps2:", keep[0](), keep[1]());

// the switch(true) idiom esbuild bundles like to emit
function kind(n) {
  switch (true) {
    case n < 10: return "small";
    case n < 100: return "medium";
    default: return "large";
  }
}
console.log(kind(5), kind(50), kind(500));

// string discriminants and empty switches still balance the frame
switch ("go") { case "go": console.log("go!"); break; }
switch (1) { }
switch (2) { case 3: console.log("never"); }
console.log("balanced:", [1, 2].length);
