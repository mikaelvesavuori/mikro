// FileHandle positional read/write/stat — the full-fidelity twin of
// readSync/writeSync/fstatSync for the async fs surface. No line
// streaming: bounded positional reads are the supported idiom for
// growing files (mikro has no node streams by design).
import { open } from 'node:fs/promises';
import { writeFileSync, chmodSync, rmSync, mkdirSync } from 'node:fs';
import { join } from 'node:path';

const T = '/tmp/mikro-corpus-fs-handle';
rmSync(T, { recursive: true, force: true });
mkdirSync(T, { recursive: true });
const f = join(T, 'probe.txt');
writeFileSync(f, 'alpha\nbeta\ngamma\n');
chmodSync(f, 0o644);

const h = await open(f, 'r');
const buf = Buffer.alloc(5);
const r1 = await h.read(buf, 0, 5, 0);
console.log('read@0', r1.bytesRead, JSON.stringify(buf.toString()));
const r2 = await h.read(buf, 0, 5, 6);
console.log('read@6', r2.bytesRead, JSON.stringify(buf.toString()));
const r3 = await h.read(buf, 0, 5, 100);
console.log('read@eof', r3.bytesRead);
await h.close();

const w = await open(f, 'r+');
const out = Buffer.from('delta');
const w1 = await w.write(out, 0, 5, 0);
console.log('write@0', w1.bytesWritten, JSON.stringify(out.toString()));
const w2 = await w.write('eps!!', 6, 'utf8');
console.log('writeStr@6', w2.bytesWritten, JSON.stringify(w2.buffer));
const w3 = await w.write('ZZ');
console.log('writeStrFdPos', w3.bytesWritten);
await w.close();

const after = Buffer.alloc(20);
const h2 = await open(f, 'r');
await h2.read(after, 0, 20, 0);
await h2.close();
console.log('after', JSON.stringify(after.toString('utf8').replace(/\0+$/g, '')));

const h3 = await open(f, 'r');
const st = await h3.stat();
console.log('stat', st.isFile(), st.size, (st.mode & 0o777) === 0o644);
await h3.close();
rmSync(T, { recursive: true, force: true });
