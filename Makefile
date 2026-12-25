# mikro — build
#
# C11, one Makefile, one binary. No build-time fetches, ever.
# The `static` target is for Linux (Alpine/musl): `make static` with
# musl-gcc on path produces the single-file artifact we ship.

CC      ?= cc
CFLAGS  ?= -std=c11 -O2 -Wall -Wextra -Wpedantic -Werror -D_POSIX_C_SOURCE=200809L -D_DEFAULT_SOURCE -Isrc -Isrc/leaf -Isrc/engine -Isrc/runtime -Isrc/io -Isrc/crypto
LDFLAGS ?=

# parallel by default (per-object outputs are independent; the gate
# prerequisites are port/artifact-disjoint — the shared-worktree
# collision class is closed by the worktree rule instead, see
# docs/testing.md). serial=1 forces a serial run (plain `make -j1`
# works too).
NPROC   ?= $(shell getconf _NPROCESSORS_ONLN 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
ifeq ($(SERIAL),1)
MAKEFLAGS += -j1
else
MAKEFLAGS += -j$(NPROC)
endif

# the tiered layout — the filesystem IS the layering law
# (tools/include-lint.py derives each tier from its directory):
#   src/          the composition roots (main.c, host.c, modules.c)
#   src/leaf/     the plateau headers every tier may include
#   src/engine/   interpreter core — includes nothing above it
#   src/runtime/  host surface — composes engine
#   src/io/       event loop + network — composes engine+runtime+crypto
#   src/crypto/   hashes only — depends on nothing
# Includes stay flat: everything is on the -I path.
SRC := $(wildcard src/*.c src/*/*.c)
OBJ := $(patsubst src/%.c,build/%.o,$(SRC))
HDR := $(wildcard src/*.h src/*/*.h)
BIN := build/mikro

# the gate list derives from the manifest (test/gates.json) — one
# source of truth; never hand-counted; make x-gate stays a one-line wrapper
GATES := $(shell python3 -c 'import json; print(" ".join(g["name"] for g in json.load(open("test/gates.json"))["gates"]))')

all: $(BIN)

# -lm on the link: glibc keeps log/pow/sqrt/fmod out of libc (macOS
# libSystem and musl fold them in); harmless everywhere else
$(BIN): $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(LDFLAGS) -lm

# every object depends on every header: the value representation header is
# on the critical path of all of them, and stale objects cost us a bug once
build/%.o: src/%.c $(HDR) | build
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

build:
	mkdir -p build

# the shipped artifact is the musl static build. `make static` uses
# musl-gcc on path (the Alpine/CI path); `make static-arm64` cross-builds
# with zig's musl toolchain. Both produce the single-file artifact.
MUSL_CC ?= musl-gcc

# -B forces a full rebuild: make cannot see CC/CFLAGS changes, so a
# plain dynamic build left in build/ would otherwise silently pass
# for a static one (the artifact is the deliverable — it must never
# be the wrong one)
static:
	$(MAKE) -B CC='$(MUSL_CC)' CFLAGS="$(CFLAGS) -static" $(BIN)

static-arm64:
	$(MAKE) -B CC='zig cc -target aarch64-linux-musl' CFLAGS="$(CFLAGS) -static" $(BIN)

# test suite: glob-driven, so a new test/*.js can never be forgotten —
# every .js is profile-checked, every .js with a matching .expected is
# executed by the built binary and diffed byte-for-byte. The rc
# exceptions (tla-forever.js exits 13 on both engines)
# are mirrored in tools/corpus-pin.py's DIVERGENCES registry;
# keep the two in sync.
JSTESTS  := $(wildcard test/*.js)
EXPECTS  := $(wildcard test/*.expected)

# Gate networking law (a documented trade-off, not an oversight): gates
# bind fixed loopback ports (29498, 3008, 3024, 29513, 4000, 29489/udp, …) because
# the transcripts pin them and both engine twins must reach the same
# address. Fixed ports are why readiness is poll-based (grep-until-ready /
# lsof-until-release), never slept — a fixed sleep raced EADDRINUSE on a
# loaded darwin host once already. The scattered `sleep 0.3` settles are
# drain/settle waits for twin clients and server teardown (let the kernel
# release the port / the sink flush), never readiness checks. A wedged
# prior listener on a gate's port is a previous run's fault — the gate
# owns the port; cleanup is by port (lsof -ti …) where a pattern would be
# ambiguous on a shared machine, never by `pkill -f` argv match.

check: $(BIN)
	@fails=0; \
	for f in $(JSTESTS); do out=$$(./$(BIN) --check $$f 2>&1) || { echo "profile fail: $$f"; echo "$$out"; fails=1; }; done; \
	[ $$fails -eq 0 ] || exit 1; \
	echo "profile: ok ($(words $(JSTESTS)) files)"

# the band lint: the CI-race class made unwritable —
# every corpus timer row on its own >=10ms band, inner +Nms tails riding
# inside their host's band. Runs in microseconds; fails loudly on any
# new shape it cannot statically prove.
band-lint:
	@python3 tools/corpus-band-lint.py

# the mikroevent gate: the real esbuild bundle of the
# mikroevent package — the first demand-census twin — runs the same
# concatenated file under node and mikro, stdout byte-diffed against
# the node oracle (the corpus discipline, extended to bundles).
# the HTTP-target face, against a live fixture sink
# restarted per engine so the sink transcripts diff too.
mikroevent-gate: $(BIN)
	@python3 tools/run-gates.py mikroevent-gate ./$(BIN)

# mikromail's smarthost face: the package runs against a
# plaintext fixture SMTP server (no STARTTLS, no
# AUTH — mikro ships plaintext node:net; TLS stays at the edge).
# Driver prints deterministic verdicts; sink transcripts diff too.
mikromail-gate: $(BIN)
	@python3 tools/run-gates.py mikromail-gate ./$(BIN)

# the examples gate — the flagship demo (examples/todo-notes, the shape from
# docs/src/content/docs/getting-started/tour.md) is byte-pinned end to end. The demo source is a normal
# multi-file project (examples/todo-notes/src) shipped as one committed
# esbuild bundle (examples/todo-notes/todo-notes.mjs); this gate boots the
# bundle under both engines, each twice against a fresh JSON store. The same
# curl sequence runs in both boots (health; two creates; list; search;
# search-with-bogus-pattern; mark-done twice — the repeat answers the same,
# so the idempotent beat is pinned, not just claimed; 404 on an unknown id;
# stats; the JSONL export with its ETag; a signed webhook 201; an identical
# duplicate webhook answering 200 {"deduped":true}; a bogus-signature webhook
# 401; 404) followed by a second boot proving the store — webhook idempotency
# set included — survived the process: it re-lists and re-delivers the same
# signed webhook one last time. /metrics is deliberately not exercised: its
# values (loadavg, freemem, os uptime) are host-volatile and cannot be
# byte-pinned. Node is the oracle; its only extra headers (Date, Keep-Alive —
# inherently non-deterministic by spec wall-clock) are filtered before the
# diff, and that filter is the whole divergence story between the two
# engines' HTTP faces here. The webhook signature is derived at gate time from
# test/examples-gate/sign.mjs over the pinned body file — regenerate it by
# editing the body file and re-pinning expected.txt.
# Port hand-offs poll lsof until the kernel releases 127.0.0.1:4000.
# NOTE: deliberately no pkill in this recipe — cleanup is by port
# (lsof -ti …), never a command-line pattern: a -f pattern matches any
# argv containing the script path. An orphaned listener on the gate's
# fixed port is a wedged previous run, and this recipe owns the port;
# kills remain scoped to the pid(s) holding 127.0.0.1:4000.
examples-gate: $(BIN)
	@python3 tools/run-gates.py examples-gate ./$(BIN)

# the todo-notes bundle is committed to the repo (like the census bundles in
# test/vendor/) so `make test` stays offline and deterministic. This target
# is the opt-in check that the committed bundle is up to date with src/: it
# rebuilds with the pinned esbuild from examples/todo-notes/node_modules
# (run `npm --prefix examples/todo-notes install` once) and byte-diffs
# against the committed artifact — without overwriting it. The esbuild flags
# must match the `build` script in examples/todo-notes/package.json. If src/
# changed on purpose, commit the new bundle and re-pin
# test/examples-gate/expected.txt in the same commit.
examples-bundle:
	@mkdir -p build
	@./node_modules/.bin/true 2>/dev/null; test -x examples/todo-notes/node_modules/.bin/esbuild || { echo "examples-bundle: esbuild not installed — run 'npm --prefix examples/todo-notes install' once"; exit 1; }
	@cd examples/todo-notes && node_modules/.bin/esbuild src/index.js --bundle --format=esm --platform=node --target=node24 --banner:js='// Generated by esbuild from examples/todo-notes/src - do not edit. Regenerate: make examples-bundle' --outfile=../../build/todo-notes-bundle-rebuilt.mjs > ../../build/examples-bundle-build.log 2>&1 || { echo "examples-bundle: esbuild failed:"; cat build/examples-bundle-build.log; exit 1; }
	@diff build/todo-notes-bundle-rebuilt.mjs examples/todo-notes/todo-notes.mjs > /dev/null || { echo "examples-bundle: the committed bundle does not match src/ (esbuild 0.28.2) — commit examples/todo-notes/todo-notes.mjs rebuilt from src/ as part of the change, and re-pin test/examples-gate/expected.txt if the transcript moved"; exit 1; }
	@./$(BIN) --check examples/todo-notes/todo-notes.mjs
	@echo "examples-bundle: ok (committed bundle is reproducible from src/ with the pinned esbuild)"

# the mikrovalid gate: the pure-JS validation package
# runs its own test-suite shapes under both engines — its isPlainObject
# feature-detect finding the object-chain gap was the row's headline.
mikrovalid-gate: $(BIN)
	@python3 tools/run-gates.py mikrovalid-gate ./$(BIN)

# the mikroconf gate: the config package's pure-object,
# argv, validator and help-text surface runs byte-identical under both
# engines (its node:fs face stays with the bundle-gate family)
mikroconf-gate: $(BIN)
	@python3 tools/run-gates.py mikroconf-gate ./$(BIN)

# the census gates: the second wave of package twins — the
# mikrohash, mikrosign, mikroformat and mikrolog bundles (vendored
# verbatim at test/vendor/), each concatenated with its driver (the
# export tail stripped) and byte-diffed across node and mikro. The
# finds each twin forced are pinned in test/census-laws.js.
mikrohash-gate: $(BIN)
	@python3 tools/run-gates.py mikrohash-gate ./$(BIN)

mikrosign-gate: $(BIN)
	@python3 tools/run-gates.py mikrosign-gate ./$(BIN)

mikroformat-gate: $(BIN)
	@python3 tools/run-gates.py mikroformat-gate ./$(BIN)

mikrolog-gate: $(BIN)
	@python3 tools/run-gates.py mikrolog-gate ./$(BIN)

# the census gates: mikrometric and mikrotrace — the vendored
# esbuild bundles carry esbuild's CJS-interop prelude, including its
# named-function-expression shape.
mikrometric-gate: $(BIN)
	@python3 tools/run-gates.py mikrometric-gate ./$(BIN)

mikrotrace-gate: $(BIN)
	@python3 tools/run-gates.py mikrotrace-gate ./$(BIN)

# the census gate: mikrotext — the real entrypoint bundle boots
# its own server (mikroserve over plain HTTP, the shipped tier; the
# https/http2 options stay the standing Tier-4 edge refusal). The
# fetch-gate pattern extended to a node twin: each engine boots the
# server process and runs the same client driver, transcripts diffed.
mikrotext-gate: $(BIN)
	@python3 tools/run-gates.py mikrotext-gate ./$(BIN)

# the census gate: mikroauth — bundled with aliases onto the
# standing vendor bundles (mikroconf,
# mikroserve, pikodb) plus the inlined mikromail rider (tls/net ride
# their out-of-profile namespaces; the driver never calls a live send path).
# The in-memory provider pair is the deterministic lane.
mikroauth-gate: $(BIN)
	@python3 tools/run-gates.py mikroauth-gate ./$(BIN)

# the ecosystem-bundle gates: zero-dep libraries under
# the same twin method. (The bundles
# carry `export default X;` tails — rewritten into a binding rather
# than a stripped export block.)
picocolors-gate: $(BIN)
	@python3 tools/run-gates.py picocolors-gate ./$(BIN)

picomatch-gate: $(BIN)
	@python3 tools/run-gates.py picomatch-gate ./$(BIN)

# the sidecar lane: MIKRO_HTTPS_MAP rides https://
# fetch through a local TLS forwarder (the sink impersonates its
# plaintext backend). Arm 1 is a true node twin: the same driver
# under both engines rides the same sink with the same map, and the
# sink echoes only engine-relevant facts — byte-diff zero tolerance.
# Arms 2-3 pin mikro's native map face (a mikro-only profile face,
# like the other gate-pinned transcripts): the Host law, the per-hop
# re-decide law, and the fail-closed refusal family.
sidecar-gate: $(BIN)
	@python3 tools/run-gates.py sidecar-gate ./$(BIN)

# the live-io substrate's proof consumer: node:net
# client sockets. The node-twin arm runs the same sink and driver
# with transcripts byte-diffed; the mikro arm pins mikro's
# out-of-profile faces (the dial law, write-after-end's sync shape —
# divergences a twin cannot carry). The sink lives through both arms; readiness is
# asserted (a busy port fails loudly, never silently rides a previous
# gate's stray server); every exit path cleans by pid and pattern.
net-gate: $(BIN)
	@python3 tools/run-gates.py net-gate ./$(BIN)

# the G2 live tier: write-then-return stream.
# four transcripts (node-server x {node,mikro} client, then
# mikro-server x {node,mikro} client) byte-diffed: the response may
# outlive its dispatch, but wire content is content-only rows.
live-gate: $(BIN)
	@python3 tools/run-gates.py live-gate ./$(BIN)

# EventSource: the substrate's fourth fd→consumer.
# The reconnect row pins the Last-Event-id round-trip (the resumed-42
# row only exists if the header made the journey). The oracle invocation
# carries undici's flag: node --experimental-eventsource.
sse-gate: $(BIN)
	@python3 tools/run-gates.py sse-gate ./$(BIN)

# WebSocket, server-side only, ws:// plaintext:
# the reference pyramid — node:http + hand-rolled RFC 6455 fixture vs
# mikro's native tier, both against node's stable global WebSocket
# client (undici). Four-way: node/mikro server x (client transcript,
# server log); byte-identical. The raw-socket rows pin mikro's strict
# wire law (mask enforcement, UTF-8 validation, fragmentation
# reassembly, the close handshake, the 426/400 refusals).
ws-gate: $(BIN)
	@python3 tools/run-gates.py ws-gate ./$(BIN)

# fetch splits at the head (node's settle law):
# the promise settles on headers, the body streams on the substrate.
# the ordering row pins the amendment's observable (status before any
# body byte); joins pin content (boundaries are wire-dependent).
body-gate: $(BIN)
	@python3 tools/run-gates.py body-gate ./$(BIN)

test: check band-lint bundle-gate main-gate reexec-gate readline-gate mikroserve-gate request-input-max-gate async-fetch-gate fetch-queue-gate fetch-queue-overflow-gate fetch-stash-gate resanchor-gate spawnself-diag-gate mikroevent-gate mikrovalid-gate mikroconf-gate mikrohash-gate mikrosign-gate mikroformat-gate mikrolog-gate mikrometric-gate mikrotrace-gate mikrotext-gate mikroauth-gate picocolors-gate picomatch-gate sidecar-gate net-gate live-gate body-gate sse-gate fetch-gate sha-gate aes-gate dns-gate ws-gate mikromail-gate examples-gate corpus
	@./$(BIN) test/hello.js
	@python3 tools/corpus-pin.py --quiet

# the corpus byte-diff — one shared recipe for `make test` and `make dev`
# (the recipe lives in tools/corpus-diff.sh so CI's alpine-runtime job
# runs the exact same loop; mikro exits 0 everywhere except the
# dual-oracle tla-forever.js, which exits 13 on both engines)
.PHONY: corpus
corpus: $(BIN)
	@sh tools/corpus-diff.sh ./$(BIN) $(NPROC)

# the dev lane (docs/testing.md): the per-edit
# loop. Build + --check the corpus + the static band lint + the corpus
# byte-diff + the live node oracle for the corpus pins + the doc lint.
# Well under a minute. Never what CI runs for shipping — that is the
# ship lane (`make verify`).
.PHONY: dev
dev: $(BIN)
	@fails=0; for j in $(JSTESTS); do ./$(BIN) --check "$$j" || fails=1; done; \
	  [ $$fails -eq 0 ] || { echo "dev: --check failed"; exit 1; }
	@python3 tools/corpus-band-lint.py
	@$(MAKE) --no-print-directory corpus
	@python3 tools/corpus-pin.py --quiet
	@$(MAKE) --no-print-directory md-lint
	@echo "dev: ok (--check $(words $(JSTESTS)) files, band-lint, corpus $(words $(EXPECTS)) byte-pinned, corpus-pin live vs node, md-lint)"

corpus-pin:
	@python3 tools/corpus-pin.py

# the bundle gate: the real pikodb.mjs bundle (vendored byte-for-byte) runs
# the main-gate — the CLI contract of the binary itself (argument parsing,
# --check, --version, the open-failure face, the fatal diagnostics), pinned
# with inline goldens (no node twin exists for a runtime's own CLI).
main-gate: $(BIN)
	@python3 tools/run-gates.py main-gate ./$(BIN)

# the reexec gate: process.spawnSelf — MIKRO_ALLOW_REEXEC opt-in, re-exec
# under rlimits + wall clock, rusage reporting, the refusal face. Runs
# the battery with the opt-in set and asserts the refusal without it.
reexec-gate: $(BIN)
	@python3 tools/run-gates.py reexec-gate ./$(BIN)

readline-gate: $(BIN)
	@python3 tools/run-gates.py readline-gate ./$(BIN)

# the same smoke file under node and mikro, stdout byte-diffed — a boot
# canary for the demand census's database row, not a package validation.
# The critical-path conformance (writeMany/cas/ttl/iteration/quarantine)
# lives in the pikodb repo itself: `npm run test:mikro` there.
bundle-gate: $(BIN)
	@python3 tools/run-gates.py bundle-gate ./$(BIN)

# the mikroserve gate: the vendored mikroserve bundle boots under mikro on a
# fixed port and answers four pinned requests; the transcripts (boot log +
# four curls) are byte-diffed. End-to-end proof that the network tier
# serves the real bundle byte-for-byte.
mikroserve-gate: $(BIN)
	@python3 tools/run-gates.py mikroserve-gate ./$(BIN)

request-input-max-gate: $(BIN)
	@python3 tools/run-gates.py request-input-max-gate ./$(BIN)

# the fetch gate: mikro's blocking HTTP client talks to mikro's own server
# (both from the network tier) on a fixed port; the client's stdout plus
# the server's boot line are byte-diffed. End-to-end proof that fetch —
# inline-settled promises, redirects, headers, buffers, abort — works against
# the real server, with no socket outside the process.
fetch-gate: $(BIN)
	@python3 tools/run-gates.py fetch-gate ./$(BIN)

async-fetch-gate: $(BIN)
	@python3 tools/run-gates.py async-fetch-gate ./$(BIN)

fetch-queue-gate: $(BIN)
	@python3 tools/run-gates.py fetch-queue-gate ./$(BIN)

fetch-queue-overflow-gate: $(BIN)
	@python3 tools/run-gates.py fetch-queue-overflow-gate ./$(BIN)

fetch-stash-gate: $(BIN)
	@python3 tools/run-gates.py fetch-stash-gate ./$(BIN)

# the resAnchor regression pin (MIKRO_GC_EAGER=1; pre-fix this deterministically SIGSEGV'd)
resanchor-gate: $(BIN)
	@python3 tools/run-gates.py resanchor-gate ./$(BIN)

# the spawnSelf diagnostic law — a deterministic pre-exec failure names step + errno, parent sees 126
spawnself-diag-gate: $(BIN)
	@python3 tools/run-gates.py spawnself-diag-gate ./$(BIN)

# the positional spec-length table must never drift from the merged registry
# (adding a native without regenerating src/engine/native-lengths.h shifts
# every later resident's face — native-faces catches it, this catches it first)
native-lengths:
	@mkdir -p build
	@cp src/engine/native-lengths.h build/native-lengths-check-orig.h
	@python3 tools/gen-native-lengths-merged.py >/dev/null
	@node tools/gen-native-lengths.js >/dev/null
	@if cmp -s build/native-lengths-check-orig.h src/engine/native-lengths.h; then \
		rm -f build/native-lengths-check-orig.h; \
		echo "native-lengths: ok (table in sync with the registry)"; \
	else \
		cp build/native-lengths-check-orig.h src/engine/native-lengths.h; rm -f build/native-lengths-check-orig.h; \
		echo "native-lengths: STALE — regenerate with: python3 tools/gen-native-lengths-merged.py && node tools/gen-native-lengths.js"; \
		exit 1; \
	fi

# the hardware SHA gate: the same binary runs the vector battery twice —
# default (the hardware armv8 crypto dispatch where compiled in) and
# MIKRO_SHA_SOFT=1 (the portable FIPS core) — and byte-diffs them, so no
# hardware path ever ships unsupervised afterward (the x86 SHA-ni path
# is not compiled). On builds without a
# hardware path the gate is a portable-vs-portable tautology, kept so
# the gate runs the same shape on every build. The crypto corpus pins
# the portable digests against
# node independently.
sha-gate: $(BIN)
	@python3 tools/run-gates.py sha-gate ./$(BIN)

# the aes-256-gcm twin: one deterministic script, both engines, byte-diff.
# mikro ships node:crypto's aes-256-gcm family (src/modules.c) and the
# coverage union measured src/crypto/aes.c at 0.00% — this gate closed that on
# its first run and are fixed (a dropped partial block in
# Cipher/Decipher.final() and the missing SP 800-38D §7.1 GHASH-derived
# J0 for non-96-bit IVs). No networking, no twins to kill.
aes-gate: $(BIN)
	@python3 tools/run-gates.py aes-gate ./$(BIN)

# the dns resolveMx twin: a loopback UDP stub answers MX queries
# deterministically; both engines point at it (node via dns.setServers,
# mikro via MIKRO_DNS_SERVER — the documented test hook). The one
# one function (dns.promises.resolveMx; everything else in dns is
# refused by profile law) — the coverage union measured src/io/dns.c at
# 1.49%; this gate closed that too. Port 29489/udp is gate-owned.
dns-gate: $(BIN)
	@python3 tools/run-gates.py dns-gate ./$(BIN)

# the pikodb shape probe: node vs mikro over the real bundled PikoDB —
# per-tier timings (JSON, regex, crypto, in-memory writes/gets,
# write-through, reopen cycles, boot-to-record). The functional
# transcripts are byte-diffed, which is the gate; the timing ratios are
# printed as data and never adjudicated.
piko-bench: $(BIN)
	@python3 tools/piko-bench.py

clean:
	rm -rf build

# the canary: the perimeter battery — corpus+gates (via test), then
# cold-start and RSS budgets, node-vs-mikro twin smokes (lsof-verified) and
# the t262 slice. Scratch sections resolve under $MIKRO_DEMO and skip loudly
# when absent, so the same target runs green in CI and full locally.
canary: $(BIN) test
	@python3 tools/canary.py

# perf record: the same measurements with gates off — the feed for the
# performance-budget table
perf: $(BIN)
	@python3 tools/canary.py --record

# the sanitizer battery: the whole corpus under ASan+UBSan, zero
# tolerance. Born from the first CI run: a musl build segfaulted on
# dirty heap pages that macOS's fresh-zero pages had masked for months
# (uninitialized accCount/tstack/lexThis — all caught here first).
# detect_leaks=0: linux clang runs LeakSanitizer at exit, and a
# one-shot CLI deliberately leaves its compile arenas to OS teardown
# (node/V8 leak-at-exit too under LSan) — this battery hunts in-run
# memory errors (oob/UAF), while runtime accumulation is policed by
# the canary's max-RSS budgets. The sanitizer builds into its own object
# dir (build/asan/mikro) — the primary artifact build/mikro is never
# wiped (the trailing-clean era ended; the destructive class
# — an asan clean landing under a live census — is what this layout
# removes). Pre-commit check only; CI still runs it every push.
ASAN_DIR := build/asan
ASAN_OBJ := $(patsubst src/%.c,$(ASAN_DIR)/%.o,$(SRC))
ASAN_BIN := $(ASAN_DIR)/mikro
ASAN_CC  := clang -fsanitize=address,undefined -fno-sanitize-recover=all -g

$(ASAN_DIR)/%.o: src/%.c $(HDR) | $(ASAN_DIR)
	@mkdir -p $(dir $@)
	$(ASAN_CC) $(CFLAGS) -c $< -o $@

$(ASAN_BIN): $(ASAN_OBJ)
	$(ASAN_CC) $(CFLAGS) -o $@ $(ASAN_OBJ) $(LDFLAGS) -lm

$(ASAN_DIR):
	mkdir -p $(ASAN_DIR)

asan: $(ASAN_BIN)
	@fails=0; \
	for f in $(JSTESTS); do out=$$(ASAN_OPTIONS=detect_leaks=0 $(ASAN_BIN) --check $$f 2>&1) || { echo "asan profile fail: $$f"; echo "$$out"; fails=1; }; done; \
	[ $$fails -eq 0 ] || exit 1; \
	echo "profile: ok ($(words $(JSTESTS)) files)"
	ASAN_OPTIONS=detect_leaks=0 $(ASAN_BIN) test/hello.js >/dev/null
	@for e in $(EXPECTS); do echo "$$e"; done | xargs -P$(NPROC) -n1 sh -c ' \
	  j="$${1%.expected}.js"; tmp="/tmp/asan.err.$$(basename "$$1")"; out="$$tmp.out"; \
	  ASAN_OPTIONS=detect_leaks=0 $(ASAN_BIN) "$$j" >"$$out" 2>"$$tmp"; rc=$$?; \
	  case "$$j" in */tla-forever.js) exp=13;; *) exp=0;; esac; \
	  if [ $$rc -ne $$exp ]; then echo "asan crash ($$rc, expected $$exp): $$j"; cat "$$tmp"; exit 1; fi; \
	  diff -q "$$out" "$$1" >/dev/null || { echo "asan fail: $$j"; echo "— diff (expected vs actual) —"; diff -u "$$1" "$$out" | head -20; rm -f "$$out"; exit 1; }; \
	  rm -f "$$out"; \
	  grep -qE "runtime error|AddressSanitizer" "$$tmp" && { echo "asan UB: $$j"; exit 1; } || true' _
	@echo "asan battery: ok ($(words $(EXPECTS)) pinned files, 0 UB — corpus)"
	@echo "asan over gates: $(words $(GATES)) gates under the instrumented binary"
	@cp $(ASAN_BIN) $(ASAN_DIR)/gate-mikro
	@fails=0; for gate in $(GATES); do \
	  out="/tmp/asan.gate.$$gate.log"; \
	  ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 $(MAKE) BIN=$(ASAN_DIR)/gate-mikro "$$gate" >"$$out" 2>&1 || { echo "asan over gate: $$gate FAILED — see $$out"; tail -40 "$$out"; fails=1; }; \
	done; \
	[ $$fails -eq 0 ] || { echo "asan over gates: FAILED"; exit 1; }
	@echo "asan over gates: ok ($(words $(GATES)) gates)"
	# the fuzz seeds under the instrumented binary: the plain-binary gate
	# (trust/CI's build job) byte-diffs stdout, so an oob read or UB that
	# happens not to perturb output is invisible to it; these 1000 seeds
	# under fno-sanitize-recover turn exactly that class into an abort,
	# and fuzz-diff reports the exit-code divergence loudly. The seed
	# count is a run-parameter (the landing sweeps ran 800-2000 ad hoc;
	# the wired bar is the deliberate one — 1000 across the ship lane)
	@echo "asan over fuzz: 1000 seeds (detect_leaks=0: the one-shot CLI leaves its arenas to OS teardown by design; abort_on_error=1: the first finding fails the battery)"
	@ASAN_OPTIONS=detect_leaks=0:abort_on_error=1 python3 tools/fuzz-diff.py --start 1 --count 1000 --node node --mikro $(ASAN_DIR)/gate-mikro
	@echo "asan over fuzz: ok (1000 seeds, 0 UB)"

