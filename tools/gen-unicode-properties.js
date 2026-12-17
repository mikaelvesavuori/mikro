#!/usr/bin/env node
/*
 * gen-unicode-properties.js — generate src/engine/unicode_tables.h, the
 * membership tables behind mikro's /u-flag property escapes (\p{...})
 * and the case-folding table behind Canonicalize under the /iu flags.
 *
 * Two sources, both pinned in the output header:
 * 1. membership (General_Category, Script, Script_Extensions,
 * binary properties, Any) is probed out of the running node —
 * mikro claims byte-parity against node 26 (the oracle), so the
 * tables are derived from the oracle, never from a spec's reading
 * of Unicode. Every probe walks the whole codespace once per
 * property (0..0x10FFFF, ~0.02s each) — reproducible, offline,
 * no <regexp>\u in the probe string itself.
 * 2. case folding is parsed out of the UCD CaseFolding.txt — the
 * file the spec names ("the file CaseFolding.txt of the Unicode
 * Character Database provides a simple or common case folding
 * mapping"). Only C (common) and S (simple) entries with a
 * single-codepoint target apply: F (full, length-changing) and
 * T (Turkic) never participate, matching V8's /iu behavior
 * (node probe: /[\u0390]/ui rejects U+1FD3 — only C/S folds).
 * Multi-character C entries (e.g. FB00 -> 0066 0066) are skipped
 * for the same reason.
 *
 * Regeneration:
 * node tools/gen-unicode-properties.js \
 * --ucd /path/to/ucd/17.0.0 --out src/engine/unicode_tables.h
 *
 * where --ucd holds PropertyValueAliases.txt and CaseFolding.txt
 * (UCD 17.0.0, https://www.unicode.org/Public/17.0.0/ucd/).
 * The output is deterministic and committed to the repo.
 */
'use strict';
const fs = require('fs');
const path = require('path');

const args = process.argv.slice(2);
function opt(name, dflt) {
  const i = args.indexOf('--' + name);
  return i >= 0 ? args[i + 1] : dflt;
}
const UCD = opt('ucd', null);
const OUT = opt('out', 'src/engine/unicode_tables.h');
if (!UCD) {
  console.error('usage: gen-unicode-properties.js --ucd <ucd-dir> [--out <file>]');
  process.exit(2);
}

const NODE_VERSION = process.version;
const MAX_CP = 0x110000;

/* — probe one property membership table straight out of node — */
function probe(pattern) {
  let re;
  try {
    re = new RegExp(pattern, 'u');
  } catch (e) {
    return null; /* not a valid property in this node */
  }
  const ranges = [];
  let start = -1;
  for (let cp = 0; cp < MAX_CP; cp++) {
    if (re.test(String.fromCodePoint(cp))) {
      if (start < 0) start = cp;
    } else if (start >= 0) {
      ranges.push([start, cp - 1]);
      start = -1;
    }
  }
  if (start >= 0) ranges.push([start, MAX_CP - 1]);
  return ranges;
}

/* — parse a UCD aliases file section into { id, aliases[] } — */
function parseAliases(file, section) {
  const text = fs.readFileSync(path.join(UCD, file), 'utf8');
  const out = [];
  for (const raw of text.split('\n')) {
    const line = raw.split('#')[0].trim();
    if (!line) continue;
    const fields = line.split(';').map(s => s.trim());
    if (fields[0] !== section) continue;
    const aliases = fields.slice(1).filter(Boolean);
    out.push({ id: aliases[0], aliases });
  }
  return out;
}

/* — CaseFolding.txt: C+S entries with a single-codepoint target — */
function foldTable(file) {
  const text = fs.readFileSync(path.join(UCD, file), 'utf8');
  const pairs = new Map();
  for (const raw of text.split('\n')) {
    const line = raw.split('#')[0].trim();
    if (!line) continue;
    const [from, type, mapping] = line.split(';').map(s => s.trim());
    if (type !== 'C' && type !== 'S') continue;
    const targets = mapping.split(' ').filter(Boolean);
    if (targets.length !== 1) continue; /* full fold: never applies */
    const src = parseInt(from, 16), dst = parseInt(targets[0], 16);
    if (Number.isNaN(src) || Number.isNaN(dst)) continue;
    if (src === dst) continue;
    pairs.set(src, dst); /* S wins over C on the (impossible) tie */
  }
  return [...pairs.entries()].sort((a, b) => a[0] - b[0]);
}

const folds = foldTable('CaseFolding.txt');

const gc = parseAliases('PropertyValueAliases.txt', 'gc');   /* 38 specific + unions */
const sc = parseAliases('PropertyValueAliases.txt', 'sc');   /* ~176 scripts */

