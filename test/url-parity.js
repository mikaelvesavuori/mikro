// URL parity laws — pinned byte-for-byte against node 26.15.0.
// Input sanitization (TAB/LF/CR stripped, C0 trimmed), percent-encoding
// of path/query/fragment (special vs opaque paths), %2e dot segments,
// port range refusal, host C0 refusal, userinfo preservation in href,
// relative-ref inheritance laws. See src/runtime/url.h for the subset.
const show = (label, fn) => {
  try { console.log(label, fn()); }
  catch (e) { console.log(label, 'THROW', e.constructor.name); }
};
show('crlf-strip', () => new URL('http://h/x\r\ny').href);
show('tab-strip', () => new URL('http://h/x\ty').href);
show('path-space', () => new URL('http://h/a b').href);
show('path-quote', () => new URL('http://h/a"b').href);
show('path-angle', () => new URL('http://h/a<b>c').href);
show('path-backtick', () => new URL('http://h/a`b').href);
show('path-braces', () => new URL('http://h/a{b}c').href);
show('path-escape-keep', () => new URL('http://h/%zz').href);
show('path-pct-dot', () => new URL('http://h/%2e%2e/hi').href);
show('path-pct-dot-case', () => new URL('http://h/%2E%2E/hi').href);
show('path-dotseg', () => new URL('http://h/a/./b/../c').href);
show('path-mixed-dot', () => new URL('http://h/a/%2e./b').href);
show('port-ok', () => new URL('http://h:65535/').port);
show('port-range', () => new URL('http://h:65536/').href);
show('port-max', () => new URL('http://h:99999/').href);
show('host-c0', () => new URL('http://h ost/').href);
show('host-upper', () => new URL('HTTP://H/PATH').href);
show('userinfo', () => new URL('http://us er:pa ss@h/p').href);
show('userinfo-pass-only', () => new URL('http://:pw@h/p').href);
show('pct-at', () => new URL('http://u%40ser@h/p').href);
show('opaque-space', () => new URL('foo:bar baz').href);
show('opaque-braces', () => new URL('foo:a{b}c').href);
show('realpath-noauth', () => new URL('foo:/a{b}c d').href);
show('realpath-dots', () => new URL('foo:/a/../b').href);
show('query-quote-special', () => new URL("http://h/p?a'b").href);
show('query-quote-plain', () => new URL("foo:bar?a'b").href);
show('query-crlf', () => new URL('http://h/a?b\r\nc').href);
show('frag-quote', () => new URL("http://h/p#a'b").href);
show('frag-backtick', () => new URL('http://h/p#a`b').href);
show('empty-ref', () => new URL('', 'http://h/d/p?q=1#f').href);
show('query-only-ref', () => new URL('?r=2', 'http://h/d/p?q=1#f').href);
show('frag-only-ref', () => new URL('#g', 'http://h/d/p?q=1#f').href);
show('path-ref-drop-query', () => new URL('x y', 'https://h/a?b#c').href);
show('abs-path-ref', () => new URL('/abs path', 'https://h/a?b#c').href);
show('opaque-base-empty', () => new URL('', 'foo:bar').href);
show('opaque-base-path', () => new URL('x', 'foo:bar').href);
show('opaque-base-frag', () => new URL('#f', 'foo:bar?q#o').href);
show('opaque-base-query', () => new URL('?q=1', 'foo:bar').href);
show('scheme-relative', () => new URL('//o h/x', 'http://h/p').href);
show('backslashes', () => new URL('http:\\h\\p').href);
show('special-bare', () => new URL('http:example.com/p').href);
show('special-one-slash', () => new URL('http:/h/p').href);
show('special-backslashes', () => new URL('http:\\h\\p').href);
show('special-nohost', () => new URL('https:').href);
show('special-query-only', () => new URL('https:?q=1').href);
show('pct-at', () => new URL('http://u%40ser@h/p').href);
show('pct-escape-userinfo', () => new URL('http://u%41@h/p').href);
show('pass-colons', () => new URL('http://a:b:c@h/p').href);
show('file-abs', () => new URL('file:///tmp/a%20b.txt').href);
show('file-one-slash', () => new URL('file:/tmp/x').href);
show('file-empty', () => new URL('file:').href);
show('file-localhost', () => new URL('file://localhost/x').href);
show('file-other', () => new URL('file://other/x').href);
show('file-drive', () => new URL('file:c:/windows').href);
show('file-query', () => new URL('file:?q').href);
show('file-4slash', () => new URL('file:////tmp/a').href);
