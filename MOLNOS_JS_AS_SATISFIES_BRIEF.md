# Mikro — plain-JS parsing of `as` and `satisfies`

From: MolnOS 2.0 (molnos-core) · Audience: Mikro agent · Actionable: **mikro repo only**
Status: open — molnos-core has a workaround, not a fix.

## Executive summary

Mikro parses the TypeScript-style infix operators `as` and `satisfies` **while parsing plain JavaScript input**. Both are legal ES2015+ identifiers, so any real-world JS payload can legitimately contain them — including `import as from 'node:crypto'`, which esbuild happily emits under identifier minification. When mikro applied the TS infix interpretation to `as`, module evaluation threw `ReferenceError: as is not defined` and the MolnOS functions service was unusable.

The emergency fix in molnos-core was disabling identifier minification for **both** lanes (one shared bundle), shrinking nothing but costing ~160 KB of dead weight (~400 KB → ~561 KB). That is a permanent tax on every Node user and every Docker pull, imposed by a parser behavior — not by a language requirement.

**Ask:** in mikro, TS-only infix operators must be recognized as operators only when parsing TypeScript. Then molnos-core re-enables identifier minification and the bundle is one artifact, two lanes, ~400 KB.

## Exact failure mode

1. MolnOS builds one artifact, `dist/molnos_core.mjs`, for both lanes (`esbuild.config.mjs`, formerly `minify: true`).
2. esbuild is free to emit identifiers like `as` (`import as from "node:crypto"` is valid JS; esbuild's minifier treats `as` as an ordinary short identifier and reuses it).
3. Mikro's parser resolved `as` as the TS-style `expr as Type` operator instead of an identifier.
4. At module evaluation, the binding `as` never existed (the import binding was parsed as an operator expression) → `ReferenceError: as is not defined`.
5. In production on the Mikro lane this surfaced as a hard deadlock at boot (initial magic-link send); the identical bundle parsed and ran fine under Node.

`satisfies` is the second surviving TS infix operator that is also a legal JS identifier (`x satisfies Foo` vs `const satisfies = …`). Any other TS-only keyword that is a valid JS identifier with infix behavior in type position has the same exposure; `as` and `satisfies` are confirmed in the wild.

## What to change

1. **Gate TS-only infix operators behind the TypeScript source type.** `as` and `satisfies` must be operators only when the input grammar is TypeScript.
2. **Detect source type from input, defaults preserved:**
   - `.ts` / `.tsx` / `.mts` / `.cts` → TypeScript grammar (unchanged behavior, including `x as number`).
   - `.js` / `.mjs` / `.cjs` → JavaScript grammar (`as` and `satisfies` are ordinary identifiers).
   - Explicit flag (e.g. `--input-type=js|ts`) to force a mode — default for ambiguous inputs must stay whatever it is today to avoid silent regressions elsewhere; JS grammar strictly for .mjs/.js/.cjs and explicit flag.
3. JS mode must accept, as valid, programs such as:
   - `import as from 'node:crypto'`
   - `const satisfies = 123; export default satisfies;`
   - `export default async function handler() { return as(the_argument) }`
   - Arbitrary minified output containing `as` / `satisfies` as identifiers of any binding position (params, imports, function names).
4. TS mode must not regress: `x as number`, `foo satisfies Bar`, `as` as a type assertion target, etc.
5. **No new required configuration.** Real-world JS bundles never declare their grammar; correct sniffing by filename (or content detection if mikro already does that) is the required behavior. Never require embedders to opt in — the common case must parse correctly out of the box.

## Acceptance criteria / how it will be verified (on the MolnOS side)

- esbuild config flipped back to full minify (`minifyIdentifiers: true`) and `dist/molnos_core.mjs` rebuilt. Expected: artifact back to ~400–420 KB, byte-identical for both lanes (one artifact, unchanged principle).
- `MOLNOS_MIKRO_PATH=<mikro 0.2.0 build> node tools/twin-gate/run.mjs` passes 44/44 on the mikro lane.
- `npm run test:unit` (1155) stays green; user journeys stay 13/13 both lanes.
- Mikro parses and evaluates a module containing `import as from 'node:crypto'` with no diagnostics; ideally property-based/fuzz check that arbitrary identifiers including `as` and `satisfies` are accepted in .mjs input.
- MolnOS then ships one minified artifact again; docs size figures (~550/561 KB) get updated in a later docs pass (not part of this task).

## Constraints / non-goals

- Do not change TS semantics, module resolution, or import attributes behavior.
- Do not add configuration the embedder must discover; filename/content sniffing is in scope.
- No performance regressions on the common path — the check is one predicate on the parse path.
- Do not "fix" this by treating `as` as always-identifier (TS `as` assertions must keep working) — the fix is grammatical, not keyword-related.

## Appendix — why the workaround exists (do not "fix" in molnos-core)

molnos-core ships ONE bundle for both lanes (one artifact, two lanes — byte-identical by construction). The parser ambiguity is therefore not a boundary molnos-core can wall off per-lane. The workaround (`minifyWhitespace`/`minifySyntax` only, identifiers verbatim) is the least-bad emergency option, accepted at +160 KB for both lanes and for Docker pulls. Removing that tax is only possible in the parser or by giving up the one-artifact principle — the latter is explicitly rejected.

---

Suggested regression corpus (non-exhaustive):

```js
// must all parse & evaluate cleanly in .mjs
import as from 'node:crypto';
export default as('x');

export const satisfies = [1, 2, 3];

export default function satisfies(arg) { return arg; }

export default function (as) { return as; }
```

```ts
// must stay valid TS
export const x = (y as number);
export const z = (y satisfies number);
```
