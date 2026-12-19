#!/usr/bin/env python3
"""Part 1 of the native-length table generator: compute the merged
registry layout (the sSegOff permutation init_runtime builds) and emit
build/native-length-jobs.json: [{idx, seg, name}, ...].

Reads the C sources — never hand-maintain a parallel count."""
import json, re, sys, glob

ROOT = sys.path[0]+'/..'
def text(path): return open(path).read()

host_h = text('src/leaf/host.h')
enum = re.findall(r'^\s*(MREG_[A-Z_0-9]+),(?:\s*/\*|$)', host_h, re.M)
assert enum and enum[-1] != 'MREG_COUNT'
assert 'MREG_COUNT,' not in enum

host_c = text('src/host.c')
# per-enum: either "return kTable;" or "return m_helper(count);" (the
# dispatch block), or "*count = sizeof kTable..." inline form
case_re = re.compile(r'case (MREG_[A-Z_0-9]+):\s*(.*?)(?=\n\s*case |\n\s*default|\n\s*}\n)', re.S)
seg_table = {}
for m in case_re.finditer(host_c):
    body = m.group(2)
    if re.search(r'\*count = 0\b', body):
        seg_table[m.group(1)] = ('zero', None)   # explicit count-0 arm (GLOBALTHIS, DNS, NUMBER_GLOBAL)
        continue
    tbl = re.search(r'return (k[A-Za-z_0-9]+)\b', body)
    helper = re.search(r'return (m_[a-z_0-9]+)\(count\)', body)
    seg_table[m.group(1)] = ('table', tbl.group(1)) if tbl else ('helper', helper.group(1) if helper else None)

all_src = [text(p) for p in glob.glob('src/*.c') + glob.glob('src/*/*.c')]

def resolve_helper(helper):
    pat = re.compile(r'const MNativeEntry\* ' + re.escape(helper) + r'\(uint32_t\* count\)')
    for src in all_src:
        m = pat.search(src)
        if m:
            end = src.find('\n}\n', m.start())
            window = src[m.start():end if end != -1 else m.start() + 1500]
            tbl = re.search(r'return (k[A-Za-z_0-9]+)\b', window)
            if tbl: return tbl.group(1)
            if re.search(r'return NULL', window): return None
    raise SystemExit(f'helper {helper}: no table found')

tables = {}
entry_re = re.compile(r'static const MNativeEntry (k[A-Za-z_0-9]+)\[\]\s*=\s*\{(.*?)\};', re.S)
for src in all_src:
    for m in entry_re.finditer(src):
        entries = re.findall(r'\{\s*"([^"]*)"\s*,\s*[A-Za-z_0-9]+\s*\}', m.group(2))  #   fix: the fn-stratum fpproto resident carries the empty name
        tables[m.group(1)] = entries

merged = []
layout = []
off = 0
for seg in enum:
    kind, what = seg_table.get(seg, ('table', 'kEmptyNatives'))
    if what is None and kind != 'zero': what = 'kEmptyNatives'
    if kind == 'zero':
        ents = []     # the switch says *count = 0 — zero residents
        tbl = 'kEmptyNatives'
    else:
        tbl = what if kind == 'table' else resolve_helper(what)
        ents = [] if tbl is None else tables.get(tbl)
    if ents is None: raise SystemExit(f'{seg}: unknown table {tbl}')
    layout.append((seg, tbl, len(ents)))
    for e in ents:
        merged.append({'seg': seg, 'name': e})
    off += len(ents)

print(f'{len(merged)} residents in merged order (cap 760 check: {off})')
if off > 760: raise SystemExit('merged registry exceeds the Mikro profile bound')

with open('build/native-length-jobs.json', 'w') as f:
    json.dump(merged, f)
print('build/native-length-jobs.json written')
