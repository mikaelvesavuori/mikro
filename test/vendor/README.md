# Vendored bundles

`pikodb.mjs` — the esbuild single-file bundle of `pikodb` (`esbuild
--bundle --format=esm --platform=node --target=node24` from
`pikodb/src/index.ts`), exactly as consumed by mikrojs's conformance
gate. Kept byte-for-byte as produced; do not edit by hand. Regenerate by
rebundling upstream and copying the artifact verbatim.

The bundle imports only `node:*` builtins — the surface mikrojs
implements (see the README's exclusion list and `docs/src/content/docs/reference/supported.md`). The gate
(`make bundle-gate`) runs this bundle through node and mikro — a boot
canary diffed byte-for-byte. The package's critical paths (writeMany /
group commit, compareAndSwap, batch, TTLs + `cleanupAllExpired`, typed
`PikoTable` iteration, dictionary compression, the corruption quarantine,
and a true cross-process cold load) are exercised by the conformance
suite that ships in the pikodb repository itself: `npm run test:mikro`
(pikodb/tests/mikro/). Mikro's gate proves the runtime boots the real
bundle; pikodb's gate proves the database works under it. (The PikoTable
async-iterator in the vendored bundle delegates with `for await ... yield`
— asyncgen `yield*` is a priced mikro refusal.)

`mikroserve.mjs` — the esbuild single-file bundle of `mikroserve` (the
`mikroserve-gate.mjs` artifact used to smoke the service tier), kept
byte-for-byte as produced; do not edit by hand. Regenerate by rebundling
upstream and copying the artifact verbatim. The gate (`make
mikroserve-gate`) boots this bundle under mikro on 127.0.0.1:29498 and
byte-diffs six request transcripts (two GETs, one POST with a JSON body,
one 404, and two streamed-fixture routes: the reference pump writing
multi-frame chunks through the live-response path, and the upstream
`c.binaryStream` helper — side by side as the contract for streaming
file serving: chunked + Connection: close on both lanes, progressive
writes on loop turns), alongside the existing suites. The bundle tracks
upstream `mikroserve@1.3.0` (`c.binaryStream`, plus the 1.2.0 hardening
that was built but never published — decodeURIComponent route-param
guard, `escapeRegExp` wildcard routing fix, rate-limiter unref, multipart
filename sanitizer — and mikroconf 1.1.0's UNSAFE_KEYS prototype-pollution
guard, rebuilt verbatim); descriptor responses now carry an exact
`Content-Length` (upstream 1.2.0 behavior), so the pins were re-seated
with the rebundle; only the auto `Date` and node-only `Keep-Alive` headers
differ from the node twin, verified before pinning.

`molnos_core.mjs` — the 283,916-byte esbuild single-file bundle of
molnos_core (published molnos dist), the large cold-start fixture the
canary gates so parser/compiler drift cannot hide behind trivial-file
numbers. Kept byte-for-byte as produced; do not edit by hand. It is the
owner's own bundle, same standing as the others. The canary
(`make canary`) gates `--check` on it at p50 <200 ms (measured ~52 ms on
the dev box; the slack is the CI-runner allowance — the gate exists to
catch multi-x drift, not to rank hosts).

`mikroevent.mjs` — the esbuild single-file bundle of the mikroevent
package (`esbuild --bundle --format=esm --platform=node --target=node24`
from `mikroevent/src/index.ts`). The gate (`make mikroevent-gate`)
concatenates the driver onto the bundle (the `export {...}` tail stripped, the
mikroserve/pikodb pattern), runs the same file under node and mikro,
and byte-diffs the transcripts.

`mikrovalid.mjs` and `mikroconf.mjs` — the validation and config
packages, same vendoring pattern. mikrovalid's twin found the object-chain
gap (its isPlainObject feature-detect — `Object.getPrototypeOf(input)
=== Object.prototype` — returned false because plain literals chained to
nothing; fixed for the whole class). The gates
(`make mikrovalid-gate`, `make mikroconf-gate`) run both engines over
the same smoke files, byte-diffed.

`mikrohash.mjs`, `mikrosign.mjs`, `mikroformat.mjs`, `mikrolog.mjs`
— a later wave of the census. Same bundling as the others (`esbuild
--bundle --format=esm --platform=node --target=node24` from each package's
`src/index.ts`), kept byte-for-byte as produced. The gates (`make
mikrohash-gate`, `make mikrosign-gate`, `make mikroformat-gate`, `make
mikrolog-gate`) concatenate each driver onto its bundle and byte-diff
node vs mikro. What each twin demanded — all node-true and pinned in
`test/census-laws.js`:

