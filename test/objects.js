// Objects, arrays, property access, and this. Output must match
// test/objects.expected byte-for-byte; `make test` enforces it.

// objects
let point = { x: 5, y: 10 };
console.log("pt:", point.x, point.y);
point.x = point.x * 2;
console.log("pt2:", point.x);
point.z = 7; // dynamic add
console.log("pt3:", point.z, point.missing);
let key = "dyn";
point[key] = "value";
console.log("pt4:", point.dyn);
point[key] += "!";
console.log("pt5:", point["dyn"]);
console.log("obj:", point);

let cfg = { name: "app", limits: { max: 3 } };
cfg.limits.max = 9;
console.log("cfg:", cfg.limits.max, cfg.name);
cfg.limits.max += 1;
console.log("cfg2:", cfg.limits.max);

let sname = "k";
let sho = { sname, computed: sname + "v" };
console.log("sho:", sho.sname, sho.computed);

console.log("print:", { a: 1 }, [1, "x", true]);
console.log("str:", "" + [1, 2], "" + { a: 1 });

// this and methods stored as properties
let counter = { n: 0 };
function inc() { this.n += 1; return this.n; }
counter.inc = inc;
counter.inc();
counter.inc();
console.log("this:", counter.inc());

let pair = { a: 1, b: 2 };
function sum() { return this.a + this.b; }
pair.total = sum;
console.log("sum:", pair.total());

let stats = { count: 0, items: [] };
function addStat(v) { this.count += 1; this.items.push(v); return this.count; }
stats.add = addStat;
stats.add("a");
stats.add("b");
console.log("stats:", stats.count, stats.items.length, stats.items[1]);

// arrays
let xs = [1, 2, 3];
console.log("arr:", xs[0], xs[1], xs[2], xs.length);
xs[1] = 20;
xs[1] += 5;
console.log("arr2:", xs[1], xs.length);
xs.push(4);
console.log("push:", xs.length, xs[3]);
console.log("pop:", xs.pop(), xs.length);
xs[5] = 9;
console.log("gap:", xs.length, xs[4], xs[5]);
console.log("idx:", xs.indexOf(25), xs.indexOf(999));
console.log("join:", xs.join(), xs.join("-"));

let nested = [[1, 2], [3, 4]];
nested[0][1] = 22;
console.log("nest:", nested[0][1], nested[1][0]);

let items = [ { id: 1 }, { id: 2 } ];
items.push({ id: 3 });
console.log("objs:", items[2].id, items.length);

function firstOf(list) { return list[0]; }
console.log("fn:", firstOf([9, 8]));

let s = "hello";
console.log("stridx:", s[0], s[4], s[9]);
console.log("len:", "abc".length, xs.length);

// Object.fromEntries: pairs or Map (the lens); Object.freeze: identity
console.log("fromEntries:", JSON.stringify(Object.fromEntries([["a", 1], ["b", 2]])));
const feMap = new Map(); feMap.set("m", 7);
console.log("fromEntries map:", JSON.stringify(Object.fromEntries(feMap)));
console.log("fromEntries mixed:", JSON.stringify(Object.fromEntries([[1, "one"], ["x", 2]])));
const frozen = Object.freeze({ pinned: true });
console.log("freeze identity:", frozen.pinned, Object.freeze([1, 2]).length);

// the flat property-descriptor model: every own prop is a data prop
// {writable:true, enumerable:true, configurable:true}
const fd = { a: 1 };
Object.defineProperty(fd, "b", { value: 2, writable: true, enumerable: true, configurable: true });
console.log("flat define:", fd.b, JSON.stringify(Object.keys(fd)));
const fdDesc = Object.getOwnPropertyDescriptor(fd, "a");
console.log("flat desc:", fdDesc.value, fdDesc.writable, fdDesc.enumerable, fdDesc.configurable);
console.log("flat missing:", Object.getOwnPropertyDescriptor(fd, "zz"));
console.log("flat desc own-check:", fdDesc.hasOwnProperty("get") === false, fdDesc.hasOwnProperty("value"));
console.log("gopn obj:", JSON.stringify(Object.getOwnPropertyNames(fd)));
console.log("gopn arr:", JSON.stringify(Object.getOwnPropertyNames([7, 8])));
const fdArr = [1, 2, 3];
Object.defineProperty(fdArr, "length", { value: 1, writable: true });
console.log("flat arr resize:", fdArr.length);
const fdProto = { greet() { return "hi"; } };
const fdMade = Object.create(fdProto);
console.log("create:", fdMade.greet(), Object.getPrototypeOf(fdMade) === fdProto);
console.log("create null:", Object.getPrototypeOf(Object.create(null)) === null);
console.log("empty define:", Object.defineProperty({}, "solo", {}).solo);
console.log("hop:", fd.hasOwnProperty("a"), fd.hasOwnProperty("b"), fd.hasOwnProperty("nope"));
console.log("hop arr:", [1].hasOwnProperty("0"), [1].hasOwnProperty("length"), [1].hasOwnProperty("nope"));
console.log("hop str:", "ab".hasOwnProperty("1"), "ab".hasOwnProperty("length"), "ab".hasOwnProperty("nope"));
class HopK { }
const hopInst = new HopK();
console.log("hop via chain:", hopInst.hasOwnProperty === undefined, typeof hopInst.hasOwnProperty === "function");