.PHONY: all check test clean dev corpus corpus-pin static static-arm64 canary perf asan band-lint examples-bundle md-lint native-lengths $(GATES) reexec-gate

# the trust receipt: one command printing the census proof — gates, the
# fuzz slice, the canary, and the census verdicts (the public
# claim surface; tools/claims-check.py maps every claim to these commands)
trust: test
	@python3 tools/fuzz-diff.py --start 1 --count 1000 --node node --mikro build/mikro
	@echo "trust: gates $(words $(GATES)) + fuzz 1000 + corpus green (tools/claims-check.py)"
	@echo "gates: $(GATES)"

# the claims receipt: the public docs' aggregate numbers, derived from
# the repo (gate list from the test: line, corpus counts, the syscall
# pin) and diffed against every document that quotes them. A red run
# means a doc, not the repo, is wrong. Wired into CI.
.PHONY: claims-check
claims-check:
	@python3 tools/claims-check.py

# the doc lint: markdownlint-cli2 (exact-pinned as the repo's one root
# dev dependency; package-lock.json makes `npm ci` deterministic) over
# every repo-authored markdown file. The globs and the two deliberate
# exemptions (MD013 line-length — one-line invariant bullets and
# pinned transcripts; MD060 table-column-style — compact one-line
# tables) live in .markdownlint-cli2.yaml, the single source of
# truth for local and CI alike. Skips loudly when the dependency is
# not installed (the canary's scratch-section law: green in both
# worlds without a silent hole); CI installs it, so CI enforces.
.PHONY: md-lint
md-lint:
	@if [ -x node_modules/.bin/markdownlint-cli2 ]; then \
	  node_modules/.bin/markdownlint-cli2; \
	else \
	  echo "md-lint: skipped — run 'npm install' once to enable"; \
	fi

