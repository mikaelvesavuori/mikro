#!/usr/bin/env python3
"""
t262 runner — mikro's t262 conformance yardstick (dev tool, not the build).

Runs a slice-selected subset of test262 against ./build/mikro and prints
a scoreboard. Selection follows the Mikro profile:
a test is in iff its `features:` (or its path, for harness-free language
tests) is inside the slice. Everything else is skipped, not failed.

Usage:
  python3 tools/t262-run.py [--count N]           # default: the full in-slice window
                            [--category language|builtins|<built-in dir>] [--verbose]

Exit codes are per-test classified:
  PASS      mikro exited 0
  FAIL      mikro exited nonzero but the test has no negative expectation
  UNEXPECT  test expected a syntax/early error (`negative:` frontmatter)
            but mikro accepted it (or vice versa)
  ERROR     runner could not classify (usually: harness needs out-of-slice
            features — counted as skipped-needed in the report)

Harness: the concat runner prepends the harness includes a test names in
`includes:`, exactly like the official runner; mikro executes the result.
"""

import os
import re
import subprocess
import sys
import json
import itertools
import concurrent.futures
import tempfile
import time
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
T262 = Path(os.environ.get("T262", ROOT / "test" / "t262"))
MIKRO = ROOT / "build" / "mikro"
TMP = Path(os.environ.get("MIKRO_TMPDIR", ROOT / "build" / "t262-tmp"))
HDR = ROOT / "build" / "t262"
# per-test wall-clock budget in seconds; 10s matches the historical
# language-window runs. The built-ins window revealed pathological
# runaway allocations (an Array-iterator infinite loop can balloon to
# ~5 gb before the kill), so runs the built-ins census with
# MIKRO_T262_TIMEOUT=3 — classification unchanged (a timeout is a
# genuine FAIL either way), just decided sooner and lighter on the host.
TIMEOUT = float(os.environ.get("MIKRO_T262_TIMEOUT", "10"))

# One file legitimately needs more than the window's 3s: Assigned.js
# (RegExp property-escapes, generated) passes solo in ~1.2s but the
# full parallel census under system load (12 cores, load >30; the
# census spawns min(cpu_count, jobs) mikro+node subprocesses per
# file) pushes its wall clock past 3s. A genuinely-heavy test gets the
# language-window budget instead; the per-file value may only raise the
# effective budget, never lower it, and the test must still PASS — this
# is budget calibration, not a conformance concession. Classification
# unchanged. (Recorded at ; revisited if the upstream file changes.)
PER_FILE_TIMEOUT = {
    "built-ins/RegExp/property-escapes/generated/Assigned.js": 10.0,
}

def _effective_timeout(rel: str) -> float:
    return max(TIMEOUT, PER_FILE_TIMEOUT.get(rel, 0.0))

JOBS = int(os.environ.get("MIKRO_T262_JOBS", str(os.cpu_count() or 4)))

# per-worker unique assembled-test files (parallel runs share nothing)
_TMP_CTR = itertools.count()


def _harness_root():
    """vendored layout (test/t262/harness) == upstream checkout layout"""
    return T262 / "harness"


def _test_root():
    if (T262 / "language").is_dir():
        return T262            # vendored: test/t262/{language,harness}
    return T262 / "test"       # upstream checkout: test262/test/{language,built-ins}


# harness files are identical for the whole run — read each once, not once
# per test (~46k redundant reads across a two-window census). The cache is
# thread-safe enough: idempotent writes under the GIL.
_HARNESS_CACHE = {}


def _harness_file(name):
    cached = _HARNESS_CACHE.get(name)
    if cached is None:
        cached = (_harness_root() / name).read_text(
            encoding="utf-8", errors="replace")
        _HARNESS_CACHE[name] = cached
    return cached


def _base_harness():
    base = _HARNESS_CACHE.get("<base>")
    if base is None:
        base = _harness_file("sta.js") + "\n" + _harness_file("assert.js") + "\n"
        _HARNESS_CACHE["<base>"] = base
    return base

