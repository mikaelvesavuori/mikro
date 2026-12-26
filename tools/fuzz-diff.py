#!/usr/bin/env python3
"""fuzz-diff — the differential oracle .

Seeded, deterministic random programs inside the Mikro profile, run
under node and mikro, stdout byte-diffed. The hand-written corpus
samples the paths the author thought of; this samples the rest.

Generator stages 1 (synchronous universe) + 2 (async/microtask universe).
Every exclusion is a documented generator boundary, never an engine claim:

  in: literals (ints, nice-shape floats, escaped strings, template
  literals), the operator set (arithmetic/bitwise/shift/logical/
  relational/equality/nullish/comma), bounded control flow (for,
  for-of over arrays/strings/Map/Set/plain objects, labeled
  continue, try/catch via a caught() harness), functions (decls,
  arrows, closures, defaults, rest, spread-call-of-array), classes
  (fields, methods, getters, static, extends of a generated user
  base, super calls), sync generators driven to completion, safe
  string/array prototype methods, Map/Set shapes, JSON round-trips,
  number formatting (radix toString, toFixed, parseInt/parseFloat,
  Number(str)), regex literals from the   safe atom grammar
  (flags g/i/m/s/y, classes, greedy + lazy quantifiers, groups,
  captures, single-digit backrefs, lookahead; test/exec/match/
  replace/split), the caught-error name+message sites   made
  byte-true (null/undefined reads under operators in/set/callback),
  destructuring with defaults and rest, symbols, btoa/atob,
  encodeURIComponent.

  Generator   (the   species/carrier universe): plain-
  instance .constructor wires through Array/TypedArray slice/map/filter
  (default/undefined/null/kind-switch/named-function/getter-throw/
  non-constructor species), @@species own-accessor faces on Map/Set ctors,
  and the for-in + `in` laws over retargeted proto chains (own shadows
  proto, canonical-index proto keys are skipped for typed arrays, named
  proto keys enumerate, symbols ride the carrier wire).

  Generator   (async/microtask universe). in, additionally:
  async function decls with awaits of already-resolved promises,
  promise reaction chains (.then with derived values), Promise.all
  and Promise.race over resolved inputs, rejection delivered through
  .catch with identity strings, await of a rejected promise inside an
  async try/catch, thenables, async methods, interleaving markers with
  FIFO-stable output, defaults under await. out (still
  excluded): timers, Date, fetch/network, process.nextTick, unhandled
  rejections (the generator never emits a bare one), for-await and
  async generators (outside the out-of-profile profile), Promise.finally /
  .any / .allSettled (unprobed), top-level await (the scratch file's
  module/script semantics differ across engines).

  out (probed deviations the generator must never trip): identifiers
  or members called while non-callable — node prints the callee
  source expression, mikro the value's ToString (  family-2
  render law: needs call-op source constants); `new` on non-ctors;
  pattern-parameter throws; exec-result .index/.groups (array props
  tier); Math transcendentals (libm differs across engines and
  platforms); Date/random/timers; BigInt/eval/with; `__proto__`
  keys; the   out list above.

Both engines' uncaught-stderr formats differ by design (stacks);
with non-zero rc on both sides the differ compares the extracted
error identity (name: message) instead of raw stderr.

exit 0 = every seed byte-identical; 1 = divergences (program and
both transcripts saved under build/fuzz/); 2 = generator bug (loud,
never skipped).
"""
import argparse
import concurrent.futures
import os
import random
import re
import subprocess
import sys
from pathlib import Path

NICE_FLOATS = ["0.5", "1.25", "2.5", "7.5", "1024.5", "0.75", "3.125", "10.5"]
SAFE_WORDS = ["alpha", "beta", "Alpha", "MiXeD", "xy", "kilo", "slice", "x", ""]
ESCAPES = ["", "", "", "\\n", "\\t", "\\\\", '\\"', "\\u00e9", " "]
BINOPS = ["+", "-", "*", "%", "===", "!==", "==", "!=", "<", "<=", ">", ">=",
          "&&", "||", "??", "&", "|", "^", "<<", ">>", ">>>", ","]
UNOPS = ["-", "+", "!", "~", "void ", "typeof "]
REGEX_ATOMS = ["a", "b", "c", "x", "y", "0", "1", "2", "9", "-", "_"]


def gen_string(rng):
    body = ""
    for _ in range(rng.randint(1, 3)):
        body += rng.choice(SAFE_WORDS)
        body += rng.choice(ESCAPES)
    return '"' + (body or "z") + '"'


def gen_int(rng):
    return rng.choice(["0", "1", "2", "5", "7", "10", "12", "42", "64",
                       "97", "255", "-1", "-5", "1000", "65536"])


def gen_number(rng):
    return rng.choice(NICE_FLOATS) if rng.random() < 0.2 else gen_int(rng)