# the src/ layering law, enforced — engine
# includes nothing above it, runtime composes engine, io = engine+runtime+crypto,
# crypto depends on nothing, only the composition roots may include io.
# tools/include-lint.py holds the arrow table + a stale-tripping allowlist.
.PHONY: include-lint
include-lint:
	@python3 tools/include-lint.py

# the one-shot-process law, enforced — every static that carries
# runtime boot state is enumerated with a reason in
# tools/statics-census.py; a seed or a store makes it state, a
# literal table keeps it out. Both directions fail loudly.
.PHONY: statics-census
statics-census:
	@python3 tools/statics-census.py

# the test262 ratchet: the full in-slice language window runs against
# the vendored test262 (test/t262, upstream-pinned, byte-verified by
# tools/t262-sync.py --check). A red build means a genuine regression:
# any failure not in test/t262/baseline.json, or any PASS lost. The
# built-ins window ratchets test/t262/baseline-
# builtins.json the same way. t262-language keeps the pre- shape.
.PHONY: t262 t262-language t262-builtins
t262: $(BIN)
	@mkdir -p build
	@python3 tools/t262-baseline.py --window all
t262-language: $(BIN)
	@mkdir -p build
	@python3 tools/t262-baseline.py
t262-builtins: $(BIN)
	@mkdir -p build
	@python3 tools/t262-baseline.py --window builtins

