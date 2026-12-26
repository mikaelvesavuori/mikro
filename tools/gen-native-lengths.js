#!/usr/bin/env node
// Part 2 of the native-length generator: probe Node 26 for every resident
// native's spec `.length` and emit src/engine/native-lengths.h — a checked-in
// int8 table indexed by the merged registry order (init_runtime's sSegOff;
// part 1 computed it from the C sources). -1 = internal/host resident with
// no node twin in slice: the face law plants nothing (no guessing).
//
// Regenerate: python3 tools/gen-native-lengths-merged.py && node tools/gen-native-lengths.js

import { createRequire } from 'node:module';
import { readFileSync, writeFileSync } from 'node:fs';

const req = createRequire(import.meta.url);
const jobs = JSON.parse(readFileSync('build/native-length-jobs.json', 'utf8'));

// path recipes: dotted segments from a root expression; a terminal
// accessor getter reads the accessor fn's length (always 0 spec).
// @@-prefixed members are well-known symbols on the path expression.
const sym = (name) => {
  const m = {
    match: Symbol.match, replace: Symbol.replace, search: Symbol.search,
    split: Symbol.split, matchAll: Symbol.matchAll, toStringTag: Symbol.toStringTag,
    toPrimitive: Symbol.toPrimitive, iterator: Symbol.iterator, species: Symbol.species,
    asyncIterator: Symbol.asyncIterator, dispose: Symbol.dispose, asyncDispose: Symbol.asyncDispose,
  }[name];
  if (!m) throw new Error('unknown symbol member ' + name);
  return m;
};