// bracket reads walk the prototype chain (a['k'] === a.k) and serve the
// flat-model Object helpers just like dot reads
class Chain { m() { return "from-chain"; } }
const chainInst = new Chain();
console.log("bracket chain:", chainInst["m"](), typeof chainInst["hasOwnProperty"]);
console.log("bracket vs dot:", chainInst["m"] === chainInst.m);
const plain = { a: 1 };
console.log("bracket plain:", plain["a"], plain["nope"]);

// the flat-model prototype trio: toString (the + operator's stringifier:
// arrays join, objects "[object Object]") and valueOf (identity)
console.log("toString arr:", [3, 4].toString());
console.log("toString obj:", ({ k: 1 }).toString());
console.log("toString str:", "abc".toString());
const vo = { x: 1 };
console.log("valueOf self:", typeof vo.valueOf());
const voArr = [9];
console.log("valueOf arr self:", voArr.valueOf() === voArr);


// — accessors: real {get,set} pairs in object literals —
// (keys/values/entries/for-in/in/hasOwn enumerate and invoke them)
const acc = { base: 2, get double() { return this.base * 2; },
              set double(v) { this.base = v / 2; } };
console.log("acc get:", acc.double);
acc.double = 10;
console.log("acc set:", acc.base);
console.log("acc keys:", JSON.stringify(Object.keys(acc)));
console.log("acc values:", JSON.stringify(Object.values(acc)));
console.log("acc entries:", JSON.stringify(Object.entries(acc)[1]));
console.log("acc in/hasOwn:", "double" in acc, Object.hasOwn(acc, "double"));
const accSpread = { ...acc, extra: 1 };
console.log("acc spread:", JSON.stringify(accSpread));
console.log("acc json:", JSON.stringify(acc));
const accDesc = Object.getOwnPropertyDescriptor(acc, "double");
console.log("acc descriptor:", typeof accDesc.get, accDesc.set === undefined,
            accDesc.enumerable, accDesc.configurable);
const sameKey = { get v() { return 1; }, set v(x) { this.n = x; } };
sameKey.v = 5;
console.log("acc getset merge:", sameKey.v, sameKey.n);
console.log("acc data then accessor:", { v: 1, get v() { return 2; } }.v);
console.log("acc accessor then data:", { get v() { return 3; }, v: 4 }.v);
const gone = { get v() { return 1; } };
delete gone.v;
gone.v = 42;
console.log("acc delete then data:", gone.v, Object.keys(gone).join(","));
const tgtA = {};
Object.defineProperty(tgtA, "ro", { get() { return 5; } });
console.log("acc define:", tgtA.ro);
try { Object.defineProperty(tgtA, "bad", { get: 1 }); } catch (e) { console.log("acc bad get:", e.name); }
try { Object.defineProperty(tgtA, "bad", { get() { return 1; }, value: 2 }); } catch (e) { console.log("acc mixed:", e.name); }

// — literal __proto__: sets the chain (obj/null; primitives ignored) —
const accProto = { greet() { return "hi"; } };
const child = { __proto__: accProto, own: 1 };
console.log("proto chain:", child.greet(), Object.getPrototypeOf(child) === accProto);
console.log("proto null:", Object.getPrototypeOf({ __proto__: null }) === null);
console.log("proto ignored:", Object.hasOwn({ __proto__: 5 }, "__proto__") === false);
const setter = { set tag(v) { this.tagged = v * 10; } };
Object.assign({ ...setter }, {});
const viaSet = { __proto__: setter };
viaSet.tag = 4;
console.log("proto setter:", viaSet.tagged, Object.hasOwn(viaSet, "tag") === false);