# the vendor receipt: the vendored bundles under test/vendor/ are the
# oracle for 17 of the gates — byte-identical or nothing. Re-pin only
# with --pin after a reviewed rebundle.
.PHONY: vendor-check
vendor-check:
	@python3 tools/vendor-check.py

# one command for the whole green bar: test (gates + corpus) + fuzz
# (trust), the claims receipt, the vendor pins, the test262 ratchet,
# and the slice's byte-verification
# the pre-push full bar: trust + claims + vendor + both t262 windows
# + the ASan battery + corpus/gate coverage (floor-gated). The steps
# are inherently stateful — the ASan battery and `make test` both bind
# the gates' fixed ports, and coverage's instrumented rebuild wipes
# build/ — so verify forces a recursive serial sub-make. Everything
# else stays parallel; only verify's steps run in order.
.PHONY: verify
verify:
	@$(MAKE) SERIAL=1 trust claims-check native-lengths md-lint include-lint statics-census vendor-check t262 asan coverage
	@python3 tools/t262-sync.py --check
	@echo "verify: green across the board"

# the release lane, local half (docs/release.md):
#   make release-bundle VER=vX.Y.Z  — the molnos lane: build + stage all
#                                    three release objects on the dev box
#                                    (no tag, no push; runnable any time)
#   make release VER=vX.Y.Z         — the cut: ship-lane laws enforced by
#                                    code (tag/header version agreement —
#                                    the pre-tag twin of release.yml's
#                                    binary --version check; the annotated-
#                                    tag law; clean main; fresh tag).
#                                    `--verify`/`--no-verify` settle the
#                                    ship-lane prompt; the tag push fires
#                                    the CI half (release.yml).
.PHONY: release release-bundle
release:
	@bash release.sh $(VER) --cut