def gen_regex(rng):
    def atom():
        r = rng.random()
        if r < 0.4:
            return rng.choice(REGEX_ATOMS)
        if r < 0.6:
            # ordered class members only — out-of-order ranges ([y-0])
            # are node refusals whose message family micro deliberately
            # keeps boundary-classed (the generator stays inside
            # node's accepted set; the census owns the refusal texts)
            cs = sorted(rng.choice(REGEX_ATOMS)
                        for _ in range(rng.randint(1, 3)))
            return "[" + "".join(cs if rng.random() < 0.8
                                 else sorted(set(cs))) + "]"
        if r < 0.75:
            neg = [c for c in [rng.choice(REGEX_ATOMS)]
                   if c not in "0123456789" or rng.random() < 0.5]
            return "[^" + "".join(sorted(neg[:1])) + "]"
        return rng.choice([r"\d", r"\w", r"\s", r"\S"])

    def unit():
        u = atom()
        if rng.random() < 0.55:
            u += rng.choice(["*", "+", "?", "{2}", "{1,3}", "{2,}"])
            if rng.random() < 0.35:
                u += "?"
        return u

    def branch():
        return "".join(unit() for _ in range(rng.randint(1, 3)))

    body = branch()
    if rng.random() < 0.4:
        if rng.random() < 0.5:
            body = "(" + body + ")"
        else:
            body = "(" + branch() + "|" + branch() + ")"
    if rng.random() < 0.25 and "(" in body:
        body = body + rng.choice(["\\1", "x\\1"])
    if rng.random() < 0.15:
        body = rng.choice(["(?=" + branch() + ")",
                           "(?!" + branch() + ")"]) + body
    if rng.random() < 0.2:
        body = "^" + body
    if rng.random() < 0.2:
        body = body + "$"
    flags = rng.choice(["", "g", "i", "gi", "m", "s", "y", "gy", "ms", "isy"])
    return "/" + body + "/" + flags