// — Object is a real constructor; the integrity family is measurable —
const viaNew = new Object();
viaNew.v = 1;
console.log("new Object():", viaNew.v, new Object({ w: 2 }).w, Object({ z: 3 }).z);
console.log("statics intact:", JSON.stringify(Object.keys({ a: 1 })),
            Object.hasOwn({ b: 2 }, "b"), Object.getPrototypeOf(new Object()) === null);
const locked2 = {};
Object.preventExtensions(locked2);
console.log("extensible:", Object.isExtensible({}), Object.isExtensible(locked2),
            Object.isExtensible(() => 1), Object.isExtensible([1]), Object.isExtensible(5));
console.log("frozen flags:", Object.isFrozen({}), Object.isFrozen(locked2),
            Object.isFrozen(Object.freeze({})), Object.isFrozen(() => 1),
            Object.isFrozen(5));
console.log("freeze identity:", Object.freeze(locked2) === locked2);

// — object literals inside var initializers: string/numeric keys,
// trailing commas — the scanner's decl-chain must not eat the literal —
const tlc1 = { a: 1, b: 2, };
console.log("tlc:", tlc1.a, tlc1.b);
var tlc2 = { 0: 1, "1": "x", z: {} };
console.log("sputnik shapes:", tlc2[0], tlc2["1"], typeof tlc2.z);
const tlc3 = {
  value: 1,
  configurable: true,
  "1": "x",
};
console.log("tlc keys:", tlc3.value, tlc3.configurable, tlc3["1"]);
const tlc4 = {
  m() { return 1; },
};
console.log("tlc methods:", tlc4.m());
const tlc5 = { ...{ x: 9 }, };
console.log("spread tlc:", tlc5.x);
var { v } = { v: 3 }, w = { k: "1", "2": "two" };
console.log("chain after:", v, w.k, w["2"]);

// — the JSON fallthrough family (pinned by the dynamic-import test):
// a Promise serializes as {} (no own enumerable string-keyed props);
// symbols drop as members and yield undefined at top level — exactly
// like functions. All byte-diffed against Node.
console.log("json promise:", JSON.stringify(Promise.resolve(1)),
            JSON.stringify({p: Promise.reject(2).catch(()=>1), q: 7}));
const jsonSym = Symbol("s");
console.log("json symbol:", JSON.stringify(jsonSym),
            JSON.stringify({a: 1, b: jsonSym}),
            JSON.stringify([1, jsonSym, Promise.resolve(0)]));

// — computed keys: [expr] keys take the full
// ToPropertyKey law, method shorthand rides the same arm, symbol keys
// stay symbols, and nameless fn/arrow values inflect their name from
// the key ([desc] for symbols) — node-true, byte-diffed.
const ckey = "dyn";
const cobj = { [ckey]: 1, ["lit" + "eral"]: 2, [`t${1}`]: 3, [3]: 4, [true]: 5 };
console.log("cdyn:", cobj.dyn, cobj.literal, cobj.t1, cobj["3"], cobj.true);
console.log("ckeys:", Object.keys(cobj).join("|"));
const cmethod = { [ckey]() { return 7; }, ["m" + "2"]: function () {} };
console.log("cmethod:", cmethod.dyn(), cmethod.dyn.name, cmethod.m2.name);
const cbad = {};
cbad[Symbol.iterator] = () => ({ next: () => ({ done: true }) });
console.log("csym-key:", typeof cbad[Symbol.iterator], Object.keys(cbad).length);
const cit = { [Symbol.iterator]() { let i = 0; const it = { next: () => i < 3 ? { value: i++, done: false } : { done: true } }; return it; } };
const cnames = [];
for (const x of []) cnames.push(x); // arrays keep the fast path
console.log("cnamed:", JSON.stringify(cit[Symbol.iterator].name));
const cdynArrow = { ["ar"]: () => 5 };
console.log("carrow:", cdynArrow.ar.name, cdynArrow.ar());
const creg = { [Symbol.for("ck")]: 1 };
console.log("creg:", creg[Symbol.for("ck")]);