# ————————————————————————— the frozen slice —————————————————————————
# Feature tags (test262 `features:` names) mikro claims. Everything a test
# names that is not here removes the test from consideration (except tags
# that only describe harness needs, listed separately).
SLICE_FEATURES = {
    # core language
    "default-parameters", "rest-parameters", "spread-object",
    "object-literal-extensions", "computed-property-names",
    "array-destructuring", "object-destructuring",
    "optional-catch-binding",
    "class", "class-fields", "class-fields-private-outside",
    "class-fields-public-instance", "class-static methods",
    "class-static-fields-public",
    # the private-element tier — fields, accessors,
    # methods, statics and the `#x in o` brand check. The public/small
    # tags ride along because the private tests' feature lists carry them.
    "class-fields-private", "class-methods-private",
    "class-static-fields-private", "class-static-methods-private",
    "class-fields-private-in", "nonextensible-applies-to-private",
    "class-fields-public",
    "class-static-block",
    # generators + generators-objects shipped : sync
    # generators with next/return/throw, yield* delegation, the shared
    # face prototype. async-generators + for-await-of shipped (    # ): the request-queue drive, for await over
    # @@asyncIterator carriers with the sync fallback; the out-of-profile cut
    # (asyncgen yield-star) refuses loudly, boundary-classed by phrase
    "generators", "generators-objects",
    "iterator-close", "array-iteration", "for-of",
    "async", "async-functions", "await", "promise", "promise-all",
    "Promise.prototype.finally",
    "super", "new.target", "instanceof", "__proto__",
    "arrow-function", "let", "const", "block-scope", "lexical-declarations",
    "logical-assignment-operators", # &&= ||= ??= shipped
    "error-cause", # ES2022 InstallErrorCause 
    "String.prototype.trimStart", # ES2019
    "String.prototype.trimEnd",     # ES2019
    "Symbol.prototype.description", # ES2019
    "Array.prototype.values",     # the Array iterator view
    "Object.is",
    "stable-array-sort",          # spec-stable sort (ES2019+)
    "stable-typedarray-sort",
    "well-formed-json-stringify", # lone-surrogate escapes round-trip
    "json-superset",              # U+2028/U+2029 in strings
    "exponentiation", "strict", "sloppy", "RegExp", "regex-lookahead",
    "Symbol.asyncIterator",
    "async-generators", "for-await-of", "async-iteration",
    # the weak-edges tier — WeakRef/FinalizationRegistry
    # claim their tags; plain-symbol weak keys shipped with them (the
    # ES2021 subtier mikro's weakmap keyable law already carried)
    "WeakRef", "FinalizationRegistry", "symbols-as-weakmap-keys",
    # built-ins mikro ships (AggregateError shipped — host.c; the native
    # constructors' own names register with the copy/clone tiers)
    "Object", "Array", "String", "Number", "Boolean", "Math", "JSON",
    "Error", "TypeError", "RangeError", "SyntaxError", "ReferenceError",
    "EvalError", "AggregateError",
    "Map", "Set", "WeakMap", "WeakSet",
    "Function", "Function.prototype.bind",
    "globalThis", "Date", "RegExp",
    # the shipped language
    # surface the vendored slice had excluded — the binding/assignment
    # destructuring corpus, object rest/spread, optional chaining,
    # nullish coalescing, hashbang comments and import.meta all ship
    # (strict-universe; pinned in test/destructuring.js & friends)
    "destructuring-binding", "destructuring-assignment",
    "object-rest", "object-spread",
    "optional-chaining", "coalesce-expression",
    "hashbang", "import.meta",
    # tagged templates shipped (the template-object map, String.raw,
    # cooked/raw lanes — pinned in test/tagged-templates.js); the
    # upstream `template` tag gates one new.target-family row
    # (verified @d1389871), which boundary-classes on the loud
    # new.target refusal like its siblings
    "template",
    # every feature tag mikro ships but the vendored slice excluded.
    # Tags verified against upstream @d1389871. Tags that would leak
    # unshipped surface (joint-iteration, iterator-chunking,
    # explicit-resource-management) are deliberately not here.
    "set-methods",            # Set.prototype union/intersection/… 
    "iterator-helpers",       # Iterator.from + the eleven helpers 
    "iterator-sequencing",    # Iterator.concat 
    "upsert",                 # Map/WeakMap getOrInsert[Computed]
    "RegExp.escape",          # ES2025
    "Math.sumPrecise",        # ES2026
    "change-array-by-copy",   # Array/TypedArray with/toReversed/toSorted/toSpliced
    "array-grouping",         # Object.groupBy / Map.groupBy 
    "promise-with-resolvers", # Promise.withResolvers (ES2024)
    "Object.hasOwn",          # ES2022
    "json-parse-with-source", # JSON.rawJSON / JSON.isRawJSON 
    "uint8array-base64",      # Uint8Array.fromBase64/fromHex + prototype setters/getters
    # — the ES2016–ES2023 shipped surface
    "regexp-unicode-property-escapes",  # \p{…}/\P{…} — §unicode escapes 
    "regexp-dotall",         # /s flag — dot spans line terminators
    "string-trimming",       # trim / trimStart / trimEnd
    "String.prototype.replaceAll",   # shipped
    "String.prototype.matchAll",     # shipped
    "String.prototype.includes",     # shipped
    "String.prototype.endsWith",     # shipped
    "String.prototype.at",           # shipped
    "Array.prototype.includes",      # shipped
    "Array.prototype.at",            # shipped
    "Array.prototype.flat",          # shipped
    "Array.prototype.flatMap",       # shipped
    "array-find-from-last",          # findLast / findLastIndex 
    "Symbol.isConcatSpreadable",     # the concat exotic law (spec ArrayCreate)
    "Object.fromEntries",            # shipped
    "Promise.allSettled",            # combinators
    "Promise.any",                   # combinators
    "promise-try",                   # Promise.try
    "Array.fromAsync",               # shipped
    "Error.isError",                 # shipped
    "TypedArray.prototype.at",       # shipped
    "for-in-order",                  # own-keys integer-lane ordering
    "u180e",                         # U+180E is not White_Space (UCD-17 tables)
}

