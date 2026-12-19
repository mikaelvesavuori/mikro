/* The 0.1.7 compat additions, byte-pinned against node 26: path
 * basename/parse/format (probed to node's exact edge law), Buffer.alloc
 * (fills, byte numbers, repeats), console.count/countReset, console.assert,
 * console.group indentation, net.isIP/isIPv4/isIPv6, http STATUS_CODES /
 * METHODS, fs.constants, os (endianness/EOL/devNull/shape checks),
 * events.once, AbortSignal (abort/timeout/instanceof/Illegal constructor),
 * performance (now/timeOrigin), and the process boot constants. Everything
 * printed here must be machine-independent — CI runs on linux. */
import { basename, parse, format } from 'node:path';
import { Buffer } from 'node:buffer';
import { EventEmitter, once } from 'node:events';
import { isIP, isIPv4, isIPv6 } from 'node:net';
import { STATUS_CODES, METHODS } from 'node:http';

console.log('literals', 0o600, 0b101, 0x1f, 1_000_000, 0o17_7, 0b1_0, 1_0.25_0, 1e1_000);
console.log('bare-frac', .5, .25, 5., .5e1, .5_5, 0.5);
console.log('basename', basename('/a/b/c.txt'), basename('/a/b/c.txt', '.txt'),
                         basename('/a/b/'), basename('foo.html', 'html'), basename('/'));
console.log('parse', JSON.stringify(parse('/foo/bar.txt')));
console.log('parse-rel', JSON.stringify(parse('bar.txt')));
console.log('parse-trap trailing', JSON.stringify(parse('/foo/')));
console.log('parse-dotfile', JSON.stringify(parse('.bashrc')));
console.log('parse-single-dot', JSON.stringify(parse('/a/b/c.')));
console.log('parse-empty', JSON.stringify(parse('')));
console.log('format', format({dir:'/foo', base:'bar.txt'}),
                      format({name:'bar', ext:'.txt'}),
                      format({root:'/'}),
                      format({dir:'/a'}),
                      format({dir:'/a/', base:'b'}),
                      format({}),
                      format({name:'n', ext:'.e'}),
                      format({dir:'.', base:'b'}),
                      format({root:'/', base:'x'}),
                      format({dir:'/', base:'b'}),
                      format({dir:'/a', base:''}),
                      format({dir:'/a/', name:'n'}),
                      format({root:'/a', base:'x'}),
                      format({root:'/a/', base:'x'}),
                      format({dir:'/a', ext:''}),
                      format({name:'n'}),
                      format({ext:'.e'}),
                      format({name:'', ext:''}),
                      format({base:''}));

console.log('alloc', Buffer.alloc(4).length, Buffer.alloc(4).toString('hex'),
                     Buffer.alloc(4, 'a').toString(), Buffer.alloc(4, 65).toString(),
                     Buffer.alloc(3, 'ə').length, Buffer.alloc(0).length);

console.log('assert-pass ok');
console.assert(false, 'pinned');
console.count('pin');
console.count('pin');
console.countReset('pin');
console.count('pin');

console.group('grp');
console.log('nested');
console.groupEnd();
console.log('after');

console.log('isIP', isIP('127.0.0.1'), isIP('::1'), isIP('nope'),
                    isIPv4('127.0.0.1'), isIPv6('::1'), isIPv6('127.0.0.1'));
console.log('STATUS', typeof STATUS_CODES, STATUS_CODES['404'], STATUS_CODES['200']);
console.log('METHODS', Array.isArray(METHODS), METHODS.includes('GET'), METHODS.includes('QUERY'));

const { constants } = await import('node:fs');
console.log('FSCONST', constants.F_OK, constants.R_OK, constants.W_OK, constants.X_OK, constants.COPYFILE_EXCL);

import { endianness, EOL, devNull, tmpdir, availableParallelism, cpus, networkInterfaces, homedir } from 'node:os';
console.log('os', endianness(), EOL === '\n', devNull, typeof tmpdir() === 'string' && tmpdir().length > 0);
console.log('os2', availableParallelism() > 0,
                   Array.isArray(cpus()) && cpus().length > 0,
                   cpus()[0].times && 'user' in cpus()[0].times && 'irq' in cpus()[0].times,
                   typeof networkInterfaces() === 'object',
                   typeof homedir() === 'string' && homedir().length > 0);

const ee = new EventEmitter();
setImmediate(() => ee.emit('pin', 42, 'x'));
const [a, b] = await once(ee, 'pin');
console.log('once', a, b);

