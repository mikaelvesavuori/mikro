---
title: Run your own app
description: From a binary and a Node project to a deployed service — bundle, check, run, serve, and ship.
---

The [tour](../tour/) runs the demo that ships with the repo. This page
runs your code. The whole loop is four moves: get the binary, make
the bundle, check it, run it. Then a few deployment notes.

## 1. Get the binary

Prebuilt release binaries are published from every tagged release:

```sh
curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_x86_64       # linux x86_64
# curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_aarch64    # linux aarch64
# curl -sSL -o mikro https://releases.mikrosuite.com/mikro_latest_macos_arm64 # macOS arm64
chmod +x mikro
./mikro --version
```

Each artifact also ships as a `.gz` twin (`mikro_latest_x86_64.gz`,
and so on) if you want the smaller download; each release publishes a
`mikro_X.Y.Z_SHA256SUMS.txt` to check it against.

Or build from source:

```sh
git clone https://github.com/mikaelvesavuori/mikro && cd mikro
make              # native dev build (cc; kqueue on macOS, epoll on Linux)
make static       # Linux static musl build (musl-gcc)
make static-arm64 # aarch64-linux-musl cross-build (zig cc)
```

On Linux the binary is fully static (musl). On macOS it is native
arm64, because Apple allows no full static there — libSystem is the
one dylib. Nothing else is loaded after exec in either case.

## 2. Make the bundle

Mikro runs one file: a single-file ESM bundle produced with esbuild
(`npm install -g esbuild`, or prefix the command with `npx`):

```sh
esbuild src/index.js \
  --bundle --format=esm --platform=node --target=node24 \
  --outfile=bundle.mjs
```

What each flag does, and why it is the deployment model:

- `--bundle` inlines every import into one file. The bundle *is* the
  dependency list; there is no resolver and no `node_modules` at
  runtime.
- `--format=esm` — mikro executes ESM only.
- `--platform=node` — Node builtins (`node:fs`, `node:http`,
  `node:crypto`, …) stay as imports and resolve to mikro's builtins
  registry.
- `--target=node24` — the syntax floor mikro's frozen profile covers.

