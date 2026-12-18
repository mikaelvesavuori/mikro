import {
  appendFileSync, writeFileSync, readFileSync, existsSync, unlinkSync,
  accessSync, chmodSync, renameSync, copyFileSync, statSync, rmSync, mkdirSync
} from 'node:fs';
import {
  readdir, rm, appendFile, access, chmod, copyFile, writeFile
} from 'node:fs/promises';
import { join } from 'node:path';

const T = '/tmp/mikro-corpus-fs-ext';
rmSync(T, { recursive: true, force: true });
mkdirSync(join(T, 'sub'), { recursive: true });

const f1 = join(T, 'a.txt');
appendFileSync(f1, 'one\n');
appendFileSync(f1, 'two\n');
console.log('appendFileSync', readFileSync(f1, 'utf8').trim().replace(/\n/g, '|'));

writeFileSync(f1, 'keep\n', { flag: 'w' });
writeFileSync(f1, 'append\n', { flag: 'a' });
console.log('writeFileFlag', readFileSync(f1, 'utf8').trim().replace(/\n/g, '|'));

try { accessSync(join(T, 'nope')); } catch (e) { console.log('accessSync ENOENT', e.code); }
try { unlinkSync(join(T, 'nope')); } catch (e) { console.log('unlinkSync ENOENT', e.code); }
console.log('accessSync ok', accessSync(f1) === undefined);

chmodSync(f1, 0x180);
console.log('chmodSync', (statSync(f1).mode & 0x1FF) === 0x180);
renameSync(f1, f1 + '.renamed');
console.log('renameSync', existsSync(f1 + '.renamed') && !existsSync(f1));

const f4 = join(T, 'copy');
copyFileSync(f1 + '.renamed', f4);
console.log('copyFileSync', readFileSync(f4, 'utf8') === readFileSync(f1 + '.renamed', 'utf8'));
try { copyFileSync(f1 + '.renamed', f4, 1); } catch (e) { console.log('copyFileSync EXCL', e.code); }

const names = await readdir(T);
console.log('readdir', names.sort().join(','));
const dirents = await readdir(T, { withFileTypes: true });
console.log('readdirDirent', dirents.find((d) => d.name === 'sub').isDirectory());
await rm(join(T, 'sub'), { recursive: true, force: true });
console.log('rm', !existsSync(join(T, 'sub')));

const f5 = join(T, 'promises');
await appendFile(f5, 'aa\n');
await appendFile(f5, 'bb\n');
console.log('appendFile', readFileSync(f5, 'utf8').trim().replace(/\n/g, '|'));
await access(f5);
console.log('access', true);
await chmod(f5, 0x1A0);
console.log('chmod', (statSync(f5).mode & 0x1FF) === 0x1A0);
await writeFile(f5, 'via flag\n', { flag: 'a' });
console.log('writeFile flag', readFileSync(f5, 'utf8').trim().replace(/\n/g, '|'));
const f7 = join(T, 'fspcopy');
await copyFile(f5, f7);
console.log('copyFile', readFileSync(f7, 'utf8') === readFileSync(f5, 'utf8'));

rmSync(T, { recursive: true, force: true });
console.log('fs-ext done');