const ROOTS = {
  'console': () => console,
  'process': () => process,
  'Math': () => Math, 'JSON': () => JSON, 'Object': () => Object,
  'Array': () => Array, 'Array.prototype': () => Array.prototype,
  'Object.prototype': () => Object.prototype,
  'Boolean': () => Boolean, 'Boolean.prototype': () => Boolean.prototype,
  'Number': () => Number, 'Number.prototype': () => Number.prototype,
  'String': () => String, 'String.prototype': () => String.prototype,
  'Symbol': () => Symbol, 'Symbol.prototype': () => Symbol.prototype,
  'Date': () => Date, 'Date.prototype': () => Date.prototype,
  'Promise': () => Promise, 'Promise.prototype': () => Promise.prototype,
  'Map': () => Map, 'Map.prototype': () => Map.prototype,
  'Set': () => Set, 'Set.prototype': () => Set.prototype,
  'WeakMap': () => WeakMap, 'WeakMap.prototype': () => WeakMap.prototype,
  'WeakSet': () => WeakSet, 'WeakSet.prototype': () => WeakSet.prototype,
  'WeakRef': () => WeakRef, 'WeakRef.prototype': () => WeakRef.prototype,
  'FinalizationRegistry': () => FinalizationRegistry, 'FinalizationRegistry.prototype': () => FinalizationRegistry.prototype,
  'RegExp': () => RegExp, 'RegExp.prototype': () => RegExp.prototype,
  'Error': () => Error, 'TypeError': () => TypeError, 'RangeError': () => RangeError,
  'SyntaxError': () => SyntaxError, 'ReferenceError': () => ReferenceError,
  'EvalError': () => EvalError, 'URIError': () => URIError, 'AggregateError': () => AggregateError,
  'Error.prototype': () => Error.prototype,
  'ArrayBuffer': () => ArrayBuffer, 'ArrayBuffer.prototype': () => ArrayBuffer.prototype,
  'DataView': () => DataView, 'DataView.prototype': () => DataView.prototype,
  'Int8Array': () => Int8Array, 'Int16Array': () => Int16Array, 'Int32Array': () => Int32Array,
  'Uint8Array': () => Uint8Array, 'Uint8ClampedArray': () => Uint8ClampedArray,
  'Uint16Array': () => Uint16Array, 'Uint32Array': () => Uint32Array,
  'Float32Array': () => Float32Array, 'Float64Array': () => Float64Array,
  'Int8Array.prototype': () => Int8Array.prototype, 'Int16Array.prototype': () => Int16Array.prototype,
  'Int32Array.prototype': () => Int32Array.prototype, 'Uint8Array.prototype': () => Uint8Array.prototype,
  'TypedArray': () => Object.getPrototypeOf(Int8Array), 'TypedArray.prototype': () => Object.getPrototypeOf(Uint8Array.prototype),
  'Uint8ClampedArray.prototype': () => Uint8ClampedArray.prototype, 'Uint16Array.prototype': () => Uint16Array.prototype,
  'Uint32Array.prototype': () => Uint32Array.prototype, 'Float32Array.prototype': () => Float32Array.prototype,
  'Float64Array.prototype': () => Float64Array.prototype,
  'URL': () => URL, 'URL.prototype': () => URL.prototype,
  'URLSearchParams': () => URLSearchParams, 'URLSearchParams.prototype': () => URLSearchParams.prototype,
  'Headers': () => Headers, 'Headers.prototype': () => Headers.prototype,
  'AbortController': () => AbortController, 'AbortController.prototype': () => AbortController.prototype,
  'AbortSignal': () => AbortSignal, 'AbortSignal.prototype': () => AbortSignal.prototype,
  'process': () => process,
  'performance': () => performance,
  'fetch': () => fetch, 'structuredClone': () => structuredClone, 'btoa': () => btoa, 'atob': () => atob,
  'TextEncoder': () => TextEncoder, 'TextEncoder.prototype': () => TextEncoder.prototype,
  'TextDecoder': () => TextDecoder, 'TextDecoder.prototype': () => TextDecoder.prototype,
  'DOMException': () => DOMException, 'EventSource': () => EventSource, 'EventSource.prototype': () => EventSource.prototype,
  'WebSocket': () => WebSocket, 'WebSocket.prototype': () => WebSocket.prototype,
  'Iterator': () => Iterator, 'Iterator.prototype': () => Iterator.prototype,
  'parseInt': () => parseInt, 'parseFloat': () => parseFloat, 'isNaN': () => isNaN, 'isFinite': () => isFinite,
  'encodeURI': () => encodeURI, 'decodeURI': () => decodeURI,
  'encodeURIComponent': () => encodeURIComponent, 'decodeURIComponent': () => decodeURIComponent,
  'queueMicrotask': () => queueMicrotask,
  'setTimeout': () => setTimeout, 'clearTimeout': () => clearTimeout,
  'setInterval': () => setInterval, 'clearInterval': () => clearInterval,
  'setImmediate': () => setImmediate, 'clearImmediate': () => clearImmediate,
  'require:module': () => req('module'), 'require:fs': () => req('fs'), 'require:fs/promises': () => req('fs/promises'),
  'require:fs/promises.FileHandle.prototype': () => req('fs/promises').FileHandle.prototype,
  'require:fs.Dirent.prototype': () => req('fs').Dirent.prototype,
  'require:fs.Stats.prototype': () => req('fs').Stats.prototype,
  'require:path': () => req('path'), 'require:os': () => req('os'),
  'require:crypto': () => req('crypto'), 'require:crypto.Hash.prototype': () => req('crypto').Hash.prototype,
  'require:crypto.Cipheriv.prototype': () => req('crypto').Cipheriv.prototype,
  'require:buffer': () => req('buffer'), 'require:buffer.Buffer': () => req('buffer').Buffer,
  'require:buffer.Buffer.prototype': () => req('buffer').Buffer.prototype,
  'require:events': () => req('events'), 'require:events.EventEmitter': () => req('events').EventEmitter,
  'require:events.EventEmitter.prototype': () => req('events').EventEmitter.prototype,
  'require:net': () => req('net'), 'require:net.Socket.prototype': () => req('net').Socket.prototype,
  'require:http': () => req('http'), 'require:http.Server.prototype': () => req('http').Server.prototype,
  'require:http.IncomingMessage.prototype': () => req('http').IncomingMessage.prototype,
  'require:http.ServerResponse.prototype': () => req('http').ServerResponse.prototype,
  'require:https': () => req('https'), 'require:http2': () => req('http2'), 'require:tls': () => req('tls'),
  'require:child_process': () => req('child_process'),
  'require:dns/promises': () => req('dns/promises'),
  'require:util': () => req('util'), 'require:url': () => req('url'),
  'require:readline': () => req('readline'), 'require:readline/promises': () => req('readline/promises'),
};