npm dependencies are fine as long as esbuild can bundle them: pure
JS bundles in completely. CJS dependencies bundle too (esbuild's
`__commonJS` interop is covered by mikro's package census). Native
addons (`.node` files) cannot work — mikro has no `require` and no
native loader, by design.

Worth stealing from the demo: guard the server start with an
`import.meta` main-check so the same file can be imported and run:

```javascript
const invokedAsMain =
  import.meta.url === `file://${process.argv[1]}` ||
  import.meta.url === pathToFileURL(process.argv[1]).href;

if (invokedAsMain) main();
```

The two-way comparison exists because mikro keeps `argv[1]` exactly as
passed, while node resolves it to an absolute path — accept either
shape and the same bundle runs under both engines.

Entry files may start with a `#!` hashbang — mikro strips it per the
spec before parsing.

## 3. Check it

```sh
./mikro --check bundle.mjs
# bundle.mjs: profile ok
```

`--check` is parse-only: it compiles the file and verifies the frozen
ES2026 profile without executing anything. If your code uses
something outside the profile, you get the refusal with the exact
line — never a misparse:

```text
mikro: 14: SyntaxError: dynamic import is not in the Mikro profile — only a single literal builtin specifier is accepted (runtime-resolved loading is out permanently)
```

Run `--check` in CI, right after the bundling step. It costs a few
milliseconds and catches every language-level refusal before any
test does. The same enforcement happens again at runtime — the two
checks are the same list.

The complete exclusion list lives in
[the README](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run).

## 4. Run it

```sh
./mikro bundle.mjs
PORT=8080 ./mikro bundle.mjs --verbose
```

Everything after the bundle path lands in `process.argv` with Node's
shape (`argv[0]` is the runtime name, `argv[1]` is the bundle as
passed, your arguments follow). Environment variables read normally
through `process.env`. The process is single-threaded; if you need
concurrency, run more processes.

Smoke-test a route:

```sh
curl -si http://127.0.0.1:8080/
```

### Knobs baked into the binary

Mikro reads a small, fixed set of environment variables of its own.
Everything else passes through to `process.env` unchanged.

| Variable | Default | Meaning |
| --- | --- | --- |
| `MIKRO_HTTPS_MAP` | unset | `https://` → `host=ip:port[,host=ip:port...]` map for outbound fetch. Unmapped hosts fail closed. |
| `MIKRO_MAX_REQUEST_BYTES` | `4194304` (4 MB) | Cap on an inbound request body. A `Content-Length` header over the cap is refused with `413` before any body byte is read; a body that grows past the cap mid-stream is also refused with `413`. Decimal bytes, inclusive range 1024–1073741824. Anything else is a loud refusal at boot — mikro exits `2` with a message on stderr. |

```sh
MIKRO_MAX_REQUEST_BYTES=16777216 ./mikro bundle.mjs   # 16 MB bodies
```

For a full walkthrough of what a real service looks like — routes,
durable state, an HMAC-verified webhook, JSONL export — follow
[the tour](../tour/). The demo's source is ordinary multi-file ESM;
only the committed bundle is what mikro runs.

## Serving HTTPS

The binary contains no TLS, on purpose. Both directions work without
changing your code — the TLS lives outside the process.

**Inbound** (clients calling your service over HTTPS): terminate TLS
at a proxy in front of mikro — Caddy, nginx, or your platform's edge.
Mikro serves plain `http://` on loopback or a private interface. This
is the standard reverse-proxy shape; nothing mikro-specific.

**Outbound** (your code calling `https://` URLs with `fetch`): the
fetch implementation is `http://` only, and `https://` rides
`MIKRO_HTTPS_MAP` — a map from remote hostname to a local TLS
forwarder:

```sh
MIKRO_HTTPS_MAP=api.example.com=127.0.0.1:9443 ./mikro bundle.mjs
```

The rules of the map:

- Entries are `host=target:port`, comma-separated, up to 16 entries
- The target must be a numeric IPv4 address or `localhost`, port
  1–65535 (no DNS, so the dial never quietly depends on a resolver)
- `*` may appear once as a catch-all
- The `Host` header keeps the original hostname (and port, unless it
  was 443), so one forwarder can route per destination
- Fail-closed: no map, an unmapped host, or a malformed map is a
  loud fetch error, never a silent downgrade to plaintext

Concretely, one remote host via stunnel in client mode:

```ini
; /etc/stunnel/stunnel.conf — TLS terminates here, not in mikro
client = yes
verifyChain = yes
CAfile = /etc/ssl/certs/ca-certificates.crt
checkHost = api.example.com

[mikro-https]
accept  = 127.0.0.1:9443
connect = api.example.com:443
```

Any local TLS forwarder works the same way: it owns the TLS, the
certificate verification, and the connection to the remote — mikro
just refuses to pretend plaintext is TLS. One forwarder per
destination host, one map entry each. For many hosts, `*` plus a
forwarder that routes by `Host` header (mikro always sends the
original authority) covers the whole outbound surface.

## 5. Deploy it

You ship two files: the binary and the bundle. That is the entire
artifact set — no runtime install, no `node_modules`, no base image
dependencies.

```sh
scp mikro bundle.mjs user@server:/opt/myapp/
```

A systemd unit:

```ini
[Unit]
Description=myapp (mikro)
After=network.target

[Service]
ExecStart=/opt/myapp/mikro /opt/myapp/bundle.mjs
Environment=PORT=8080
Restart=on-failure

[Install]
WantedBy=multi-user.target
```

Or a container from scratch — the static Linux binary needs no libc
and no files from the image:

```dockerfile
FROM scratch
COPY mikro /mikro
COPY bundle.mjs /bundle.mjs
ENTRYPOINT ["/mikro", "/bundle.mjs"]
```

Notes that pay off in practice:

- **Cross-compile from anywhere.** `make static` and `make
  static-arm64` build both Linux targets from a dev box (musl-gcc /
  zig cc); or download both release artifacts and stop building
  entirely.
- **Pin the bundle in CI.** Build it with one pinned esbuild version,
  run `mikro --check` and your mikro test lane (see below) on every
  push — the same commits that pass on Node are the ones you deploy.
- **Don't put it on the public internet raw.** No TLS in the binary
  means terminate at a proxy, and see
  [Security](https://github.com/mikaelvesavuori/mikro/blob/main/SECURITY.md)
  for the maturity statement before production secrets.

## When not to use it

Heavy JS compute, raw request throughput, worker threads, the streams
API, `Intl`, in-process TLS — those are Node's job. The
[comparison page](../reference/comparison/) and the
[benchmarks](../reference/benchmarks/) name the exact tiers, losses
included.

## Next steps

- [Testing your app on Mikro](../guides/testing-your-bundle/) — add a
  small node-vs-mikro lane to your package; two reference packages
  ship the recipe.
- [What mikro supports](../reference/supported/) — the language and
  builtin surface, in plain terms.
- [The exclusion list of record](https://github.com/mikaelvesavuori/mikro/blob/main/README.md#what-mikro-doesnt-run)
  — every refusal, with its exact error text.
- [Deviations](https://github.com/mikaelvesavuori/mikro/blob/main/docs/deviations.md)
  — every intentional difference from Node, mapped to source.
