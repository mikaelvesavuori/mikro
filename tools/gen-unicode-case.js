#!/usr/bin/env node
/*
 * gen-unicode-case.js — generate src/engine/unicode_case_tables.h, the full
 * case-mapping tables behind String.prototype.toUpperCase/toLowerCase
 * (and the toLocale* twins, which share them).
 *
 * Two sources, both from UCD 17.0.0 (pinned in the output header):
 * 1. UnicodeData.txt — the simple 1:1 case mappings (fields 12/14).
 * 2. SpecialCasing.txt — the unconditional (locale-insensitive) full
 * mappings, which override the simple mapping for the same code
 * point in the same direction (00DF: simple upper = 0053, full
 * upper = 0053 0053). Conditional entries (Final_Sigma, 03A3)
 * are excluded — the conditional lives in src/engine/obj-string.c next to
 * the Final_Sigma handling.
 *
 * Payload order is UTF-16 code units; astral mappings encode as two
 * units. Regeneration:
 * node tools/gen-unicode-case.js --ucd build/ucd --out src/engine/unicode_case_tables.h
 */
'use strict';
const fs = require('fs');
const path = require('path');

const args = process.argv.slice(2);
function opt(name, dflt) {
  const i = args.indexOf('--' + name);
  return i >= 0 ? args[i + 1] : dflt;
}
const UCD = opt('ucd', path.join(__dirname, '..', 'build', 'ucd'));
const OUT = opt('out', path.join(__dirname, '..', 'src', 'unicode_case_tables.h'));

function utf16Units(cps) {
  const out = [];
  for (let cpRaw of cps) {
    if (cpRaw < 0x10000) { out.push(cpRaw); continue; }
    cpRaw -= 0x10000;
    out.push(0xD800 + (cpRaw >> 10), 0xDC00 + (cpRaw & 0x3FF));
  }
  return out;
}

/* UnicodeData.txt: simple 1:1 mappings (empty field = identity) */
const simple = new Map(); /* cp -> mapped cp */
for (const raw of fs.readFileSync(path.join(UCD, 'UnicodeData.txt'), 'utf8').split('\n')) {
  if (!raw) continue;
  const f = raw.split(';');
  const cp = parseInt(f[0], 16);
  for (const [dir, field] of [['upper', 12], ['lower', 13]]) {
    const v = (f[field] || '').trim();
    if (!v) continue;
    const dst = parseInt(v, 16);
    if (dst !== cp) simple.set(dir + ':' + cp, dst);
  }
}

/* SpecialCasing.txt: unconditional full mappings override simple */
for (const raw of fs.readFileSync(path.join(UCD, 'SpecialCasing.txt'), 'utf8').split('\n')) {
  if (!raw || raw.startsWith('#')) continue;
  const body = raw.split('#', 1)[0];
  const f = body.split(';');
  if (f.length < 4) continue;
  if (f.length > 4 && f[4].trim()) continue; /* conditional — excluded */
  const cp = parseInt(f[0].trim(), 16);
  const lo = f[1].trim().split(/\s+/).filter(Boolean).map((x) => parseInt(x, 16));
  const up = f[3].trim().split(/\s+/).filter(Boolean).map((x) => parseInt(x, 16));
  simple.set('lower:' + cp, lo);
  simple.set('upper:' + cp, up);
}

function emit(dir) {
  const entries = [];
  for (const [k, v] of simple) {
    const [d, cpS] = k.split(':');
    if (d !== dir) continue;
    const cp = parseInt(cpS, 10);
    const cps = Array.isArray(v) ? v : [v];
    const units = utf16Units(cps);
    entries.push({ cp, units });
  }
  entries.sort((a, b) => a.cp - b.cp);
  const payload = [];
  const rows = entries.map((e) => {
    const off = payload.length;
    for (const u of e.units) payload.push(u);
    return { cp: e.cp, off, len: e.units.length };
  });
  return { rows, payload };
}

const L = emit('lower');
const U = emit('upper');

const out = [];
out.push('/* generated — do not edit; node tools/gen-unicode-case.js --ucd build/ucd --out src/engine/unicode_case_tables.h */');
out.push('/* UCD 17.0.0: full locale-insensitive case mappings. SpecialCasing.txt');
out.push(' * unconditional entries override UnicodeData.txt simple mappings.');
out.push(' * Final_Sigma (U+03A3) is EXCLUDED here — the conditional lives in');
out.push(' * src/engine/obj-string.c. Table order is binary-search ascending by cp. */');
out.push('typedef struct { uint32_t cp; uint32_t off; uint8_t len; } UcCaseMapEnt;');
out.push('');
function emitDir(name, E) {
  out.push(`static const uint16_t uc_case_${name}_payload[] = {`);
  for (let i = 0; i < E.payload.length; i += 12)
    out.push('    ' + E.payload.slice(i, i + 12).map((u) => '0x' + u.toString(16).toUpperCase().padStart(4, '0')).join(', ') + ',');
  out.push('};');
  out.push(`static const UcCaseMapEnt uc_case_${name}_map[] = {`);
  for (let i = 0; i < E.rows.length; i += 4) {
    const cells = E.rows.slice(i, i + 4).map(
      (r) => `{ 0x${r.cp.toString(16).toUpperCase()}u, ${r.off}u, ${r.len}u }`);
    out.push('    ' + cells.join(', ') + ',');
  }
  out.push('};');
  out.push(`#define UC_CASE_${name.toUpperCase()}_MAP_LEN ${E.rows.length}u`);
  out.push('');
}
emitDir('lower', L);
emitDir('upper', U);
fs.writeFileSync(OUT, out.join('\n') + '\n');
console.log('uc_case_lower_map:', L.rows.length, 'entries,', L.payload.length, 'payload units');
console.log('uc_case_upper_map:', U.rows.length, 'entries,', U.payload.length, 'payload units');
console.log('written:', OUT);