- **mikrohash**: `digest('binary'/'latin1')` + the raw-Buffer `binary` face (`JSON.stringify(Buffer)` verbatim — `{"type":"Buffer", "data":[…]}`). Its anonymous `class extends Error` errors exposed the extends mint's missing `constructor` plant — `(new Kid) .constructor` named the base; fixed.
- **mikrosign**: `import * as crypto from "node:crypto"` (esbuild keeps the star form for external builtins) and `crypto.timingSafeEqual` (its verify core; node's mismatched-length TypeError text probed).
- **mikroformat**: the pure faces are all node-true; `toCurrency` rides `Intl.NumberFormat` — the standing refusal. Its `toNormalized` with an unpassed schema rode `for (const k in undefined)` — mikro threw where the spec enumerates nothing; fixed, along with `Object.keys` on string receivers. `new Date(value).getTime` is its unix face — the Date NUMBER mint is in.
- **mikrolog**: `crypto.randomUUID` (the id stamp), `process.stdout.write` (every formatted log row is written through it — the gate's deterministic formatter makes the package's own echo the byte-diffed transcript, exercising `write` for real in both engines), and `node:module`'s `createRequire` (the import satisfier: the bundle parses and loads; calling the returned require refuses loudly).

Priced census rows (no bundles yet): `mikrotext` (rides mikroserve —
vendored below — plus its tls/net rooms), `mikrometric`/`mikrotrace`
(the external `aws-metadata-utils` dependency does not resolve offline),
`mikromail` (tls/net).

`mikrometric.mjs` and `mikrotrace.mjs` — the third wave of the census.
The owner's aws-metadata-utils install lifted these two rows' priced
blocker; the bundles inline the dependency (`esbuild --bundle` from each
`src/index.ts` wraps it as a CommonJS module), which pulled esbuild's
CJS-interop prelude into the profile and demanded the NAMED FUNCTION
EXPRESSION (`(cb, mod) => function __require {}`). Chasing the twins
found and fixed the engine's deepest compile bug yet: a declarative
no-init static (`static spans;`) read uninitialized stack memory as its
initializer def index (the class bisects answered differently per shape
because the bug rode the parse-time C stack); and the class mints planted
the constructor's `prototype` prop enumerable (Object.keys/for-in listed
it). Mikrotrace's trace/span machinery exercises it all: the 12-slot
static table, the string-keyed CJS module method, HMAC-adjacent random id
minting.

Determinism in both gates: every row — driver prints and package echoes
alike — rides ONE captured `process.stdout.write` (restored and drained
at the end), with the per-run ids and timestamps normalized in the
drain. Mikrometric's EMF payloads keep their Timestamp as a shape
assertion via a sane-range check; mikrotrace's span ids and the W3C
traceparent print only as shape/length/charset assertions.

Still priced: mikrotext (the mikroserve alias rider plus its own crypto
rooms), mikromail (tls/net).

`mikrotext.mjs` — the bundle of the server entrypoint: importing it boots
`startServer` (mikroserve over plain HTTP — the tier; its https/http2
options are the standing edge refusal). Bundled with the
`--alias:mikroserve=…` esbuild rider against the vendored mikroserve
bundle. The gate (`make mikrotext-gate`) extends the fetch-gate pattern
into a node twin: each engine boots the server process and runs the same
client driver over local fetch — the full room lifecycle
(create/invite/join/relay/paginate/burn, every validation and error
code, the message-replay digest dedupe) byte-diffed. The twin demanded
`Date.parse` (the room/message expiry gates) — it ships as the ECMA ISO
family, all-UTC; the loose formats answer NaN.

`mikroauth.mjs` and `mikromail.mjs` — the last packages on disk.
mikroauth bundles with aliases onto the standing vendor bundles
(mikroconf, mikroserve, pikodb) plus the inlined mikromail rider (kept at
`mikromail.mjs` for the alias; its tls/net faces ride the refused
namespaces — the driver never calls a live send path, so the package
loads while its transport tier stays the standing refusal).

The gate (`make mikroauth-gate`) runs the in-memory provider lane —
in-process storage plus a captured outbox — through the full auth
surface: JWT sign/verify/decode (the HS256 HMAC + base64url faces),
every verify refusal (tamper/expired/not-before/issuer), token creation
with the middleware rows, the magic-link flow (storage writes,
one-time-use, email mismatch), refresh rotation, and the session
list/logout/revoke family. Timestamps and ids print only as
shape/length/boolean; messages and error rows print verbatim.

Result: mikroauth demanded ZERO new engine work — the whole package ran
byte-identical on the foundation the census built (mikroconf's config
merge, crypto's HMAC, URL, EventEmitter, the in-memory object machinery).
The profile runs every package on disk without new engine work.

`lib-picocolors.mjs` and `lib-picomatch.mjs` — famous-bundles batch, the
outsider-credibility twins: zero-dependency ecosystem libraries under the
same method as the owner's packages (picocolors v1.1.1 — vite's color
engine; picomatch v4.0.3 — vite's glob engine). The gates rewrite the
bundles' `export default X;` tail into a binding (`var LIB_default = X;`)
instead of stripping an export block.

The picomatch twin paid three finds: **Object.assign's kind law**
(function targets and function/array/string sources were silently
skipped — picomatch installs its whole facade via
`Object.assign(picomatch, …)`), and the deepest one: the
**lazy-optional backtracking bug** — run yields ONE body outcome, so
`(?:(?:.)*?…)?` never re-asked the body's next inner choice when the
continuation failed; the parse-time `(AY|Y)` rewrite fixed it and the
globstar `**/*.js` compile went byte-true. The same work brought
Annex-B regex identity escapes and the BMP \uXXXX escape (ajv's URI
family demanded them).

Famous bundles that price out, each named: ajv 6 (loads; its compile
hits the new Function forever-refusal — the eval family; the BMP
code-unit class ranges of uri-js's URL regex priced alongside),
yaml 2 (the unicode-mode lexer regex), chalk 4 (the CJS lazy
`require("os")` — bundles, not resolvers).
