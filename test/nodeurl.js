import { URL, URLSearchParams, fileURLToPath, pathToFileURL } from "node:url";
import { URL as BareURL } from "url";
console.log(URL === URL, BareURL === URL, URLSearchParams === URLSearchParams);
console.log(pathToFileURL("/tmp/a b.txt").href);
console.log(fileURLToPath("file:///tmp/a%20b.txt"));
console.log(typeof new URL("http://x/?a=1").searchParams.get("a"));
try { fileURLToPath("http://x/"); console.log("no error"); } catch (e) { console.log("caught", e instanceof TypeError); }
