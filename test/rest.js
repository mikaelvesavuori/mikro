function collect(first, ...rest) { return [first, rest.length, rest[0], rest[1]]; }
console.log(collect(1));
console.log(collect(1, 2, 3, 4));
const arrow = (...all) => all.length + ":" + all[0];
console.log(arrow(), arrow("a", "b"));
class Router { get(t, ...mw) { return [t, mw.length, mw[0](3)]; } }
const r = new Router();
console.log(r.get("/x", n => n * 10, n => n * 100, n => n + 1));
function def(a, b = 5, ...rest) { return [a, b, rest.length]; }
console.log(def(1), def(1, 2), def(1, 2, 3, 4));
console.log(def(1, undefined, 9));
const spreadit = (...args) => args.length + ":" + args.join("|");
const src = [7, 8];
console.log(spreadit(1, ...src));
console.log(spreadit(...src));
function spreadable(a, b, c) { return a + b + c; }
console.log(spreadable(10, ...[1, 2]));

// spread lens: Set spreads its values, Map its [k,v] entries (deviation
// 15's array-index lens, uniformly with for-of and Array.from)
const dedup = [...new Set(["b", "a", "b", "c", "a"])];
console.log("set spread:", JSON.stringify(dedup));
const lensMap = new Map(); lensMap.set("k", 1); lensMap.set("z", 9);
console.log("map spread:", JSON.stringify([...lensMap]));
function collectSpread(...args) { return args.length + ":" + JSON.stringify(args); }
console.log("call spread set:", collectSpread(...new Set([1, 2, 3])));
console.log("call spread map:", collectSpread(...new Map([["a", 1]])));
console.log("mixed literal:", JSON.stringify([1, ...new Set([3]), 4]));