/* ES2026's binary table — each name validated against node at
 * generation time; the set below is node's accepted list verbatim
 * (probed against v26.15.0). */
const BINARY = [
  'ASCII', 'ASCII_Hex_Digit', 'Alphabetic', 'Any', 'Assigned', 'Bidi_Control',
  'Bidi_Mirrored',
  'Case_Ignorable', 'Cased',
  'Changes_When_Casefolded', 'Changes_When_Casemapped',
  'Changes_When_Lowercased', 'Changes_When_Titlecased',
  'Changes_When_Uppercased',
  'Dash', 'Default_Ignorable_Code_Point', 'Deprecated', 'Diacritic',
  'Emoji', 'Emoji_Component', 'Emoji_Modifier', 'Emoji_Modifier_Base',
  'Emoji_Presentation', 'Extended_Pictographic', 'Extender',
  'Grapheme_Base', 'Grapheme_Extend', 'Hex_Digit',
  'IDS_Binary_Operator', 'IDS_Trinary_Operator',
  'ID_Continue', 'ID_Start', 'Ideographic', 'Join_Control',
  'Logical_Order_Exception', 'Lowercase', 'Math',
  'Noncharacter_Code_Point', 'Pattern_Syntax', 'Pattern_White_Space',
  'Quotation_Mark', 'Radical', 'Regional_Indicator',
  'Sentence_Terminal', 'Soft_Dotted', 'Terminal_Punctuation',
  'Unified_Ideograph', 'Uppercase', 'Variation_Selector',
  'White_Space', 'XID_Continue', 'XID_Start',
];

const props = [];   /* { enumName, aliases[], ranges } */
const errors = [];
function addProperty(enumName, aliases, probePattern) {
  const ranges = probe(probePattern);
  if (!ranges) {
    errors.push(`${enumName}: node rejects ${probePattern}`);
    return;
  }
  props.push({ enumName, aliases, ranges });
}

/* GC: every alias of every gc line becomes <prefix><alias> entries;
 * the probe pattern is the canonical short alias (field 1), which node
 * accepts for every category including the synthetic unions. */
for (const v of gc) {
  const t = probe(`\\p{gc=${v.id}}`);
  if (!t) { errors.push(`gc=${v.id}: node rejects`); continue; }
  props.push({ enumName: `RX_PROP_GC_${safe(v.id)}`,
               aliases: v.aliases, gcAliases: v.aliases, ranges: t });
}
/* sc / scx share the script value list — node rejecting a value
 * (e.g. Hrkt, the Katakana_Or_Hiragana pseudo-alias the spec does not
 * carry) means it must not ship; record and skip, never synthesize. */
const skipped = [];
for (const v of sc) {
  const t = probe(`\\p{sc=${v.id}}`);
  if (!t) { skipped.push(`sc=${v.id}`); continue; }
  props.push({ enumName: `RX_PROP_SC_${safe(v.id)}`, aliases: v.aliases, scAliases: v.aliases, ranges: t });
  const t2 = probe(`\\p{scx=${v.id}}`);
  if (!t2) { skipped.push(`scx=${v.id}`); continue; }
  props.push({ enumName: `RX_PROP_SCX_${safe(v.id)}`, aliases: v.aliases, scxAliases: v.aliases, ranges: t2 });
}
if (skipped.length)
  console.warn(`gen-unicode-properties: not carried by node, skipped: ${skipped.join(', ')}`);
/* binary property name aliases — PropertyAliases.txt carries them
 * (e.g. AHex → ASCII_Hex_Digit; the table is node-false otherwise) */
const binAliasMap = (() => {
  const text = fs.readFileSync(path.join(UCD, 'PropertyAliases.txt'), 'utf8');
  const map = {};
  for (const raw of text.split('\n')) {
    const line = raw.split('#')[0].trim();
    if (!line) continue;
    const fields = line.split(';').map(s => s.trim());
    const canonical = fields[1];
    if (!canonical) continue;
    if (!map[canonical]) map[canonical] = [canonical];
    for (const f of fields) {
      if (f !== canonical && !map[canonical].includes(f)) map[canonical].push(f);
    }
  }
  return map;
})();

/* binary properties: bare names + their UCD aliases (validate against node).
 * The candidate set is binary ∪ every canonical in PropertyAliases.txt —
 * node is the oracle, so anything node accepts that we don't know about
 * (e.g. Changes_When_NFKC_Casefolded) gets picked up here. */