class Gen:
    """one program per instance; every decision from rng(seed)"""

    def __init__(self, seed):
        self.rng = random.Random(seed)
        self.lines = []
        self.n = 0

    def fresh(self, hint):
        self.n += 1
        return f"{hint}{self.n}"

    # — atoms and expressions (depth-bounded)

    def atom(self):
        r = self.rng.random()
        if r < 0.4:
            return gen_number(self.rng)
        if r < 0.55:
            return gen_string(self.rng)
        if r < 0.65:
            return self.rng.choice(["true", "false"])
        if r < 0.78:
            return self.rng.choice(["undefined", "null"])
        if r < 0.9:
            items = ", ".join(self.atom() for _ in range(self.rng.randint(0, 4)))
            return f"[{items}]"
        pairs = []
        for i in range(self.rng.randint(0, 3)):
            k = self.rng.choice(["k", "z", "n", "id", "x", str(i)])
            pairs.append(f"{k}: {self.atom()}")
        return "{ " + ", ".join(pairs) + " }"

    def expr(self, d=0):
        if d >= 2:
            return self.atom()
        r = self.rng.random()
        if r < 0.3:
            return self.atom()
        if r < 0.5:
            a, b = self.expr(d + 1), self.expr(d + 1)
            op = self.rng.choice(BINOPS)
            if op == "**":
                a, b = self.rng.choice(["2", "3", "10"]), self.rng.choice(
                    ["0", "1", "2", "3", "10"])
            return f"({a} {op} {b})"
        if r < 0.58:
            op = self.rng.choice(UNOPS)
            child = self.expr(d + 1)
            # : "--"/"++" text collisions are node syntax errors
            # (prefix inc/dec over a literal — a static refusal mikro
            # words in its own boundary-classed text), never values;
            # parenthesize the child so the pair can never fuse
            if op in ("-", "+") and child.startswith(op):
                return f"{op}({child})"
            return f"({op}{child})"
        if r < 0.64:
            return "`p" + "re${" + self.expr(d + 1) + "}po" + "st`"
        if r < 0.7:
            return gen_regex(self.rng)
        return self.atom()

    # — sections (each appends whole-line statements to self.lines)

    def sec_arith(self):
        self.lines.append(f"LOG({self.expr()}, {self.expr()});")

    def sec_decl(self):
        v = self.fresh(self.rng.choice(["arr", "obj", "str", "num"]))
        self.lines.append(f"const {v} = {self.atom()};")
        # JSON.stringify prints the value — the raw-inspect channel stays
        # reserved for the corpus (out-of-profile wrap tier: containers
        # wider than console's 128-char breakLength render single-line in
        # mikro where node wraps with per-item lines and column alignment)
        self.lines.append(f"LOG(\"d\", JSON.stringify({v}));")

    def sec_string_method(self):
        s = gen_string(self.rng)
        w = gen_string(self.rng)
        m = self.rng.choice([
            f"slice({self.rng.randint(0, 4)}, {self.rng.randint(0, 6)})",
            f"substring({self.rng.randint(0, 4)}, {self.rng.randint(0, 6)})",
            f"indexOf({w})",
            f"includes({w})",
            f"startsWith({w})",
            f"endsWith({w})",
            f"repeat({self.rng.randint(0, 3)})",
            f"padStart({self.rng.randint(0, 8)}, {w})",
            f"padEnd({self.rng.randint(0, 8)}, {w})",
            f"split({w}).join(\"-\")",
            "toUpperCase()",
            "toLowerCase()",
            "trim()",
            f"concat({w})",
        ])
        self.lines.append(f"LOG(\"sm\", ({s}).{m});")

    def sec_array_method(self):
        items = ", ".join(self.atom() for _ in range(self.rng.randint(1, 4)))
        m = self.rng.choice([
            f"join({gen_string(self.rng)})",
            f"slice({self.rng.randint(0, 3)}, {self.rng.randint(0, 5)})",
            f"concat([{self.rng.randint(0, 9)}])",
            f"indexOf({gen_number(self.rng)})",
            f"includes({gen_number(self.rng)})",
        ])
        self.lines.append(f"LOG(\"am\", [{items}].{m});")

    def sec_higher_order(self):
        items = ", ".join(gen_number(self.rng) for _ in range(self.rng.randint(1, 3)))
        pick = self.rng.choice(["map", "filter", "reduce", "some", "every", "forEach"])
        v = self.fresh("ho")
        if pick == "reduce":
            self.lines.append(
                f"const {v} = [{items}].reduce((p, x) => p + \":\" + String(x), \"R\");")
        elif pick == "forEach":
            self.lines.append(
                f"const {v} = []; [{items}].forEach((x, i) => {v}.push(i + \"=\" + x));")
        elif pick == "map":
            self.lines.append(f"const {v} = [{items}].map((x) => x * 2);")
        elif pick == "filter":
            self.lines.append(f"const {v} = [{items}].filter((x) => x >= 2);")
        else:
            jsbool = "true" if pick == "some" else "false"
            self.lines.append(f"const {v} = [{items}].{pick}((x) => {jsbool});")
        self.lines.append(f"LOG(\"ho\", JSON.stringify({v}));")

    def sec_flow(self):
        v = self.fresh("fl")
        n = self.rng.randint(1, 4)
        k = self.rng.randint(0, 3)
        self.lines.append(f"let s{v} = \"\";")
        self.lines.append(
            f"for (let i = 0; i < {n}; i++) {{ "
            f"if (i === {k}) {{ s{v} += \"b\"; continue; }} "
            f"s{v} += i; }}")
        self.lines.append(f"LOG(\"flow\", s{v});")

    def sec_of(self):
        src = self.rng.choice([
            "[" + ", ".join(self.atom() for _ in range(3)) + "]",
            gen_string(self.rng),
            "new Set([\"u\", \"v\", \"u\"])",
            "new Map([[1, \"one\"], [2, \"two\"]])",
        ])
        v = self.fresh("of")
        self.lines.append(f"const {v} = [];")
        self.lines.append(f"for (const x of {src}) {{ {v}.push(x); }}")
        self.lines.append(f"LOG(\"of\", JSON.stringify({v}));")

    def sec_forin(self):
        v = self.fresh("in")
        self.lines.append(
            f"const {v} = {{ alpha: 1, beta: 2, \"1\": 3 }}; {v}.gone = 4; delete {v}.gone;")
        self.lines.append(
            f"LOG(\"forin\", Object.keys({v}).join(\":\"), {v}.alpha, "
            f"\"beta\" in {v}, \"gone\" in {v}, {v}[\"1\"]);")

    def sec_switch(self):
        v = self.fresh("sw")
        self.lines.append(f"const {v} = {gen_int(self.rng)};")
        self.lines.append(f"let e{v} = \"\";")
        self.lines.append(
            f"switch ({v} % 3) {{ case 0: e{v} = \"z\"; break; "
            f"case 1: e{v} = \"o\"; break; default: e{v} = \"t\"; }}")
        self.lines.append(f"LOG(\"sw\", e{v}, {v} % 3);")

    def sec_try(self):
        site = self.rng.choice([
            "null.x", "undefined.k", "null.a.b",
            "\"k\" in 5", "Object.keys(null)", "[1].map(5)",
        ])
        label = self.fresh("try")
        self.lines.append(f"const {label} = caught(() => {site});")
        self.lines.append(f"LOG(\"try\", {label});")

    def sec_traps(self):
        self.lines.append(
            "LOG(\"traps\", caught(() => null.q), caught(() => (void 0).q), "
            "caught(() => { null[Symbol(\"z\")]; }), "
            "caught(() => { null.w = 1; }), caught(() => [1, 2].map(\"s\")));")

    def sec_fn(self):
        f = self.fresh("fn")
        params = []
        for i in range(self.rng.randint(0, 2)):
            default = self.atom() if self.rng.random() < 0.5 else ""
            params.append(f"p{i}" + (" = " + default if default else ""))
        if self.rng.random() < 0.3:
            params.append("...rest")
        bodies = [f"return {self.atom()};"]
        if params and params[0].startswith("p0"):
            bodies.append("return (typeof p0 === \"undefined\") ? \"nd\" : p0;")
        if any(p.startswith("...rest") for p in params):
            bodies.append("return rest.length + \"r\";")
        if len(params) >= 2 and params[1].startswith("p1"):
            bodies.append("return p0 + \"-\" + p1;")
        body = self.rng.choice(bodies)
        self.lines.append(f"function {f}({', '.join(params)}) {{ {body} }}")
        args = ", ".join(self.atom() for _ in range(self.rng.randint(0, 3)))
        self.lines.append(f"LOG(\"fn\", {f}({args}));")

    def sec_spread_call(self):
        f = self.fresh("sp")
        self.lines.append(f"function {f}(...xs) {{ return xs.join(\"+\"); }}")
        self.lines.append(f"const base{f} = [{gen_number(self.rng)}, {gen_number(self.rng)}];")
        self.lines.append(f"LOG(\"spread\", {f}(...base{f}, {gen_number(self.rng)}));")

    def sec_closures(self):
        v = self.fresh("cl")
        self.lines.append(f"const {v} = [];")
        self.lines.append(f"for (let i = 0; i < 2; i++) {v}.push(() => i);")
        self.lines.append(f"for (var j = 0; j < 2; j++) {v}.push(() => j);")
        self.lines.append(f"LOG(\"closures\", {v}[0](), {v}[1](), {v}[2](), {v}[3]());")

    def sec_class(self):
        b = self.fresh("B") if self.rng.random() < 0.5 else None
        c = self.fresh("C")
        if b:
            self.lines.append(
                f"class {b} {{ constructor() {{ this.tag = \"base\"; }} "
                f"describe() {{ return \"B:\" + this.tag; }} }}")
        extends = f" extends {b}" if b else ""
        sup = "super(); " if b else ""
        desc = (f"{b}.prototype.describe.call(this) + \"+\" + this.field"
                if b else "this.field")
        self.lines.append(
            f"class {c}{extends} {{"
            f" field = {self.atom()};"
            f" constructor() {{ {sup}this.tag = {gen_string(self.rng)}; }}"
            f" get tag2() {{ return this.tag + \"!\"; }}"
            f" describe() {{ return {desc}; }}"
            f" static iso() {{ return \"static-ok\"; }}"
            f"}}")
        inst = self.fresh("i")
        self.lines.append(f"const {inst} = new {c}();")
        instanceof = f", {inst} instanceof {b}" if b else ""
        self.lines.append(
            f"LOG(\"class\", {inst}.describe(), {inst}.tag2, {c}.iso(), "
            f"{inst} instanceof {c}{instanceof});")

    def sec_generator(self):
        body = " ".join(f"yield {gen_int(self.rng)};" for _ in range(self.rng.randint(1, 3)))
        decl = self.fresh("gn")
        self.lines.append(f"function* {decl}() {{ {body} return \"gnd\"; }}")
        f = self.fresh("gx")
        self.lines.append(f"const {f} = {decl}();")
        self.lines.append(f"const got{f} = []; let ret{f};")
        self.lines.append(
            f"while (true) {{ const r = {f}.next(); "
            f"if (r.done) {{ ret{f} = r.value; break; }} got{f}.push(r.value); }}")
        self.lines.append(f"LOG(\"gen\", got{f}.join(\",\"), ret{f});")

    # — the async/microtask universe (bounded, FIFO-stable)

    def sec_async_fn(self):
        f = self.fresh("afn")
        n = self.rng.randint(1, 3)
        self.lines.append(
            f"async function {f}() {{ for (let i = 0; i < {n}; i++) "
            f"{{ await Promise.resolve(i); LOG(\"afn\", i); }} return \"{f}d\"; }}")
        self.lines.append(f"{f}().then(v => LOG(\"afd\", v));")

    def sec_promise_chain(self):
        k = self.atom()
        self.lines.append(
            f"Promise.resolve({gen_int(self.rng)}).then(v => v * 2) "
            f".then(v => v + 1).then(v => v % 97).then(v => LOG(\"chain\", v, {k}));")

    def sec_promise_all(self):
        a, b, c = (self.atom() for _ in range(3))
        self.lines.append(
            f"Promise.all([Promise.resolve({a}), Promise.resolve({b}), "
            f"Promise.resolve({c})]).then(v => LOG(\"pall\", v.join(\",\")));")

    def sec_promise_race(self):
        a = self.fresh("rc")
        self.lines.append(
            f"const {a} = Promise.race([Promise.resolve(\"{self.fresh('w')}\"), "
            f"Promise.resolve(\"{self.fresh('w')}\")]);")
        self.lines.append(f"{a}.then(v => LOG(\"race\", v));")

    def sec_await_order(self):
        v = self.fresh("ord")
        self.lines.append(f"const {v} = [];")
        self.lines.append(
            f"async function {v}mark(tag) {{ {v}.push(tag + \"-s\"); "
            f"await Promise.resolve(); {v}.push(tag + \"-e\"); }}")
        self.lines.append(f"{v}mark(\"x\"); {v}mark(\"y\");")
        self.lines.append(
            f"Promise.resolve().then(() => LOG(\"ord\", {v}.join(\"|\")));")

    def sec_async_class(self):
        c = self.fresh("acl")
        self.lines.append(
            f"class {c} {{ constructor() {{ this.tag = \"{self.fresh('t')}\"; }} "
            f"async fetchTag() {{ await Promise.resolve(); return this.tag; }} }}")
        o = self.fresh("ao")
        self.lines.append(f"const {o} = new {c}();")
        self.lines.append(f"{o}.fetchTag().then(v => LOG(\"acl\", v));")

    def sec_promise_reject_caught(self):
        self.lines.append(
            f"Promise.reject(new TypeError(\"boom{self.fresh('e')}\"))"
            f".catch(e => LOG(\"rej\", e.constructor.name, e.message));")

    def sec_await_throw(self):
        f = self.fresh("awt")
        self.lines.append(
            f"async function {f}() {{ try {{ await Promise.reject("
            f"new RangeError(\"ra{self.fresh('e')}\")); }} "
            f"catch (e) {{ LOG(\"awt\", e.constructor.name, e.message); }} "
            f"return \"{f}d\"; }}")
        self.lines.append(f"{f}().then(v => LOG(\"awtd\", v));")

    def sec_thenable(self):
        f = self.fresh("thn")
        self.lines.append(
            f"const {f} = {{ then(res) {{ res({gen_int(self.rng)}); }} }};")
        self.lines.append(
            f"async function {f}run() {{ LOG(\"thenable\", await {f}); }}")
        self.lines.append(f"{f}run();")

    def sec_iterable(self):
        v = self.fresh("it")
        self.lines.append(
            f"const {v} = {{ [Symbol.iterator]() {{ "
            f"let k = 0; return {{ next() {{ k += 1; "
            f"return k <= 3 ? {{ value: k * {gen_int(self.rng)}, done: false }} "
            f": {{ value: \"itd\", done: true }}; }} }}; }} }};")
        self.lines.append(f"const out{v} = [];")
        self.lines.append(f"for (const x of {v}) out{v}.push(x);")
        self.lines.append(f"LOG(\"iter\", JSON.stringify(out{v}), JSON.stringify([...{v}]));")

    def sec_destructure(self):
        v = self.fresh("ds")
        a0 = self.atom()
        a1 = self.atom()
        a2 = self.atom()
        self.lines.append(
            f"const {{ dk{v} = {a0}, ...kk{v} }} = {{ k2: 7 }};")
        self.lines.append(
            f"const [e0{v} = {a1}, , e2{v}] = [{a2}, 9, {a2}];")
        self.lines.append(f"LOG(\"dstr\", dk{v}, JSON.stringify(kk{v}), e0{v}, e2{v});")

    def sec_mapset(self):
        mp = self.fresh("mp")
        st = self.fresh("st")
        self.lines.append(
            f"const {mp} = new Map([[\"a\", 1], [2, \"two\"]]); "
            f"{mp}.set(2, \"TWO\"); {mp}.delete(\"a\");")
        self.lines.append(f"const {st} = new Set([1, \"1\", 1]); {st}.add(2); {st}.delete(2);")
        self.lines.append(
            f"LOG(\"map\", {mp}.size, JSON.stringify([...{mp}]), ({mp}.get(2) || \"mi\"), "
            f"{st}.size, {st}.has(1), {st}.has(\"1\"), JSON.stringify([...{st}.keys()]));")

    def sec_json(self):
        v = self.fresh("js")
        self.lines.append(f"const {v} = {self.atom()};")
        self.lines.append(
            f"LOG(\"json\", JSON.stringify({v}), "
            f"JSON.stringify(JSON.parse(JSON.stringify({v}))));")

    def sec_fmt(self):
        num = self.rng.choice(["5", "255", "37", "-7", "1024"])
        floats = self.rng.choice(["0.5", "2.25", "-3.125", "7.5"])
        self.lines.append(
            f"LOG(\"fmt\", ({num}).toString({self.rng.choice([2, 8, 16, 36])}), "
            f"({floats}).toFixed({self.rng.randint(0, 3)}), "
            f"parseInt({gen_string(self.rng)}, {self.rng.choice([10, 16])}), "
            f"parseFloat(\"{self.rng.choice(['1.5', '7e2', '.25', '0.0625'])}\"), "
            f"Number({gen_string(self.rng)}));")

    def sec_regex(self):
        rx = gen_regex(self.rng)
        s = self.rng.choice([
            '"ab c 9 xy"', '"alpha beta 1_two  a"', '"9 99 999"',
            '"abab"', '"AAA bbb AAA"', '""', '"a b\\nc"',
        ])
        op = self.rng.random()
        if op < 0.35:
            self.lines.append(f"LOG(\"rx\", ({rx}).test({s}));")
        elif op < 0.6:
            v = self.fresh("ex")
            self.lines.append(f"const {v} = ({rx}).exec({s}); LOG(\"rx\", JSON.stringify({v}));")
        elif op < 0.8:
            v = self.fresh("mg")
            self.lines.append(f"const {v} = String({s}).match({rx}); LOG(\"rx\", JSON.stringify({v}));")
        else:
            # replace-only: the split-with-regex arm is out-of-profile out of the
            # grammar — node's split tier emits boundaries and
            # captures for zero-width separators (/()/, /(\w*)\1/), a
            # deep V8 q-walk law mikro's split doesn't implement yet;
            # the split corpus rows pin the shapes that do hold
            self.lines.append(
                f"LOG(\"rx\", JSON.stringify(String({s}).split(/ [,x]|b{{2}}|9 /)), "
                f"String({s}).replace({rx}, \"<$&$1x>\"));")

    def sec_lastindex(self):
        v = self.fresh("li")
        self.lines.append(
            f"const {v} = /a[bc]/g; {v}.lastIndex = 2;"
            f"const a{v} = {v}.exec(\"xxabcab\"); const b{v} = {v}.exec(\"xxabcab\"); "
            f"if (a{v} && b{v} && a{v}[0] === \"ab\") LOG(\"li\", a{v}[0], b{v}[0], {v}.lastIndex); "
            f"else LOG(\"li\", \"miss\", {v}.lastIndex);")

    def sec_ops(self):
        a, b = self.rng.choice(["1", "0", "5", "7"]), self.rng.choice(["2", "0", "3"])
        self.lines.append(
            f"LOG(\"ops\", {a} & {b}, {a} | {b}, {a} ^ {b}, {a} << {b}, "
            f"{b} >> {a}, {b} >>> {a}, {a} < {b}, {a} == {b}, {a} === {a});")

    def sec_typeof(self):
        self.lines.append(
            "LOG(\"typeof\", typeof 1, typeof \"s\", typeof true, "
            "typeof undefined, typeof null, typeof [1], typeof {}, "
            "typeof function() {});")  # class/named-fn operands out-of-profile

    def sec_symbols(self):
        s1 = self.fresh("sy")
        s2 = self.fresh("sy")
        s3 = self.fresh("sy")
        ob = self.fresh("ob")
        self.lines.append(
            f"const {s1} = Symbol(\"d\"); const {s2} = Symbol.for(\"g\"); "
            f"const {s3} = Symbol.for(\"g\"); const {ob} = {{}}; "
            f"{ob}[{s1}] = \"i\"; {ob}[{s2}] = \"r\"; "
            f"LOG(\"sym\", {s1}.description, {s2} === {s3}, {ob}[{s1}], {ob}[{s2}], "
            f"Object.getOwnPropertySymbols({ob}).length);")

    def sec_codec(self):
        v = self.fresh("cd")
        self.lines.append(
            f'const {v} = "mikro " + String.fromCharCode(65, 66, 43); '
            f'LOG("codec", btoa({v}), atob(btoa({v})), '
            f"encodeURIComponent({v}), decodeURIComponent(encodeURIComponent({v})));")

    # — the species/carrier universe (machinery —
    # plain-instance .constructor wires, @@species identity, the for-in
    # and read laws over retargeted chains). Output is observed values
    # only; engine-internal TypeError faces are printed via
    # e.constructor.name (message text is out-of-profile out of the grammar).

    def sec_species_arr(self):
        v = self.fresh("sa")
        n = self.rng.randint(0, 6)
        items = ", ".join(str(self.rng.randint(0, 20)) for _ in range(n))
        wire = self.rng.choice(["undefined", "null", "Array", "Int16Array",
                                "fn", "getter", "ctor42"])
        self.lines.append(f"const {v} = [{items}];")
        if wire == "fn":
            out = self.fresh("so")
            self.lines.append(
                f"const {out} = new Int16Array(4);"
                f"{v}.constructor = {{ [Symbol.species]: function S(len) {{ {out}.tag = len; return {out}; }} }};"
                f"const r{v} = {v}.slice(0, 2);"
                f"LOG(\"sar\", r{v} === {out}, {out}.tag, r{v}.length);")
        elif wire == "getter":
            self.lines.append(
                f"{v}.constructor = {{ get [Symbol.species]() {{ throw new RangeError(\"species boom\"); }} }};"
                f"try {{ const r{v} = {v}.slice(0, 2); LOG(\"sar\", \"ok\", r{v}.length); }}"
                f" catch (e) {{ LOG(\"sar\", \"throw\", e.constructor.name); }}")
        elif wire == "Int16Array":
            self.lines.append(
                f"{v}.constructor = {{ [Symbol.species]: Int16Array }};"
                f"const r{v} = {v}.slice(0, 3);"
                f"LOG(\"sar\", r{v}.constructor === Int16Array, JSON.stringify(Array.from(r{v})), r{v}.length);")
        elif wire == "ctor42":
            self.lines.append(
                f"{v}.constructor = {{ [Symbol.species]: 42 }};"
                f"try {{ const r{v} = {v}.slice(0, 2); LOG(\"sar\", \"ok\", r{v}.length); }}"
                f" catch (e) {{ LOG(\"sar\", \"throw\", e.constructor.name); }}")
        else:
            self.lines.append(
                f"{v}.constructor = {{ [Symbol.species]: {wire} }};"
                f"const r{v} = {v}.slice(0, 3);"
                f"LOG(\"sar\", r{v}.constructor === Array, JSON.stringify(r{v}), r{v}.length);")

    def sec_species_ta(self):
        v = self.fresh("st")
        n = self.rng.randint(0, 6)
        items = ", ".join(str(self.rng.randint(0, 200)) for _ in range(n))
        kind = self.rng.choice(["Uint8Array", "Int16Array", "Float64Array", "Uint16Array"])
        wire = self.rng.choice(["undefined", "Int8Array", "Uint16Array", "fn", "kind"])
        self.lines.append(f"const {v} = new {kind}([{items}]);")
        if wire == "fn":
            out = self.fresh("so")
            self.lines.append(
                f"const {out} = new Float64Array(3);"
                f"{v}.constructor = {{ [Symbol.species]: function S(len) {{ {out}.len = len; return {out}; }} }};"
                f"const r{v} = {v}.filter(x => x > 4);"
                f"LOG(\"sta\", r{v} === {out}, {out}.len, r{v}.length);")
        elif wire == "kind":
            self.lines.append(
                f"{v}.constructor = {{ [Symbol.species]: {kind} }};"
                f"const r{v} = {v}.filter(x => x >= 0);"
                f"LOG(\"sta\", r{v}.constructor === {kind}, r{v}.length);")
        else:
            self.lines.append(
                f"{v}.constructor = {{ [Symbol.species]: {wire} }};"
                f"const r{v} = {v}.filter(x => x >= 0);"
                f"LOG(\"sta\", r{v}.constructor === Int8Array || r{v}.constructor === Uint16Array, r{v}.length, r{v}.reduce((s, x) => s + x, 0));")

    def sec_carrier_forin(self):
        a = self.fresh("ca")
        t = self.fresh("ct")
        m = self.fresh("cm")
        ka = self.fresh("ka")
        kt = self.fresh("kt")
        km = self.fresh("km")
        self.lines.append(
            f"const {a} = [1, 2]; Object.setPrototypeOf({a}, {{0: \"p0\", extra: \"e\"}});"
            f"const {ka} = []; for (const k in {a}) {ka}.push(k); LOG(\"cf\", {ka}.join(\":\"));")
        self.lines.append(
            f"const {t} = new Uint8Array([7, 8]); Object.setPrototypeOf({t}, {{0: \"p0\", 5: \"p5\", extra: \"e\"}});"
            f"const {kt} = []; for (const k in {t}) {kt}.push(k); LOG(\"cf\", {kt}.join(\":\"));")
        self.lines.append(
            f"const {m} = new Map(); Object.setPrototypeOf({m}, {{tagged: \"t\", 0: \"z\"}});"
            f"const {km} = []; for (const k in {m}) {km}.push(k); LOG(\"cf\", {km}.join(\":\"), {m}[0]);")

    def sec_carrier_in(self):
        a = self.fresh("ia")
        t = self.fresh("it")
        m = self.fresh("im")
        self.lines.append(
            f"const {a} = [1, 2]; Object.setPrototypeOf({a}, {{tagged: \"t\"}});"
            f"const {t} = new Uint8Array([7, 8]); Object.setPrototypeOf({t}, {{tagged: \"t\"}});"
            f"const {m} = new Map(); Object.setPrototypeOf({m}, {{tagged: \"t\"}});"
            f"LOG(\"cin\", (\"tagged\" in {a}), (\"tagged\" in {t}), (\"tagged\" in {m}),"
            f" (0 in {a}), (0 in {t}), (99 in {t}), (\"zzz\" in {m}));")

    def sec_species_mapset(self):
        # species on the containers through a retargeted instance ctor —
        # Set/Map slice-like ops don't exist; pin the @@species faces
        # (own accessor, this-valued) instead, which are the
        # node-observable half of the container species story
        v = self.fresh("ms")
        self.lines.append(
            f"const {v} = new Map(); const {v}s = {v}.constructor;"
            f"LOG(\"cms\", typeof {v}s[Symbol.species], {v}s[Symbol.species] === {v}s);")
        self.lines.append(
            f"const {v}2 = new Set(); const {v}2s = {v}2.constructor;"
            f"LOG(\"cms\", typeof {v}2s[Symbol.species], {v}2s[Symbol.species] === {v}2s);")


    SECTIONS = None


