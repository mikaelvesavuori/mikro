const u = new URL("http://example.com:8080/a/b/../c?x=1&y=two+words#frag");
console.log(u.protocol, u.host, u.hostname, u.port);
console.log(u.pathname, u.search, u.hash, u.origin);
console.log(u.href);
console.log(u.toString() === u.href);
console.log(u.searchParams.get("y"), u.searchParams.get("x"), u.searchParams.get("zz"));
u.searchParams.set("y", "replaced");
console.log(u.href);
u.searchParams.append("x", "2");
console.log(u.href, u.search);
u.searchParams.delete("x");
console.log(u.href);
const deep = new URL("http://a.com/x/./y/../z");
console.log(deep.href);
const u6 = new URL("https://EXAMPLE.com/Path");
console.log(u6.href, u6.hostname);
const u7 = new URL("http://example.com");
console.log(u7.pathname);
const u8 = new URL("/rel/path?b=2&a=1", "http://base.test/dir/sub/");
console.log(u8.href);
const u9 = new URL("../up", "http://base.test/dir/sub/");
console.log(u9.href);
const u10 = new URL("./dot", "http://base.test/dir/sub/");
console.log(u10.href);
const p = new URLSearchParams("a=1&b=two+words&a=3");
console.log(p.get("a"), p.get("b"), p.has("a"), p.has("zz"), p.toString());
p.set("a", "9");
console.log(p.toString());
p.append("c", "see");
console.log(p.toString());
p.delete("a");
console.log(p.toString());
new URLSearchParams("k1=v1&k2=v2").forEach((val, key) => console.log("each", key, val));
const q = new URLSearchParams();
q.set("sp ace", "v&l=ue");
console.log(q.toString(), new URLSearchParams(q.toString()).get("sp ace"));
try { new URL("not a url"); console.log("no error"); } catch (e) { console.log("caught", e instanceof TypeError); }
try { new URL("http://h", "bad base"); console.log("no error2"); } catch (e) { console.log("caught2", e instanceof TypeError); }
try { new URL("http://h:bad/"); console.log("no error3"); } catch (e) { console.log("caught3", e instanceof TypeError); }