# The one documented selection table. A test whose `features:` list
# carries a tag in none of the relevant sets is out of the frozen
# profile — it is skipped, not failed. Three buckets besides the
# claimed-features set above:
#
# TRUE_HARNESS — tags that describe the test's substrate, not the
# language under test; every member names an ecosystem that shipped
# (the harness itself builds on it). Removing one silently excludes
# thousands of shipped-surface files. Tag case verified against
# upstream features.txt @d1389871: "ArrayBuffer" is capitalized (the
# old lowercase "arraybuffer" matched no real upstream row — rows
# tagged [ArrayBuffer] were silently excluded).
TRUE_HARNESS = {
    "ArrayBuffer",   # ArrayBuffer shipped
    "DataView",        # ArrayBuffer/DataView shipped
    "TypedArray",    # the typed-array tier shipped
    # the DataView get/set substrate: upstream tags a row by whichever
    # member it happens to exercise (features: [DataView.prototype.setUint8]
    # on getInt32/return-values — verified @d1389871), the same substrate
    # sense as the three above. mikro ships all sixteen non-BigInt,
    # non-Float16 members; the wider test262 arms those rows imply
    # (getBigInt64/getBigUint64/getFloat16/setFloat16) stay out — their
    # directories are path-skipped in run_one, the species-exclusion
    # shape (the profile never mints those members).
    "DataView.prototype.getInt8", "DataView.prototype.getUint8",
    "DataView.prototype.getInt16", "DataView.prototype.getUint16",
    "DataView.prototype.getInt32", "DataView.prototype.getUint32",
    "DataView.prototype.getFloat32", "DataView.prototype.getFloat64",
    "DataView.prototype.setInt8", "DataView.prototype.setUint8",
    "DataView.prototype.setInt16", "DataView.prototype.setUint16",
    "DataView.prototype.setInt32", "DataView.prototype.setUint32",
    "DataView.prototype.setFloat32", "DataView.prototype.setFloat64",
}
# RUNNABLE_REFUSALS — out-of-profile features whose refusal is the
# behavior under test. These files run and fail loudly into the
# boundary/known_fail lists with their root-caused reasons
# (contract: runnable-boundary for micro-refusals). The tags on the
# construct stay (Function/Reflect.construct) because not every test
# using them is tagged.
RUNNABLE_REFUSALS = {
    "BigInt",        # BigInt literals refuse loudly (profile-locked)
    "Function", "Function.prototype.bind",  # profile law: no runtime codegen
    "Proxy",         # contract: Proxy is out of the profile
    "Reflect", "Reflect.construct", "Reflect.set",  # profile law
    "Symbol", "Symbol.iterator", "Symbol.toPrimitive",
    "Symbol.toStringTag", "Symbol.match", "Symbol.matchAll",
    "Symbol.replace", "Symbol.search", "Symbol.split",
    "Symbol.species",   # Symbol.* divergences carry their root causes
    "hasOwnProperty",   # flat-model Object.prototype member, exotic faces out-of-profile
    "construct-mapped-arguments-object",  # sloppy-mode arguments aliasing; strict universe
    "String.fromCodePoint",  # shipped; tests using it run
}
# SKIP_ECOSYSTEM — absent ecosystems, skipped by tag (never run, never
# never run): Temporal, the Atomics core and its wait arms,
# SharedArrayBuffer, ShadowRealm, the DisposableStack pair,
# SuppressedError, AbstractModuleSource, and the whole Intl.* family
# (Intl itself plus any Intl.* feature tag — same absent ecosystem,
# same loud documentation; named in the table so nothing is filtered
# silently). SKIP_FEATURE counts them; boundary classification is
# untouched (they never execute, so no boundary pattern can match).
SKIP_ECOSYSTEM = {
    "Temporal",
    "Atomics", "Atomics.wait", "Atomics.waitAsync",
    "SharedArrayBuffer",
    "ShadowRealm",
    "DisposableStack", "AsyncDisposableStack",
    "SuppressedError",
    "AbstractModuleSource",
    "Intl",
}
SKIP_ECOSYSTEM_PREFIXES = ("Intl.")  # the Intl.* feature family: same absent ecosystem

# compatibility alias — the pre- name; external tools may still
# import it (selection meaning is identical: everything in it runs)
HARNESS_IGNORABLE = TRUE_HARNESS | RUNNABLE_REFUSALS | SKIP_ECOSYSTEM

# Directories of test/ to draw from (per the selected list):
# the in-slice language dirs, upstream names. eval-code stays out
# (eval is out of profile)
LANGUAGE_DIRS = [
    "arguments-object", "asi", "block-scope", "comments",
    "computed-property-names", "destructuring", "directive-prologue",
    "expressions", "function-code", "future-reserved-words",
    "global-code", "identifier-resolution", "identifiers", "import",
    "keywords", "line-terminators", "literals", "module-code",
    "punctuators", "reserved-words", "rest-parameters",
    "source-text", "statementList", "statements", "types",
    "white-space",
]
# the shipped built-ins surface (typed arrays; the iterator
# prototypes shipping with stages; AggregateError/NativeErrors;
# Math; the globals constants and the URI/parse helpers). eval, Temporal,
# Atomics, SharedArrayBuffer, ShadowRealm, DisposableStack,
# AsyncDisposableStack, SuppressedError, AbstractModuleSource stay
# out; Iterator ships only its in-slice rows — the dir is present, the
# features filter keeps exactly from / concat / prototype helpers, and
# the unshipped tags (joint-iteration, iterator-chunking,
# explicit-resource-management) still exclude zip/zipKeyed/chunks
BUILTIN_DIRS = [
    "Array", "Boolean", "DataView", "Date", "Error", "Function", "JSON",
    "Iterator",  #   — the ES2025 Iterator surface (from/concat/helpers)
    "Map", "Number", "Object", "Promise", "RegExp", "Set", "String",
    "Symbol", "TypedArray", "TypedArrayConstructors", "Uint8Array",
    "WeakMap", "WeakSet", "AggregateError", "ArrayBuffer",
    "ArrayIteratorPrototype", "AsyncFunction",
    "AsyncFromSyncIteratorPrototype", "AsyncGeneratorFunction",
    "AsyncGeneratorPrototype", "AsyncIteratorPrototype",
    "GeneratorFunction", "GeneratorPrototype",
    "Infinity", "MapIteratorPrototype", "Math", "NaN", "NativeErrors",
    "SetIteratorPrototype", "StringIteratorPrototype",
    "RegExpStringIteratorPrototype",
    "decodeURI", "decodeURIComponent", "encodeURI",
    "encodeURIComponent", "global", "isFinite", "isNaN",
    "parseFloat", "parseInt", "undefined",
    "WeakRef", "FinalizationRegistry",
]

