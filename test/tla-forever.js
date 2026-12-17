/* — the unsettleable top-level await. Nothing can
 * settle the promise, nothing keeps the loop alive: node's outcome is
 * a warning and exit code 13, and mikro matches (warning on stderr,
 * stdout pinned here; exit 13 is expected behavior, not a crash). */
console.log("forever: before");
await new Promise(function () {});
console.log("forever: NOT REACHED");