Gen.SECTIONS = [
    (Gen.sec_arith, 6), (Gen.sec_decl, 2), (Gen.sec_string_method, 4),
    (Gen.sec_array_method, 3), (Gen.sec_higher_order, 3), (Gen.sec_flow, 3),
    (Gen.sec_of, 2), (Gen.sec_forin, 1), (Gen.sec_switch, 2),
    (Gen.sec_try, 3), (Gen.sec_traps, 2), (Gen.sec_fn, 3),
    (Gen.sec_spread_call, 2), (Gen.sec_closures, 2), (Gen.sec_class, 2),
    (Gen.sec_generator, 2), (Gen.sec_iterable, 2), (Gen.sec_destructure, 2),
    (Gen.sec_mapset, 2), (Gen.sec_json, 2), (Gen.sec_fmt, 2),
    (Gen.sec_regex, 5), (Gen.sec_lastindex, 1), (Gen.sec_ops, 2),
    (Gen.sec_typeof, 1), (Gen.sec_symbols, 1), (Gen.sec_codec, 1),
    (Gen.sec_async_fn, 2), (Gen.sec_promise_chain, 2),
    (Gen.sec_promise_all, 1), (Gen.sec_promise_race, 1),
    (Gen.sec_await_order, 2), (Gen.sec_async_class, 1),
    (Gen.sec_promise_reject_caught, 1), (Gen.sec_await_throw, 2),
    (Gen.sec_thenable, 1),
    (Gen.sec_species_arr, 2), (Gen.sec_species_ta, 2),
    (Gen.sec_carrier_forin, 1), (Gen.sec_carrier_in, 1),
    (Gen.sec_species_mapset, 1),
]