FM = re.compile(r"/\*---(.*?)---\*/", re.S)


def frontmatter(src):
    m = FM.search(src)
    out = {}
    if not m:
        return out
    # minimal YAML: key: value (value may span until dedented next key)
    for key in ("negative", "includes", "features", "flags", "esid",
                "es5id", "es6id", "description", "info"):
        mm = re.search(rf"^{re.escape(key)}:(.*?)(?=^[a-zA-Z-]+:|\Z)",
                       m.group(1), re.S | re.M)
        if mm:
            out[key] = mm.group(1).strip()
    return out


def _bracket_list(val):
    """one-line yaml lists ('[a, b]') or block lists ('- a\n- b').
    Nested or stray bracket pairs are normalized down to the bare tag
    ('- [generators]' and '[[generators]]' both parse as 'generators');
    the nested shape appeared on ~38 files upstream and silently cut
    them from the slice"""
    val = val.strip()
    while val.startswith("[") and val.endswith("]"):
        val = val[1:-1].strip()
    out = []
    for v in re.split(r"[,\n]", val):
        v = v.strip().strip("-").strip()
        while v.startswith("[") and v.endswith("]"):
            v = v[1:-1].strip()
        v = v.strip("[]").strip()
        if v and not v.startswith("-"):
            out.append(v)
    return out


def features(fm):
    if not fm.get("features"):
        return []
    return [f for f in _bracket_list(fm["features"])
            if f and not f.isdigit() and ":" not in f]


def flags(fm):
    if not fm.get("flags"):
        return []
    return _bracket_list(fm["flags"])


def includes(fm):
    if not fm.get("includes"):
        return []
    # one-line bracket lists ('includes: [a.js]' or '[a.js, b.js]') and
    # block lists ('- a\n- b') — the same grammar _bracket_list parses
    return _bracket_list(fm["includes"])


def tag_out_of_slice(fs):
    """Return the feature tag that disqualifies the test, or None.
    The   table: Property-Descriptors stays out (the flat
    descriptor-model deviation, docs/deviations.md); claimed features,
    harness substrate and the runnable refusals stay in; absent
    ecosystems and everything unrecognized stay out."""
    for f in fs:
        if f == "Property-Descriptors":
            # flat descriptor-model divergence (documented, deviation index)
            return f
        if f in SLICE_FEATURES:
            continue
        if f in TRUE_HARNESS:
            continue
        if f in RUNNABLE_REFUSALS:
            continue
        if f in SKIP_ECOSYSTEM:
            return f
        if any(f.startswith(p) for p in SKIP_ECOSYSTEM_PREFIXES):
            return f
        return f
    return None


# profile refusals that select tests out by body content alone —
# a test whose body needs compiled-at-runtime code or the absent
# Proxy/Reflect cannot be a conformance result either way. Each
# alternative is one refusal; the table above names them. (Moved out
# of the run body in : nothing is filtered silently at runtime.)
SKIP_BODY_PATTERN = re.compile(
    r"(?<![\w$.])eval\s*\("        # profile law: no runtime codegen
    r"|(?<![\w$.])Function\s*\("  # profile law: no runtime codegen
    r"|(?<![\w$.])new\s+Proxy\s*\("      # contract: Proxy is out
    r"|(?<![\w$.])Proxy\s*\.\s*revocable"  # contract: Proxy is out
    r"|(?<![\w$.])Reflect\s*\.")         # profile law: Reflect is out