release-bundle:
	@bash release.sh $(VER)

# the local artifact lane: build the published objects on the dev box,
# under their exact R2 object names in release/, for a pre-tag smoke.
# never the publish path — the deliverable belongs to release.yml's
# pinned runners — and two honest caveats ride the lane:
#   - x86_64 builds with zig (MUSL_CC override), not CI's apt
#     musl-gcc: a byte-sibling for smoke, not the shipped twin — only
#     a linux host or container reproduces that cc exactly. aarch64
#     IS CI's toolchain (zig, same 0.17.1 pin).
#   - the linux ELFs stay unstripped: darwin strip cannot touch a
#     foreign ELF and cross binutils is not a repo dependency. and
#     they cannot run here (no qemu locally) — boot them on target or
#     in a container; the CI lanes' qemu smoke owns the real proof.
#   - the .gz twins mirror the release lane's compressed download
#     objects (gzip -9); local gz sizes ride the unstripped ELFs, so
#     they are not the shipped numbers either — the lane is for
#     shape smoke, never provenance
# all three lanes -B-write build/mikro, so the umbrella runs them as
# sequential recipe lines (lane order serial, each compile still
# parallel); the standalone targets are safe one at a time. VERSION
# rides the header — release.sh owns the tag/header law. (the sed
# keys on MIKRO_VERSION, not '#define': a bare '#' opens a make
# comment mid-$(shell) and truncates the call)
VERSION := $(shell sed -n 's/^.*MIKRO_VERSION "\(.*\)"$$/\1/p' src/leaf/common.h)

