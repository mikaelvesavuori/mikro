/* fs {mode} honoring — node's creation-only law (applies at open/mkdir
 * with O_CREAT semantics; an existing file's mode is untouched), plus the
 * octal-string mode node parses ('600' → 0x180). Pins both the sync and
 * promises faces and process.cwd, added alongside. Byte-diffed against
 * the Node 26 oracle. Byte-pinned: test/fs-mode.expected. */
import {
  appendFileSync, writeFileSync, statSync, mkdirSync, rmSync
} from 'node:fs';
import { join } from 'node:path';
import { appendFile, writeFile, mkdir, open } from 'node:fs/promises';

console.log('cwd', typeof process.cwd === 'function' && process.cwd().length > 0);

const T = '/tmp/mikro-corpus-fs-mode';
rmSync(T, { recursive: true, force: true });
mkdirSync(T, { recursive: true });

appendFileSync(join(T, 'asecret'), 'jwt', { mode: 0x1A0 });
console.log('appendFileSync mode', (statSync(join(T, 'asecret')).mode & 0x1FF).toString(8));

writeFileSync(join(T, 'secret'), 'jwt', { mode: 0x180 });
console.log('writeFileSync mode', (statSync(join(T, 'secret')).mode & 0x1FF).toString(8));

mkdirSync(join(T, 'sub'), { mode: 0x1C0 });
console.log('mkdirSync mode', (statSync(join(T, 'sub')).mode & 0x1FF).toString(8));

const fh = await open(join(T, 'opened'), 'wx', 0x180);
await fh.writeFile('tok');
await fh.close();
console.log('promises open mode', (statSync(join(T, 'opened')).mode & 0x1FF).toString(8));

await writeFile(join(T, 'psecret'), 'tok2', { mode: 0x1A0 });
console.log('promises writeFile mode', (statSync(join(T, 'psecret')).mode & 0x1FF).toString(8));

await mkdir(join(T, 'psub'), { mode: 0x1C8 });
console.log('promises mkdir mode', (statSync(join(T, 'psub')).mode & 0x1FF).toString(8));

await appendFile(join(T, 'apsecret'), 'tok', { mode: 0x180 });
console.log('promises appendFile mode', (statSync(join(T, 'apsecret')).mode & 0x1FF).toString(8));

// node's creation-only law: rewriting an existing file keeps its mode
writeFileSync(join(T, 'secret'), 'x', { mode: 0x1FF });
console.log('rewrite keeps mode', (statSync(join(T, 'secret')).mode & 0x1FF).toString(8));

// octal string mode
writeFileSync(join(T, 'str'), 'y', { mode: '600' });
console.log('string mode', (statSync(join(T, 'str')).mode & 0x1FF).toString(8));

rmSync(T, { recursive: true, force: true });
console.log('fs-mode done');
