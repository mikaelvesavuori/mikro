// The mikroconf demand driver — census twin: the config
// package (node:fs in its import list; this driver exercises the
// pure-object + argv paths — the fs face stays with the bundle-gate
// family). Shapes follow the package's real option schema
// ({flag, path, validator?, isFlag?}) and validator laws.
const conf = new MikroConf({
  config: { app: { name: "Pi", port: 3800 }, feature: { tls: false } },
  options: [
    { flag: "--port", path: "app.port", validator: (v) => typeof v === "string" && !isNaN(Number(v)) },
    { flag: "--name", path: "app.name", validator: (v) => typeof v === "string" },
    { flag: "--tls", path: "feature.tls", isFlag: true }
  ],
  args: ["--port", "4001", "--name", "Renamed", "--tls"]
});
console.log("get:", JSON.stringify(conf.get()));
console.log("value:", conf.getValue("app.port"), conf.getValue("app.name"), conf.getValue("feature.tls"), conf.getValue("missing.x", "fallback"));
conf.setValue("app.name", "SetLater");
console.log("after-set:", JSON.stringify(conf.get()));
conf.setValue("feature.cache", { ttl: 60 });
console.log("deep:", JSON.stringify(conf.getValue("feature")));
console.log("help:", conf.getHelpText().length > 0 ? "present" : "empty");

// a validator refusing a CLI value: the option is skipped (with a
// stderr note — not captured by the gate) and the default survives
const rejected = new MikroConf({
  config: { app: { port: 80 } },
  options: [{ flag: "--port", path: "app.port", validator: () => false }],
  args: ["--port", "9999"]
});
console.log("rejected:", rejected.getValue("app.port"));

// the target schema's validators ({path, validator, message}):
// string-returning verdicts, autoValidate runs during get()
let schemaThrew = "";
try {
  const schemaconf = new MikroConf({
    config: { app: { port: 4000 } },
    validators: [{ path: "app.port", validator: (v) => v > 1000 || "port must exceed 1000", message: "bad port" }]
  });
  console.log("schema-ok:", JSON.stringify(schemaconf.get()));
  const badconf = new MikroConf({
    config: { app: { port: 80 } },
    autoValidate: false,
    validators: [{ path: "app.port", validator: (v) => v > 1000 || "port must exceed 1000", message: "bad port" }]
  });
  try {
    badconf.get();
    console.log("schema-bad: no-throw");
  } catch (e) {
    console.log("schema-bad:", e.constructor.name, "|", e.message.split("\n")[0]);
  }
} catch (e) {
  schemaThrew = e.message.split("\n")[0];
  console.log("schema-threw:", schemaThrew);
}

// autoValidate off: construction tolerates and validate() on demand
try {
  new MikroConf({
    config: { q: 1 },
    autoValidate: false,
    validators: [{ path: "q", validator: (v) => v > 5 || "q must exceed 5", message: "bad q" }]
  });
  console.log("lazy: no-throw");
} catch (e) {
  console.log("lazy:", e.constructor.name, "|", e.message.split("\n")[0]);
}

// ── The fs-loading face ──
// configFilePath loads a JSON file; merge order is defaults ← file ←
// explicit config ← CLI args. The fixture prints the package's own
// "Loaded configuration from" line (stdout, identical in both engines).
const fileconf = new MikroConf({
  configFilePath: "test/mikroconf-gate/fixture-config.json",
  config: { app: { name: "OverrideName" } },
  options: [{ flag: "--env", path: "app.env", defaultValue: "prod" }],
  args: []
});
console.log("file:", JSON.stringify(fileconf.get()));
console.log("file-value:", fileconf.getValue("app.port"), fileconf.getValue("app.name"), fileconf.getValue("feature.cache.ttl"), fileconf.getValue("app.env"));

const missing = new MikroConf({
  configFilePath: "test/mikroconf-gate/no-such-config-file.json",
  config: { app: { port: 1234 } }
});
console.log("missing:", JSON.stringify(missing.get()));