.PHONY: artifacts artifacts-x86_64 artifacts-aarch64 artifacts-macos
artifacts:
	@$(MAKE) artifacts-x86_64
	@$(MAKE) artifacts-aarch64
	@$(MAKE) artifacts-macos
	@sum() { sha256sum "$$@" 2>/dev/null || shasum -a 256 "$$@"; }; \
	  mkdir -p release; \
	  cd release && sum mikro_*_x86_64 mikro_*_x86_64.gz mikro_*_aarch64 mikro_*_aarch64.gz > mikro_$(VERSION)_SHA256SUMS.txt && \
	  sum mikro_*_macos_arm64 mikro_*_macos_arm64.gz > mikro_$(VERSION)_macos_SHA256SUMS.txt
	@echo "artifacts: mikro $(VERSION) staged in release/ (zig $$(zig version 2>/dev/null || echo missing) — CI pins 0.17.1)"
	@ls -lh release

artifacts-x86_64:
	@$(MAKE) static MUSL_CC='zig cc -target x86_64-linux-musl'
	@mkdir -p release
	@cp build/mikro release/mikro_$(VERSION)_x86_64
	@gzip -9 -k release/mikro_$(VERSION)_x86_64
	@cp release/mikro_$(VERSION)_x86_64    release/mikro_latest_x86_64
	@cp release/mikro_$(VERSION)_x86_64.gz release/mikro_latest_x86_64.gz

