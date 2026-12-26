/* — the TypeError message laws, node's exact texts for the
 * sites byte-probed against node. Every row is
 * caught-error osutput (e.name + "|" + e.message on stdout): reads, sets,
 * deletes, the in-operator, and the library-callback position. The one
 * out-of-profile family not pinned here (per the deviation-pinning convention):
 * the call-site callee render — node prints the callee source expression
 * ("s", "o.nope", "(0 , \"abc\")"), mikro prints the ToString of the
 * value; needs compile-time source constants on the four call ops
 * (deviations table, notes). Generated against the Node 26
 * oracle. */

const t = (label, f) => {
  try { f(); console.log(label, "-> no-throw"); }
  catch (e) { console.log(label, "->", e.constructor.name, "|", e.message); }
};

// family 1: property reads — node distinguishes null from undefined
t("null-read-x", () => null.x);
t("null-read-chained", () => null.a.b);
t("undef-read-x", () => undefined.x);
t("obj-chain-short", () => ({ a: {} }).a.b.c);
t("null-sym-read", () => null[Symbol("q")]);
t("undef-sym-read", () => undefined[Symbol("q")]);
// primitives box silently — a missing method face is just undefined
t("num-missing-face", () => (5).nope);
t("str-missing-face", () => "abc".nope);
t("bool-missing-face", () => true.nope);

// family 1b: property sets, deletes, and the in-operator — same split
t("null-set", () => { null.x = 1; });
t("undef-set", () => { (void 0).x = 1; });
t("null-sym-set", () => { null[Symbol("q")] = 1; });
t("null-del", () => { delete null.x; });
t("undef-del", () => { delete (void 0).x; });
t("in-null", () => { "x" in null; });
t("in-undef", () => { "x" in undefined; });
t("in-num", () => { "x" in 5; });
t("in-bool", () => { "x" in true; });
t("in-str-key", () => { "len" in "abc"; });
t("in-sym-num", () => { Symbol("s") in 5; });

// family 3: the callback position — node's type-prefixed render
t("cb-num", () => [1].map(5));
t("cb-str", () => [1].forEach("x"));
t("cb-null", () => [1].map(null));
t("cb-undef", () => [1, 2].reduce(undefined));
t("cb-bool", () => [1].every(true));
t("cb-sym", () => [1].filter(Symbol("s")));
t("cb-obj", () => [1].some({}));
t("cb-arr", () => [1].flatMap([2]));
{
  const k = [];
  [1, 2].forEach((v) => k.push(v));
  console.log("cb-fn-ok:", k.join(","));
}

// family 4: iteration refusals — the ToString render
t("forof-num", () => { for (const v of 5) {} });
t("forof-null", () => { for (const v of null) {} });
t("forof-undef", () => { for (const v of undefined) {} });
t("forof-true", () => { for (const v of true) {} });
t("spread-null", () => { const a = [...null]; });
t("map-args-null", () => { const m = new Map(null); });

// symbol description rendering rides the same paths
console.log("sym-desc:", String(Symbol("tagged")), String(Symbol.for("k")) === String(Symbol.for("k")));