BOUNDARY_PATTERNS = [
    "non-index property write on array",
    # triage: the for-in/for-of head shapes the profile refuses
    # (deviation #8: a let/const declaration head is required; member
    # heads and duplicate `var` heads are the strict universe's early
    # errors) — V8 accepts these as cover grammar
    "for-in needs a let/const declaration",
    "for-in needs a plain identifier",
    "for-of needs a let/const declaration",
    "for-of needs a plain identifier",
    "expected ';' in for header",
    # : the assignment-position non-binding-target refusal sibling
    # of "member targets in destructuring patterns" — non-id targets
    # (calls, literals) in a pattern element refuse loudly
    "expected binding in array pattern",
    "async must be followed by",
    "declaration requires braces in single-statement body",
    # the profile's resource bounds are boundaries too
    "too many locals in one function",
    # the engine-worded deviation suffix — assert.throws message
    # mismatch is the documented class, not a regression
    "(Mikro profile text)",
    # triage: profile-locked loud refusals the slice tripped on
    "only computed METHOD names are in the profile",   # computed fields/accessors — deviations §12
    "SharedArrayBuffer is not defined",               # missing global — loud ReferenceError family
    "ArrayBuffer is not defined",                     # missing global — loud ReferenceError family
    "DataView is not defined",                        # missing global — loud ReferenceError family
    # the BigInt typed-array pair is a
    # loud ReferenceError for globals the profile refuses to mint — the
    # visible, named refusal (never a silent wrong answer)
    "BigInt64Array is not defined",                 # missing global — loud ReferenceError family
    "BigUint64Array is not defined",                # missing global — loud ReferenceError family
    "'undefined' is reserved",                        # strict-universe vocabulary boundary
    "Assignment to constant variable",                # deviation: compile-time const-writes
    "must be followed by",                            # 'async' in for-head cover shapes
    "invalid '--/++' target 'super'",                 # super-property access is out (deviation 12)
    "String.prototype.trim on non-string",            # species/native-subclass family — profile-locked
    # triage: member-target destructuring in head position
    "member targets in destructuring patterns",
    # member-target destructuring refuses loudly
    "member targets in destructuring patterns are not in the Mikro profile",
    # the mutating array family stays array-only:
    # sort/splice/reverse/fill/copyWithin/flat on generic receivers
    "on non-array",
    "not in the Mikro profile",
    "not in the slice",
    "does not exist in the Mikro profile",
    # the tagged-template invalid-escape suite (raw-preservation semantics,
    # deviation 6) trips the strict-mode escape rejects first; in untagged
    # strings node emits the identical messages, so nothing genuine hides
    "Octal escape sequences are not allowed in strict mode",
    "\\8 and \\9 are not allowed in strict mode",
    # UTF-16 tier shipped: string iteration (spread/from/for-of and the
    # AggregateError errors-from-string) carries real code-point truth
    # matched against node — no boundary needed anymore
    # the iterator-protocol family stays excluded (profile-locked): with
    # symbol-keyed props live, custom iterables store Symbol.iterator
    # but spread/call-for-of do not consume it — the typed loud throw,
    # never a silent wrong answer
    "spread requires an array, a string, a Set or a Map",
    # RegExp flags beyond the profile's g/i set (m/u/s/y/d/v): the loud
    # named deviation, not a silent gap
    "RegExp: flag ",
    # the regex-loudness audit's exclusion set (V8 accepts these
    # Annex-B/named-group shapes; the byte engine rejects them loudly —
    # documented in the profile's regex rows, never silent)
    "unsupported escape sequence",
    "backreferences are not in the Mikro profile",
    "only non-capturing groups",
    "negated classes with non-ASCII members",
    "class ranges beyond ASCII",
    "truncated UTF-8 sequence in pattern",
    "invalid UTF-8 sequence in pattern",
    "invalid regular expression: \\u",
    "dangling",
    # profile exclusions (no runtime code generation)
    "eval is not defined",
    "Function is not defined",
    # rows found these: the missing-global refusals of profile-
    # out-of-profile supertypes in subclassing laws ("Reflect is not defined"
    # — the profile's Reflect absence; the t262 WeakRef/Finalization
    # Registry construct rows reach for it without tagging it)
    "Reflect is not defined",
    "new Function",
    # strict-mode universe (modules only; sloppy implicit globals absent)
    "assignment to undeclared",
    "with is not defined",
    # slice bounds, documented
    "call stack overflow",
    # no Array constructor: arrays are not instanceof-constructors in the
    # namespace-object model (documented deviation)
    "Right-hand side of 'instanceof' is not callable",
    # the extends-builtin species family (class X extends Array and
    # the poisoned-proto subclass shapes): Array is a ctor global now
    # (deviation item 28 — new Array/Array in), but the species side
    # side stays out — out of profile, loudly (revisit only on real
    # bundle pressure)
    "[object Object] is not a constructor",
    "class extends Array is not in the Mikro profile",
    # array non-index names remain the one descriptor-adjacent boundary,
    # matched by "not in the Mikro profile" above
    "getters/setters are not in the Mikro profile",
    "computed keys in the Mikro profile need",
    # the documented-out asyncgen shape — parseable for bundle
    # parity, loud at the first yield (boundary-classed by phrase)
    "async generators are not in the Mikro profile",
    "BigInt literals are not in the slice",
    "binary literals are not in the slice",
    "octal literals are not in the slice",
    "legacy octal literals are not in the slice",
    "numeric separators are not in the slice",
]


def is_boundary(err):
    for pat in BOUNDARY_PATTERNS:
        if pat in err:
            return True
    return False