artifacts-aarch64: static-arm64
	@mkdir -p release
	@cp build/mikro release/mikro_$(VERSION)_aarch64
	@gzip -9 -k release/mikro_$(VERSION)_aarch64
	@cp release/mikro_$(VERSION)_aarch64    release/mikro_latest_aarch64
	@cp release/mikro_$(VERSION)_aarch64.gz release/mikro_latest_aarch64.gz

artifacts-macos:
	@[ "$$(uname -s)-$$(uname -m)" = "Darwin-arm64" ] || { echo "artifacts-macos: needs a darwin arm64 host (got $$(uname -s) $$(uname -m))"; exit 1; }
	@[ -n "$(VERSION)" ] || { echo "artifacts-macos: no MIKRO_VERSION found in src/leaf/common.h"; exit 1; }
	@$(MAKE) -B $(BIN)
	@mkdir -p release
	@cp build/mikro release/mikro_$(VERSION)_macos_arm64
	@strip release/mikro_$(VERSION)_macos_arm64
	@gzip -9 -k release/mikro_$(VERSION)_macos_arm64
	@cp release/mikro_$(VERSION)_macos_arm64    release/mikro_latest_macos_arm64
	@cp release/mikro_$(VERSION)_macos_arm64.gz release/mikro_latest_macos_arm64.gz

# the coverage ratchet: clang source-based coverage over the corpus,
# gated against test/coverage-floor.json (any drop breaks the run).
# The method is in docs/testing.md
.PHONY: coverage
coverage:
	@mkdir -p build
	@python3 tools/coverage.py
