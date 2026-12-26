console.log(encodeURIComponent("a b&c=d/e?f"));
console.log(encodeURIComponent("100%"));
console.log(encodeURIComponent("plain-OK_~!*'()."));
console.log(decodeURIComponent("a%20b%26c%3Dd%2Fe%3Ff"));
console.log("roundtrip", decodeURIComponent(encodeURIComponent("x y%+/&=?#")) === "x y%+/&=?#");
console.log(decodeURIComponent("100%25"));
try { decodeURIComponent("%zz"); console.log("no error"); } catch (e) { console.log("caught", e.name); }
try { decodeURIComponent("%"); console.log("no error2"); } catch (e) { console.log("caught2", e.name); }
try { decodeURIComponent("%C3%28"); console.log("no error3"); } catch (e) { console.log("caught3", e.name); }
console.log(decodeURIComponent("%C3%A9") === "é");