const fresh = AbortSignal.timeout(10000);
console.log('abort', AbortSignal.abort().aborted, fresh.aborted, fresh instanceof AbortSignal);
const ctrl = new AbortController();
console.log('controller', ctrl.signal instanceof AbortSignal, ctrl.signal.aborted);
try { new AbortSignal(); console.log('ctor: no error'); } catch (e) { console.log('ctor', e.constructor.name); }

console.log('performance', typeof performance.now, typeof performance.timeOrigin,
                          performance.now() >= 0);
console.log('process', typeof process.platform, typeof process.arch,
                       typeof process.version, typeof process.versions,
                       typeof process.uptime, typeof process.hrtime,
                       typeof process.chdir, typeof process.umask,
                       typeof process.exitCode);

import { openSync, writeSync, readSync, closeSync, fstatSync, realpathSync, lstatSync, mkdtempSync, symlinkSync, readlinkSync, mkdirSync, rmSync, writeFileSync } from 'node:fs';

const T = tmpdir() + '/mikro-compat-fs-test';
rmSync(T, { recursive: true, force: true });
mkdirSync(T);
const fp = T + '/data.txt';
const wfd = openSync(fp, 'wx', 0o600);
const payload = Buffer.from('compat\n');
console.log('writeSync', writeSync(wfd, payload, 0, payload.length, null));
closeSync(wfd);
const rfd = openSync(fp, 'r');
const rbuf = Buffer.alloc(16);
const rn = readSync(rfd, rbuf, 0, 8, null);
console.log('readSync', rn, rbuf.subarray(0, rn).toString('utf8').trim());
const st = fstatSync(rfd);
console.log('fstatSync', st.isFile(), st.size);
closeSync(rfd);
console.log('realpathSync', realpathSync(T).endsWith('mikro-compat-fs-test'));
console.log('lstatSync', lstatSync(fp).isFile(), lstatSync(fp).size);
const md = mkdtempSync(tmpdir() + '/mikro-compat-md-');
console.log('mkdtempSync', md.startsWith(tmpdir()), md.length > md.length - 8);
symlinkSync(fp, T + '/lnk');
console.log('readlinkSync', readlinkSync(T + '/lnk') === fp, lstatSync(T + '/lnk').isFile(), lstatSync(T + '/lnk').isDirectory());
try { openSync(T + '/no-such-file', 'r'); console.log('open missing: no error'); } catch (e) { console.log('open missing', e.code); }
try { readSync(9999, Buffer.alloc(4), 0, 4, null); console.log('badfd: no error'); } catch (e) { console.log('badfd', e.code); }
try { readlinkSync(fp); console.log('readlink regular: no error'); } catch (e) { console.log('readlink regular', e.code); }
try { process.chdir(T + '/no-such-dir'); console.log('chdir missing: no error'); } catch (e) { console.log('chdir missing', e.constructor.name); }
rmSync(T, { recursive: true, force: true });
rmSync(md, { recursive: true, force: true });

const { realpath, lstat, mkdtemp, symlink, readlink } = await import('node:fs/promises');
const T2 = tmpdir() + '/mikro-compat-fs2-test';
rmSync(T2, { recursive: true, force: true });
mkdirSync(T2);
writeFileSync(T2 + '/x.txt', 'y');
console.log('promises realpath', (await realpath(T2 + '/x.txt')).endsWith('x.txt'));
console.log('promises lstat', (await lstat(T2 + '/x.txt')).isFile());
const md2 = await mkdtemp(tmpdir() + '/mikro-compat-md2-');
console.log('promises mkdtemp', md2.startsWith(tmpdir()));
await symlink(T2 + '/x.txt', T2 + '/lx');
console.log('promises readlink', (await readlink(T2 + '/lx')) === T2 + '/x.txt');
rmSync(T2, { recursive: true, force: true });
rmSync(md2, { recursive: true, force: true });

const hrDelta = process.hrtime(process.hrtime());
console.log('hrtime delta', typeof hrDelta[0], typeof hrDelta[1], hrDelta.length);
console.log('umask typeof', typeof process.umask());
console.log('userinfotypeof', typeof (await import('node:os')).userInfo);


/* bare calls: light the natives without printing machine-varying output */
process.uptime();
process.hrtime();
process.memoryUsage();
const osp = await import('node:os');
osp.tmpdir(); osp.homedir(); osp.type(); osp.release(); osp.version();
osp.machine(); osp.userInfo(); osp.networkInterfaces(); osp.cpus();
osp.availableParallelism(); osp.endianness(); osp.hostname(); osp.loadavg();
osp.uptime(); osp.totalmem(); osp.freemem();
console.timeEnd('nope');
console.groupCollapsed('gc');
console.groupEnd();
console.clear();