HEADER = (
    # wrap guard, applied at the source: the out-of-profile tier is
    # node's multi-line/aligned rendering of containers wider than the
    # 128-char breakLength — the raw-inspect channel is reserved for
    # the corpus, so generated programs print containers through
    # JSON.stringify (functions and errors stay raw: node renders both
    # short and stable there).
    "const LOG = (...xs) => console.log(...xs.map(\n"
    "  (x) => (typeof x === \"object\" && x !== null) ? JSON.stringify(x) : x));\n"
    "const caught = (f) => { try { return f(); } "
    'catch (e) { return "<" + e.constructor.name + "|" + e.message + ">"; } };\n'
)


def build_program(seed):
    g = Gen(seed)
    picks = g.rng.choices(
        [fn for fn, _ in Gen.SECTIONS],
        weights=[w for _, w in Gen.SECTIONS],
        k=g.rng.randint(8, 16))
    for sec in picks:
        sec(g)
    return HEADER + "\n".join(g.lines) + "\n"


ERR_ID = re.compile(rb"^(?:mikro: )?(?:\d+: )?([A-Za-z]+(?:Error|Exception)): (.*)$",
                    re.MULTILINE)


def run(engine, path, timeout):
    try:
        p = subprocess.run([engine, str(path)], capture_output=True,
                           timeout=timeout)
        return p.returncode, p.stdout, p.stderr
    except subprocess.TimeoutExpired:
        return None, b"", b"__TIMEOUT__"