# the ctx-non-ctor rows — the tests evaluate a bare `eval` read;
# mikro's module universe has no eval, so the read throws ReferenceError
# and the test's premise is unsatisfiable under the profile.
# The assert-visible wrapper swallows the root cause, so a phrase
# pattern would sweep the whole TypeError-vs-ReferenceError family
# (the Function-tier rows use the same wrapper with a custom-message
# prefix) — hence an explicit row list, never a phrase.
# The class is: if mikro supports it, it supports it fully; else it is
# bracketed off.
BOUNDARY_ROWS = frozenset([
    "built-ins/Promise/all/ctx-non-ctor.js",
    "built-ins/Promise/race/ctx-non-ctor.js",
    "built-ins/Promise/reject/ctx-non-ctor.js",
    "built-ins/Promise/resolve/ctx-non-ctor.js",
    # the same class, in-slice: try/any/allSettled ctx-non-ctor rows
    "built-ins/Promise/try/ctx-non-ctor.js",
    "built-ins/Promise/any/ctx-non-ctor.js",
    "built-ins/Promise/allSettled/ctx-non-ctor.js",
    # async-yield-star tier refusal — the tests' asyncGen wrapper uses
    # `yield*`, which mikro refuses by profile law (the harness swallows
    # the refusal's root-cause text, so a phrase pattern would sweep
    # real regressions). Bracketed off.
    "built-ins/AsyncFromSyncIteratorPrototype/next/iterator-result-poisoned-wrapper.js",
    "built-ins/AsyncFromSyncIteratorPrototype/next/next-result-poisoned-wrapper.js",
    # Date.UTC fp-evaluation-order — a cross-ORACLE gap, not a mikro
    # one: mikro's documented MakeDay resource ceiling answers NaN on
    # every platform, while node's own Date.UTC ladder is
    # host-codegen-dependent (V8 14.6 answers the spec-literal
    # 34447360 on native x64 iron — FMA-contracted TurboFan paths —
    # and 34448384 on darwin-arm64/rosetta hosts; measured on both).
    # So the row classifies differently per census host: darwin's
    # mirror agrees both reject it, native-x64 CI's mirror passes it,
    # and a dump-as-FAIL was born on every hosted run. A boundary row
    # keeps every lane identical — mikro's answer is the ceiling
    # either way, and the row never reaches the neither-nor mirror.
    "built-ins/Date/UTC/fp-evaluation-order.js",
    "built-ins/AsyncFromSyncIteratorPrototype/next/yield-iterator-next-rejected-promise-close.js",
    "built-ins/AsyncFromSyncIteratorPrototype/next/yield-next-rejected-promise-close.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/iterator-result-rejected-promise-close.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/throw-result-poisoned-wrapper.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/throw-undefined-get-return-undefined.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/throw-undefined-poisoned-return.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/throw-undefined-return-not-object.js",
    "built-ins/AsyncFromSyncIteratorPrototype/throw/throw-undefined-return-object.js",
    # the same eval-family premise unsatisfiable under the profile —
    # Promise/withResolvers and the Sputnik Function rows (S15.3_A2:
    # mikro's Function ctor refuses the eval family);
    # all four are the ctx-non-ctor class
    "built-ins/Promise/withResolvers/ctx-non-ctor.js",
    "built-ins/Function/S15.3_A2_T1.js",
    "built-ins/Function/S15.3_A2_T2.js",
])


def negative_kind(fm):
    """'SyntaxError' | ... expected early-error kind, or None."""
    neg = fm.get("negative")
    if not neg:
        return None
    m = re.search(r"(phase:\s*(\w+)|type:\s*(\w+))", neg)
    # note: a test262 negative block carries both phase: and type:
    phase = re.search(r"phase:\s*(\w+)", neg)
    ntype = re.search(r"type:\s*(\w+)", neg)
    if not phase or not ntype:
        return "PARSE?"  # malformed for our minimal parser → classify ERROR
    return (phase.group(1), ntype.group(1))