// segment -> prefix recipe. Entries whose names are well-known symbols
// (\"@@name\") resolve through Symbol.name under the same prefix.
const SEG = {
  MREG_CONSOLE: 'console',
  MREG_PROCESS: 'process',
  MREG_MODULE_PACKAGE: 'require:module',
  MREG_MATH: 'Math', MREG_JSON: 'JSON', MREG_OBJECT: 'Object', MREG_OBJECT_CTOR: 'SELF:Object',
  MREG_ARRAY_CTOR: 'SELF:Array', MREG_ARRAY_STATIC: 'Array', MREG_ARRAY: 'Array.prototype',
  MREG_STRING: 'String.prototype', MREG_STRING_CTOR: 'SELF:String', MREG_STRING_STATICS: 'String',
  MREG_NUMBER_CTOR: 'SELF:Number', MREG_NUMBER_METHODS: 'Number.prototype', MREG_NUMBER_STATICS: 'Number',
  MREG_BOOLEAN: 'SELF:Boolean', MREG_BOOLEAN_METHODS: 'Boolean.prototype',
  MREG_ERROR: 'SELF:Error', MREG_ERROR_TYPE: 'SELF:TypeError', MREG_ERROR_RANGE: 'SELF:RangeError',
  MREG_ERROR_SYNTAX: 'SELF:SyntaxError', MREG_ERROR_REF: 'SELF:ReferenceError', MREG_ERROR_EVAL: 'SELF:EvalError',
  MREG_ERROR_URI: 'SELF:URIError', MREG_ERROR_AGGREGATE: 'SELF:AggregateError',
  MREG_ERROR_METHODS: 'Error.prototype', MREG_ERROR_STATICS: 'Error',
  MREG_DATE_CTOR: 'SELF:Date', MREG_DATE_STATICS: 'Date', MREG_DATE_METHODS: 'Date.prototype',
  MREG_SET_CTOR: 'SELF:Set', MREG_SET_METHODS: 'Set.prototype',
  MREG_MAP_CTOR: 'SELF:Map', MREG_MAP_METHODS: 'Map.prototype', MREG_MAP_STATIC: 'Map',
  MREG_WEAKSET_CTOR: 'SELF:WeakSet', MREG_WEAKSET_METHODS: 'WeakSet.prototype',
  MREG_WEAKMAP_CTOR: 'SELF:WeakMap', MREG_WEAKMAP_METHODS: 'WeakMap.prototype',
  MREG_WREF_CTOR: 'SELF:WeakRef', MREG_WREF_METHODS: 'WeakRef.prototype',
  MREG_FREG_CTOR: 'SELF:FinalizationRegistry', MREG_FREG_METHODS: 'FinalizationRegistry.prototype',
  MREG_PROMISE_CTOR: 'SELF:Promise', MREG_PROMISE_STATICS: 'Promise', MREG_PROMISE_METHODS: 'Promise.prototype',
  MREG_SYMBOL_CTOR: 'SELF:Symbol', MREG_SYMBOL_STATICS: 'Symbol', MREG_SYMBOL_METHODS: 'Symbol.prototype',
  MREG_REGEXP_CTOR: 'SELF:RegExp', MREG_REGEXP_METHODS: 'RegExp.prototype', MREG_REGEXP_STATICS: 'RegExp',
  MREG_REGEXP_SYMBOL_METHODS: 'RegExp.prototype', MREG_REGEXP_FACE_GETTERS: 'RegExp.prototype|accessor',
  MREG_CONTAINER_SIZE_GETTERS: 'Map.prototype|accessor',
  MREG_OBJECT_DUNDER: 'Object.prototype|accessor',
  MREG_PROMISE_SPECIES: 'Promise|accessor',
  MREG_PARSE_INT: 'parseInt', MREG_PARSE_FLOAT: 'parseFloat', MREG_ISNAN: 'isNaN', MREG_ISFINITE: 'isFinite',
  MREG_ENCODE_URI: 'encodeURI', MREG_DECODE_URI: 'decodeURI',
  MREG_ENCODE_URI_C: 'encodeURIComponent', MREG_DECODE_URI_C: 'decodeURIComponent',
  MREG_BTOA: 'btoa', MREG_ATOB: 'atob', MREG_TEXTDECODER_CTOR: 'SELF:TextDecoder', MREG_TEXTDECODER_METHODS: 'TextDecoder.prototype',
  MREG_TEXTENCODER_CTOR: 'SELF:TextEncoder', MREG_TEXTENCODER_METHODS: 'TextEncoder.prototype',
  MREG_STRUCTURED_CLONE: 'structuredClone', MREG_DOMEXCEPTION_CTOR: 'SELF:DOMException',
  MREG_QUEUEMICROTASK: 'queueMicrotask',
  MREG_SETTIMEOUT: 'setTimeout', MREG_CLEARTIMEOUT: 'clearTimeout',
  MREG_SETINTERVAL: 'setInterval', MREG_CLEARINTERVAL: 'clearInterval',
  MREG_SETIMMEDIATE: 'setImmediate', MREG_CLEARIMMEDIATE: 'clearImmediate',
  MREG_URL_CTOR: 'SELF:URL', MREG_URL_METHODS: 'URL.prototype',
  MREG_URLSEARCHPARAMS_CTOR: 'SELF:URLSearchParams', MREG_URLSEARCHPARAMS_METHODS: 'URLSearchParams.prototype',
  MREG_URL_MODULE: 'require:url',
  MREG_INT8_CTOR: 'SELF:Int8Array', MREG_UINT8_CTOR: 'SELF:Uint8Array', MREG_UINT8CLAMPED_CTOR: 'SELF:Uint8ClampedArray',
  MREG_INT16_CTOR: 'SELF:Int16Array', MREG_UINT16_CTOR: 'SELF:Uint16Array', MREG_INT32_CTOR: 'SELF:Int32Array',
  MREG_UINT32_CTOR: 'SELF:Uint32Array', MREG_FLOAT32_CTOR: 'SELF:Float32Array', MREG_FLOAT64_CTOR: 'SELF:Float64Array',
  MREG_TYPEDARRAY_SHARED: 'Uint8Array.prototype', MREG_TYPEDARRAY_STATICS: 'Uint8Array',
  MREG_UINT8_STATICS: 'Uint8Array', MREG_UINT8_METHODS: 'Uint8Array.prototype',
  MREG_DATAVIEW_CTOR: 'SELF:DataView', MREG_DATAVIEW_METHODS: 'DataView.prototype', MREG_DV_GETTERS: 'DataView.prototype|accessor',
  MREG_ARRAYBUFFER_CTOR: 'SELF:ArrayBuffer', MREG_ARRAYBUFFER_STATICS: 'ArrayBuffer', MREG_ARRAYBUFFER_METHODS: 'ArrayBuffer.prototype', MREG_AB_GETTERS: 'ArrayBuffer.prototype|accessor',
  MREG_TA_GETTERS: 'TypedArray.prototype|accessor', /* the accessors live on %TypedArray.prototype%, the parent of the kind protos */
  MREG_BUFFER_MODULE: '-1',
  MREG_BUFFER_CTOR: '-1',
  MREG_BUFFER_STATICS: '-1',
  MREG_BUFFER_METHODS: '-1',
  MREG_FS: '-1',
  MREG_FS_PROMISES: '-1',
  MREG_PATH: '-1',
  MREG_OS_NATIVES: '-1',
  MREG_CRYPTO: '-1',
  MREG_HASH: '-1',
  MREG_CIPHER_METHODS: '-1',
  MREG_DIRENT: '-1',
  MREG_STAT: '-1',
  MREG_HANDLE: '-1',
  MREG_EVENTS_CTOR: '-1',
  MREG_EVENTS_METHODS: '-1',
  MREG_NET_MODULE: '-1',
  MREG_SOCK_METHODS: '-1',
  MREG_HTTP_MODULE: '-1',
  MREG_SERVER_METHODS: '-1',
  MREG_REQ_METHODS: '-1',
  MREG_RES_METHODS: '-1',
  MREG_HTTPS_MODULE: '-1',
  MREG_HTTP2_MODULE: '-1',
  MREG_TLS_MODULE: '-1',
  MREG_CHILD_PROCESS: '-1',
  MREG_DNS_PROMISES: '-1',
  MREG_UTIL: '-1',
  MREG_RESPONSE_METHODS: '-1',
  MREG_HEADERS_CTOR: '-1',
  MREG_HEADERS_METHODS: '-1',
  MREG_CONTROLLER_CTOR: '-1',
  MREG_CONTROLLER_METHODS: '-1',
  MREG_SIGNAL_CTOR: 'SELF:AbortSignal',
  MREG_SIGNAL_STATICS: 'AbortSignal',
  MREG_SIGNAL_INTERNAL: '-1',
  MREG_PERFORMANCE: 'performance',
  MREG_STDIN: '-1',
  MREG_READLINE: 'require:readline',
  MREG_READLINE_PROMISES: 'require:readline/promises',
  MREG_READLINE_METHODS: '-1',
  MREG_FETCH: '-1',
  MREG_EVENTSOURCE_CTOR: '-1',
  MREG_EVENTSOURCE_METHODS: '-1',
  MREG_WS_METHODS: '-1',
  // iter machinery: next/return are 0-formal-parameter natives in node
  MREG_ITER_BUILTINS: '0',
  // generators: next/return/throw take one argument; the self getters none
  MREG_GEN_METHODS: 'gen',
  // function faces
  MREG_FN_BASE: 'fn', MREG_FN_TOSTRING: '0', MREG_ITERATOR: 'Iterator-measured',
  MREG_ITERATOR_STATICS: 'Iterator', MREG_ITERATOR_METHODS: 'Iterator.prototype',
  MREG_MATH: 'Math', MREG_FN_STRATUM: '-1', MREG_FROMASYNC_INTERNAL: '-1', MREG_ARGUMENTS_GUARD: '-1',
  MREG_PROMISE_INTERNAL: '-1', MREG_PROCESS_STREAMS: '-1', MREG_TIMER: '-1',
  MREG_ITER_HELPER_METHODS: '-1', MREG_WRAP_ITER_METHODS: '-1', MREG_BODY_METHODS: '-1', MREG_TA_INTRINSIC: 'SELF:TypedArray',
};

