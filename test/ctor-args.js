'use strict';
// the required-argument law
// for the ctor/call-only natives mikro already ships. Node 26.15.0 oracle.
const t = (name, fn) => {
  try { fn(); console.log(name, "ok"); }
  catch (e) { console.log(name, e.constructor.name); }
};

t("Promise()", () => new Promise());
t("Promise(1)", () => new Promise(1));
t("Promise('x')", () => new Promise("x"));
t("Promise(null)", () => new Promise(null));
t("Promise({})", () => new Promise({}));
t("btoa()", () => btoa());
t("atob()", () => atob());
t("Promise(exec)", () => new Promise(() => {}));
t("btoa('eA==') ok", () => btoa("eA=="));
t("atob('eA==') ok", () => atob("eA=="));