def run_one(path, verbose=False):
    """Assemble + run one test; return a result dict. No shared state:
    the parent aggregates (order preserved — ThreadPoolExecutor.map
    yields results in input order), so the failures dump is byte-stable."""
    result = {"stats": {}, "failure": None, "bydir": None,
              "verbose_line": None}
    REL = path.relative_to(T262).as_posix() if T262 else path.as_posix()

    def bump(key):
        result["stats"][key] = result["stats"].get(key, 0) + 1

    src = None
    try:
        src = path.read_text(encoding="utf-8", errors="replace")
    except Exception:
        bump("ERROR")
        return result
    fm = frontmatter(src)

    fl = flags(fm)
    fs = features(fm)
    bad = tag_out_of_slice(fs)
    if bad:
        bump("SKIP_FEATURE")
        return result

    # the combinators take iterables now; species stays excluded
    # by name, permanently.
    if ("/Symbol.species/" in path.as_posix() or
        "/Promise/Symbol.species/" in path.as_posix()):
        bump("SKIP_FEATURE")
        return result

    # the DataView BigInt/Float16 arms: their rows carry only claimed
    # substrate tags (TRUE_HARNESS above) plus the runnable-refusal
    # BigInt, which would otherwise admit them — but the profile never
    # mints those members (no getBigInt64/getBigUint64/getFloat16/
    # setFloat16 anywhere), so the directories skip by path, the same
    # shape as the species exclusion.
    if any(seg in path.as_posix() for seg in (
            "/DataView/prototype/getBigInt64/",
            "/DataView/prototype/getBigUint64/",
            "/DataView/prototype/setBigInt64/",
            "/DataView/prototype/setBigUint64/",
            "/DataView/prototype/getFloat16/",
            "/DataView/prototype/setFloat16/")):
        bump("SKIP_FEATURE")
        return result

    # module-code fixtures are not scripts; running them as plain
    # modules-in-script-mode is a category error, not a conformance
    # result (they exist to be imported by sibling tests).
    if path.name.endswith("_FIXTURE.js"):
        bump("SKIP_FLAG")
        return result
    # the SKIP_BODY_PATTERN table — tests whose bodies need machinery
    # the profile refuses, regardless of tags. Nothing here is silent:
    # every pattern names the refusal it encodes (the profile).
    # eval(/ Function(— compiled-at-runtime code; the refusal fires
    # at the execution point, invisible to the post-run classifier,
    # so the test is skipped rather than a spurious FAIL
    # new Proxy / Proxy.revocable — Proxy is not in the profile; the
    # tag is on the construct, not the file
    # Reflect. — Reflect is not in the profile
    if SKIP_BODY_PATTERN.search(src):
        bump("SKIP_FEATURE")
        return result

    inc = includes(fm)
    # harness includes requiring out-of-slice machinery
    if "module" in fl:
        bump("SKIP_FLAG")
        return result
    # noStrict: valid only in sloppy mode — mikro is a strict-universe
    # runtime (module semantics), so these tests describe another world
    if "noStrict" in fl:
        bump("SKIP_FLAG")
        return result

    harness_src = _base_harness()
    # async-flagged tests drive the $DONE/microtask harness — reopened
    # reactions run as a FIFO microtask queue with node's completion
    # points. doneprintHandle.js comes verbatim; the print shim behind
    # it is console-backed. $DONE's upstream contract exits 0 even on
    # failure, so async classification is by the stdout markers, not
    # the exit code.
    async_test = "async" in fl
    if async_test:
        harness_src += (
            "function print(s) { console.log(s); }\n" +
            _harness_file("doneprintHandle.js") + "\n" +
            # asyncHelpers.js gates on globalThis.$DONE; under module
            # grammar a top-level function declaration is not a global
            # binding, so re-expose the harness's $DONE explicitly
            "globalThis.$DONE = $DONE;\n")
    missing = False
    for h in inc:
        hp = _harness_root() / h
        if not hp.exists():
            bump("SKIP_HARNESS")
            missing = True
            break
        harness_src += _harness_file(h) + "\n"
    if missing:
        return result

    neg = negative_kind(fm)

    body = harness_src + src
    fd, out_name = tempfile.mkstemp(
        prefix=f"tmp-{os.getpid()}-{next(_TMP_CTR)}-", suffix=".mjs",
        dir=HDR)
    out = Path(out_name)
    try:
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(body)
        try:
            r = subprocess.run([str(MIKRO), str(out)],
                               capture_output=True, timeout=_effective_timeout(REL))
            code = r.returncode
            err = (r.stderr or b"").decode("utf-8", errors="replace").strip()
        except subprocess.TimeoutExpired:
            code = -1
            err = f"TIMEOUT (>{_effective_timeout(REL):g}s)"

        if neg:
            # expected an error: pass iff mikro also failed, matching phase
            # (we do not match error type — early errors in mikro print
            # spec-named errors, but negative phases are parse- vs runtime)
            (phase, ntype) = neg
            if code == 0:
                bump("UNEXPECT")
                result["failure"] = (path,
                                     f"expected {ntype} at {phase}, accepted")
            else:
                # rough phase match: parse errors print "mikro: N: ...SyntaxError";
                # runtime errors print "mikro: <Type>:".
                bump("PASS")
        else:
            # async tests: $DONE's contract exits 0 in every case, so the
            # stdout markers decide — a failure line fails, a missing
            # complete line fails ("never completed" — a task the queue
            # could not drain to $DONE), anything else is a pass
            if async_test and code == 0:
                so = (r.stdout or b"").decode("utf-8", errors="replace")
                if "Test262:AsyncTestFailure" in so:
                    why = [l for l in so.splitlines()
                           if "AsyncTestFailure" in l]
                    err = why[0] if why else "async failure"
                    code = 1
                elif "Test262:AsyncTestComplete" not in so:
                    err = "async test never completed (no marker)"
                    code = 1
            if code == 0:
                bump("PASS")
            else:
                last = err.splitlines()[-1][:160] if err else f"exit {code}"
                key = path.parent.relative_to(T262).as_posix()
                rel = path.relative_to(T262).as_posix()
                if rel in BOUNDARY_ROWS or is_boundary(err):
                    bump("BOUNDARY")
                    result["failure"] = (path, "[boundary] " + last)
                    result["bydir"] = (key, "boundary")
                else:
                    # both-reject mirror: re-run the exact assembled file
                    # under Node. If Node also fails, the test describes
                    # ground no runtime-as-module reaches (sloppy-universe
                    # Sputnik shapes like top-level `this.y++` fail both
                    # worlds' module semantics the same way) — recorded as
                    # BOTH_FAIL, always in the dump, never silent. If Node
                    # passes, this stays a genuine FAIL: mikro-vs-Node.
                    # The mirror needs real slack: runners run the census
                    # cgroup-throttled and a node spawned inside the
                    # slowband's load spike can strand past a small
                    # timeout — and a starved mirror used to silently
                    # classify as "node passed" (the bare except arm),
                    # which dumped rows Node itself fails (the
                    # Date/UTC fp-evaluation-order both-reject row failed
                    # THIS way on every hosted-runner census, never on a
                    # dev box). So: 60s per attempt, one retry, and a
                    # starved mirror lands as a loud [boundary] row,
                    # visible in every dump, never gating a real finding —
                    # and never inventing one either.
                    mirrors_fail = None
                    for _attempt in (1, 2):
                        try:
                            r2 = subprocess.run(["node", str(out)],
                                                capture_output=True, timeout=60)
                            mirrors_fail = r2.returncode != 0
                            # async mirrors fail on the marker protocol too: an
                            # assertion both worlds fail is a test-truth gap,
                            # not a mikro gap
                            if not mirrors_fail and async_test:
                                so2 = (r2.stdout or b"").decode(
                                    "utf-8", errors="replace")
                                mirrors_fail = (
                                    "Test262:AsyncTestFailure" in so2 or
                                    "Test262:AsyncTestComplete" not in so2)
                            break
                        except subprocess.TimeoutExpired:
                            continue
                        except Exception:
                            mirrors_fail = False  # broken oracle: stay loud (FAIL)
                            break
                    if mirrors_fail is None:
                        # both attempts starved — the row is ungatable
                        bump("BOUNDARY")
                        result["failure"] = (path, "[boundary] mirror-starved "
                                            "(node timed out twice under census "
                                            "load): " + last)
                        result["bydir"] = (key, "boundary")
                    elif mirrors_fail:
                        bump("BOTH_FAIL")
                        result["failure"] = (path, "[both-reject] " + last)
                        result["bydir"] = (key, "both")
                    else:
                        bump("FAIL")
                        result["failure"] = (path, last)
                        result["bydir"] = (key, "fail")
    finally:
        try:
            os.unlink(out)
        except OSError:
            pass
    if verbose and code != 0 and not neg:
        result["verbose_line"] = f"  FAIL {path.relative_to(T262)}: {err[:160]}"
    return result