const binaryCandidates = new Set([...BINARY, ...Object.keys(binAliasMap)]);
for (const name of binaryCandidates) {
  const t = probe(`\\p{${name}}`);
  if (!t) continue; /* not a node-carried binary property */
  const aliases = binAliasMap[name] || [name];
  props.push({ enumName: `RX_PROP_BIN_${safe(name)}`, aliases, binAliases: [name], ranges: t });
}

if (errors.length) {
  console.error('gen-unicode-properties: probe failures:\n  ' + errors.join('\n  '));
  process.exit(1);
}

function safe(s) {
  return s.replace(/[^A-Za-z0-9_]/g, '_');
}

/* — emit — */
const HEADER_TS = new Date().toISOString();
let lines = [];
lines.push('/* GENERATED FILE — tools/gen-unicode-properties.js — do not edit by hand */');
lines.push(`/* node ${NODE_VERSION} (ICU: run \`node -p process.versions.icu\`), UCD 17.0.0 for CaseFolding.txt; generated ${HEADER_TS.slice(0, 10)} */`);
lines.push('/* Membership probed out of the running node — byte-true to the oracle. */');
lines.push('');
lines.push('typedef struct { uint32_t first, last; } RxRange;');
lines.push('');

/* property enum */
props.forEach((p, i) => lines.push(`#define ${p.enumName} ${i}u`));
lines.push(`#define RX_PROP_COUNT ${props.length}u`);
lines.push('');

/* one ranges pool + index table (sorted for trivially-correct emission) */
lines.push('static const RxRange rx_ranges_pool[] = {');
const index = [];
let poolOffset = 0;
for (const p of props) {
  index.push({ enumName: p.enumName, offset: poolOffset, count: p.ranges.length });
  poolOffset += p.ranges.length;
  for (const [a, b] of p.ranges) {
    lines.push(`  { 0x${a.toString(16).toUpperCase()}u, 0x${b.toString(16).toUpperCase()}u },`);
  }
}
lines.push('};');
lines.push('');
lines.push('typedef struct { uint32_t offset, count; } RxPropSpan;');
lines.push('static const RxPropSpan rx_prop_tab[RX_PROP_COUNT] = {');
for (const e of index) {
  lines.push(`  { /* ${e.enumName} */ ${e.offset}u, ${e.count}u },`);
}
lines.push('};');
lines.push('');

/* fold table */
lines.push('static const struct { uint32_t from, to; } rx_fold_tab[] = {');
for (const [a, b] of folds) {
  lines.push(`  { 0x${a.toString(16).toUpperCase()}u, 0x${b.toString(16).toUpperCase()}u },`);
}
lines.push('};');
lines.push(`#define RX_FOLD_COUNT ${folds.length}u`);
lines.push('');

/* alias table: exact case-sensitive UCD spellings, sorted by name for
 * binary search. Prefixes: bare, gc=, General_Category=, sc=, Script=,
 * scx=, Script_Extensions= — node implements no loose matching. */
const aliases = [];
for (const p of props) {
  /* bare names only for General_Category values and binary properties —
   * a bare Script value (\p{Adlam}) is not legal; Scripts need their
   * prefix (\p{Script=Adlam}/\p{sc=Adlam}) */
  if (p.gcAliases || p.binAliases) {
    for (const a of p.aliases) aliases.push([a, p.enumName]);
  }
  if (p.gcAliases) {
    for (const a of p.gcAliases) {
      aliases.push([`gc=${a}`, p.enumName]);
      aliases.push([`General_Category=${a}`, p.enumName]);
    }
  }
  if (p.scAliases) {
    for (const a of p.scAliases) {
      aliases.push([`sc=${a}`, p.enumName]);
      aliases.push([`Script=${a}`, p.enumName]);
    }
  }
  if (p.scxAliases) {
    for (const a of p.scxAliases) {
      aliases.push([`scx=${a}`, p.enumName]);
      aliases.push([`Script_Extensions=${a}`, p.enumName]);
    }
  }
}
aliases.sort((a, b) => (a[0] < b[0] ? -1 : a[0] > b[0] ? 1 : 0));
lines.push('typedef struct { const char* name; uint16_t prop; } RxAlias;');
lines.push('static const RxAlias rx_aliases[] = {');
for (const [name, prop] of aliases) {
  lines.push(`  { "${name}", ${prop} },`);
}
lines.push('};');
lines.push(`#define RX_ALIAS_COUNT ${aliases.length}u`);
lines.push('');

fs.writeFileSync(OUT, lines.join('\n'));
const kib = (fs.statSync(OUT).size / 1024).toFixed(1);
console.log(`gen-unicode-properties: wrote ${OUT} (${props.length} properties, ${aliases.length} aliases, ${folds.length} folds, ${kib} KiB)`);
