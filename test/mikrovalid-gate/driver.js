// The mikrovalid demand driver — census twin: the pure-JS
// validation package (no node: imports at all; the WeakMap metaCache
// rides 's tier). The shapes come verbatim from the package's own
// test suite; the twin discipline is whatever comes out must be
// byte-identical under node and mikro.
const mikrovalid = new MikroValid(true);

// (1) the nested-object shape from their own Settings tests, the
// additionalProperties refusal row
const nestedRes = mikrovalid.test(
  {
    properties: {
      inside: {
        type: "object",
        thing: { type: "string" },
        additionalProperties: false
      }
    }
  },
  { inside: { somethingElse: "...?" } }
);
console.log("nested-addl:", JSON.stringify(nestedRes));

// (2) plain type rows
console.log("str-ok:", JSON.stringify(mikrovalid.test(
  { properties: { name: { type: "string" } } },
  { name: "Rex" })));
console.log("str-bad:", JSON.stringify(mikrovalid.test(
  { properties: { name: { type: "string" } } },
  { name: 5 })));
console.log("num-ok:", JSON.stringify(mikrovalid.test(
  { properties: { age: { type: "number" } } },
  { age: 3 })));
console.log("nested-type:", JSON.stringify(mikrovalid.test(
  { properties: { user: { type: "object", properties: { id: { type: "string" } } } } },
  { user: { id: 7 } })));

// (3) the missing-input refusal (a thrown Error row)
try {
  mikrovalid.test({ properties: {} });
  console.log("missing: no-throw");
} catch (e) {
  console.log("missing:", e.message);
}

// (4) schemaFrom + the metaCache round (the WeakMap is keyed on the
// schema object — the same one twice, a fresh one after: 's
// surface driven by the real code)
const schema = mikrovalid.schemaFrom({ properties: { q: { type: "boolean" } } });
console.log("wm:", JSON.stringify(mikrovalid.test(schema, { q: true })), JSON.stringify(mikrovalid.test(schema, { q: 1 })));
console.log("wm2:", JSON.stringify(mikrovalid.test(mikrovalid.schemaFrom({ properties: { q: { type: "boolean" } } }), { q: "x" })));