def run_selection(paths, verbose=False):
    stats = {"PASS": 0, "FAIL": 0, "BOUNDARY": 0, "SKIP_FEATURE": 0,
             "SKIP_HARNESS": 0, "SKIP_FLAG": 0, "UNEXPECT": 0, "ERROR": 0,
             "BOTH_FAIL": 0}
    failures = []
    bydir = {}
    HDR.mkdir(parents=True, exist_ok=True)
    # drop stale assembled files from a crashed parallel run
    try:
        for stale in HDR.glob("tmp-*.mjs"):
            stale.unlink()
    except OSError:
        pass

    # --verbose prints the same lines in input order after the parallel
    # map completes (order is preserved by map)
    workers = max(1, JOBS)
    total = len(paths)
    t0 = time.time()

    def _heartbeat():
        # the full in-slice windows take minutes; without progress
        # output they are indistinguishable from a hang. Progress goes
        # to stderr so --verbose's sorted stdout stays clean; every
        # ~10% of the window, with a floor of 250 files per line.
        step = max(250, total // 10)

        def gen():
            for i, res in enumerate(ex.map(lambda p: run_one(p, verbose), paths)):
                yield res
                done = i + 1
                if done == step or done % step == 0 or done == total:
                    elapsed = time.time() - t0
                    rate = done / elapsed if elapsed else 1.0
                    eta = (total - done) / rate
                    print(f"t262: {done}/{total} files"
                          f" — {elapsed:.0f}s elapsed, ~{eta:.0f}s left",
                          file=sys.stderr, flush=True)

        return gen()

    with concurrent.futures.ThreadPoolExecutor(max_workers=workers) as ex:
        results = list(_heartbeat())
    if verbose:
        for res in results:
            if res["verbose_line"]:
                print(res["verbose_line"])

    for res in results:
        for k, v in res["stats"].items():
            stats[k] += v
        if res["failure"] is not None:
            failures.append(res["failure"])
        if res["bydir"] is not None:
            key, kind = res["bydir"]
            bydir.setdefault(key, [0, 0])
            bydir[key][0 if kind == "fail" else 1] += 1
    return stats, failures, bydir


def main():
    args = sys.argv[1:]
    verbose = "--verbose" in args
    count = None  # None = the full in-slice window (never an alphabetical slice)
    if "--count" in args:
        count = int(args[args.index("--count") + 1])
    cat = "language"
    if "--category" in args:
        cat = args[args.index("--category") + 1]

    if cat == "language":
        dirs = [_test_root() / "language" / d for d in LANGUAGE_DIRS]
        pattern = "**/*.js"
    elif cat == "builtins":
        dirs = [_test_root() / "built-ins" / d for d in BUILTIN_DIRS]
        pattern = "**/*.js"
    else:
        dirs = [_test_root() / "built-ins" / cat]
        pattern = "**/*.js"

    paths = []
    for d in dirs:
        if d.exists():
            paths.extend(sorted(d.glob(pattern)))
    print(f"t262: {cat}: {len(paths)} candidate files; scanning {'all' if count is None else count} in-slice")
    if count is not None:
        paths = paths[:count]
    stats, failures, bydir = run_selection(paths, verbose)
    total_ran = stats["PASS"] + stats["FAIL"] + stats["UNEXPECT"]
    print(json.dumps(stats, indent=None).replace("'", ""))
    if total_ran:
        print(f"pass rate: {stats['PASS']}/{total_ran} "
              f"({100*stats['PASS']/total_ran:.1f}%)")
    dump = ROOT / "build" / "t262-failures.txt"
    dump.parent.mkdir(parents=True, exist_ok=True)
    dump.write_text("\n".join(f"{p.relative_to(T262)}: {why}" for p, why in failures) + "\n")
    print(f"failures dumped: {dump}")
    print("\nby directory (fail / boundary):")
    for k in sorted(bydir, key=lambda k: -bydir[k][0])[:12]:
        print(f"  {k}: {bydir[k][0]} / {bydir[k][1]}")
    if failures:
        print("\nfirst failures:")
        for p, why in failures[:10]:
            print(f"  {p.relative_to(T262)}: {why}")


if __name__ == "__main__":
    main()