const gen = (() => {
  const g = function* g() {};
  const gi = Object.getPrototypeOf(g());
  return { next: gi.next.length, return: gi.return.length, throw: gi.throw.length };
})();
const asyncGen = (() => {
  const g = async function* g() {};
  const gi = Object.getPrototypeOf(g());
  return { next: gi.next.length, return: gi.return.length, throw: gi.throw.length };
})();
const fn = { bind: Function.prototype.bind.length, call: Function.prototype.call.length, apply: Function.prototype.apply.length, toString: Function.prototype.toString.length };

const accessorNames = new Set(['get buffer', 'get byteLength', 'get byteOffset', 'get length', 'get [Symbol.toStringTag]', 'get detached']);

let misses = 0;
const out = [];
for (const job of jobs) {
  const { seg, name } = job;
  const r = SEG[seg];
  let len = null;
  const internal = r === '-1' || r === '0';
  if (r === '-1') len = -1;
  else if (r === '0') len = 0;
  else if (r === 'gen') {
    len = { generatorNext: gen.next, generatorReturn: gen.return, generatorThrow: gen.throw,
            generatorSelf: 0, generatorANext: asyncGen.next, generatorAReturn: asyncGen.return,
            generatorAThrow: asyncGen.throw, generatorASelf: 0 }[name];
  } else if (r === 'fn') {
    len = { bind: fn.bind, call: fn.call, apply: fn.apply, toString: fn.toString }[name];
  } else {
    let spec = r;
    let accessor = false;
    if (spec.startsWith('SELF:')) {
      const v = ROOTS[spec.slice(5)]();
      len = v.length;
      out.push(len);
      continue;
    }
    if (spec.endsWith('|accessor')) { spec = spec.slice(0, -9); accessor = true; }
    // well-known symbol members resolve through Symbol.<name>
    // e.g. @@match -> RegExp.prototype[Symbol.match]; @@dispose -> Iterator.prototype[Symbol.dispose]
    let root = spec;
    let member = name;
    if (name.startsWith('@@')) {
      const base = name.slice(2);
      if (base === 'toPrimitive') member = Symbol.toPrimitive;
      else if (base === 'toStringTag') member = Symbol.toStringTag;
      else member = sym(base);
    } else if (root === 'require:module' && name === 'requireImpl') {
      // mikro's hidden require is the CJS require — node's twin length
      len = createRequire(process.cwd() + '/x.js').length;
    } else if (root === 'Symbol.prototype' && name === 'description') {
      const d = Object.getOwnPropertyDescriptor(Symbol.prototype, 'description');
      len = d && d.get ? d.get.length : null;
    } else if (root === 'Iterator' && name === 'from') {
      member = 'from';
    } else if (root === 'Iterator' && name === 'concat') {
      member = 'concat';
    } else if (spec === 'Iterator-measured') {
      if (name === 'Iterator') {
        len = Object.getPrototypeOf(Int8Array).length; /* 0 — the abstract ctor */
      } else {
        const IP = Object.getPrototypeOf(Object.getPrototypeOf([][Symbol.iterator]()));
        const isTag = name.indexOf('toStringTag') >= 0;
        const isGet = name.startsWith('get ');
        const d = Object.getOwnPropertyDescriptor(IP, isTag ? Symbol.toStringTag : 'constructor');
        const afn = isGet ? d.get : d.set;
        len = afn ? afn.length : null;
      }
    }
    if (len === null) {
      if (accessor) {
        // mikro getter entries carry the "get " prefix (spec accessor name)
        member = name.replace(/^(get|set)\s+/, '');
        if (member.startsWith('[Symbol.')) {
          const m2 = member.match(/^\[Symbol\.([A-Za-z]+)\]$/);
          member = m2 ? sym(m2[1]) : member;
        }
        const parent = ROOTS[spec]();
        const d = Object.getOwnPropertyDescriptor(parent, member);
        const afn = d && (name.startsWith('set ') ? d.set : d.get);
        len = afn ? afn.length : null;
      } else {
        const r = ROOTS[root];
        if (typeof r !== 'function') throw new Error('no ROOTS entry for root ' + JSON.stringify(root) + ' (seg ' + seg + ' member ' + name + ')');
        const parent = r();
        let v;
        if (member === root) { len = parent.length; out.push(len); continue; }
        v = parent;
        if (typeof member === 'symbol') {
          v = parent[member];
        } else {
          // dotted path roots may nest (require:crypto.Hash.prototype)
          let ok = true;
          try {
            for (const part of member.split('.')) {
              v = v == null ? undefined : v[part];
              if (v === undefined) { ok = false; break; }
            }
          } catch { ok = false; }
          if (!ok) v = undefined;
        }
        len = typeof v === 'function' ? v.length : null;
      }
    }
  }
  if (len === null || len === undefined) {
    // a member node lacks: no node twin — no plant. Counted, never guessed.
    if (!accessorNames.has(name)) {
      misses++;
      console.error(`miss: ${seg} ${name}`);
    }
    len = -1;
  }
  out.push(len);
}

const pad = (n) => String(n).padStart(4);
let lines = ['/* generated by tools/gen-native-lengths.js against Node 26 — do not edit;',
             ' * merged registry order (see tools/gen-native-lengths-merged.py part 1);',
             ' * -1 = internal/host resident with no node twin in slice: the face law plants nothing */',
             '#define kNativeLengthCount ' + out.length,
             'static const int8_t kNativeLength[kNativeLengthCount] = {'];
for (let i = 0; i < out.length; i += 16) {
  lines.push('    ' + out.slice(i, i + 16).map(pad).join(',') + ',');
}
lines.push('};');
writeFileSync('src/engine/native-lengths.h', lines.join('\n') + '\n');
console.log(`src/engine/native-lengths.h written: ${out.length} entries, ${misses} unprobed members (-1, no plant)`);