def identity(stderr):
    m = ERR_ID.search(stderr)
    return (m.group(1), m.group(2)) if m else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--start", type=int, default=1)
    ap.add_argument("--count", type=int, default=200)
    ap.add_argument("--node", default="node")
    ap.add_argument("--mikro", default="build/mikro")
    ap.add_argument("--timeout", type=float, default=5.0)
    ap.add_argument("--jobs", type=int, default=0,
                    help="parallel engine invocations (0 = all cores; "
                         "env MIKRO_FUZZ_JOBS wins)")
    args = ap.parse_args()

    outdir = Path("build/fuzz")
    outdir.mkdir(parents=True, exist_ok=True)
    jobs = int(os.environ.get("MIKRO_FUZZ_JOBS") or
               getattr(args, "jobs", 0) or os.cpu_count() or 4)
    scratch = Path("build/fuzz-run.mjs")  # serial seed path (jobs == 1 keeps it)

    def one(seed):
        """worker: build, write its own scratch (parallel-safe), run both
        engines, return the verdict record — printing stays in the main
        thread so output order is the seed order, always"""
        try:
            text = build_program(seed)
        except Exception as e:
            return (seed, None, ("generator", f"{type(e).__name__}: {e}"),
                    None)
        path = Path(f"build/fuzz-run-{seed}.mjs") if jobs != 1 else scratch
        path.write_text(text, encoding="utf-8")
        rc_n, out_n, err_n = run(args.node, path, args.timeout)
        rc_m, out_m, err_m = run(args.mikro, path, args.timeout)
        if jobs != 1:
            path.unlink(missing_ok=True)
        return (seed, text, ("engines", (rc_n, rc_m, out_n, out_m, err_n, err_m)),
                None)

    results = [None] * args.count
    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as pool:
        futures = {pool.submit(one, s): i
                   for i, s in enumerate(range(args.start, args.start + args.count))}
        for fut in concurrent.futures.as_completed(futures):
            i = futures[fut]
            results[i] = fut.result()

    bad = 0
    harness = 0
    for seed, text, kind, _ in results:
        if kind is None or kind[0] == "generator":
            harness += 1
            print(f"seed {seed}: GENERATOR FAILURE {kind[1]}")
            continue
        (rc_n, rc_m, out_n, out_m, err_n, err_m) = kind[1]
        why = None
        if rc_n is None or rc_m is None:
            why = f"TIMEOUT (node rc={rc_n}, mikro rc={rc_m})"
        elif rc_n != rc_m:
            why = f"EXIT CODE node={rc_n} mikro={rc_m}"
        elif out_n != out_m:
            why = "STDOUT DIVERGES"
        elif rc_n != 0 and identity(err_n) != identity(err_m):
            why = (f"ERROR IDENTITY node={identity(err_n)} "
                   f"mikro={identity(err_m)}")
        if why:
            bad += 1
            print(f"seed {seed}: {why}")
            base = outdir / f"fail-{seed}"
            base.with_suffix(".mjs").write_text(text, encoding="utf-8")
            base.with_suffix(".node").write_bytes(
                b"rc=%r\n%s\n--stderr--\n%s" % (rc_n, out_n, err_n))
            base.with_suffix(".mikro").write_bytes(
                b"rc=%r\n%s\n--stderr--\n%s" % (rc_m, out_m, err_m))
    if harness:
        print(f"fuzz: {harness} generator failures — fix the harness (exit 2)")
        return 2
    if bad:
        print(f"fuzz: {bad} divergence(s) over {args.count} seeds "
              f"(transcripts in build/fuzz/)")
        return 1
    print(f"fuzz: {args.count} seeds byte-identical")
    return 0


if __name__ == "__main__":
    sys.exit(main())
