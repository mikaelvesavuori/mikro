import { Buffer } from "buffer";
const b = Buffer.from("hello world");
console.log(b.toString(), b.length);
console.log(Buffer.from("aGVsbG8gd29ybGQ=", "base64").toString());
console.log(b.toString("base64"));
console.log(Buffer.from("deadbeef", "hex").toString("hex"));
console.log(Buffer.from("deadbeef", "hex").toString("base64url"));
console.log(Buffer.from(Buffer.from("deadbeef", "hex").toString("base64url"), "base64url").toString("hex"));
const cat = Buffer.concat([Buffer.from("ab"), Buffer.from("cd"), Buffer.from("ef")]);
console.log(cat.toString(), cat.length);
console.log(Buffer.concat([Buffer.from("abcdef")], 3).toString());
const idx = Buffer.allocUnsafe(4);
idx[0] = 97; idx[1] = 98; idx[2] = 99; idx[3] = 100;
console.log(idx[0], idx[3], idx.toString());
console.log(idx.subarray(1, 3).toString());
console.log(Buffer.from(b).toString() === "hello world");
/* allocUnsafe content is unspecified memory — printing it raw pins
   the allocator, not the API. The pin is the shape plus explicit byte
   writes; .fill() is not in the observed surface (a loud
   non-function, correctly), so the zeroing is spelled out by hand. */
const raw = Buffer.allocUnsafe(8);
for (let i = 0; i < raw.length; i++) raw[i] = 0;
console.log(raw.length, raw[0] === 0, Buffer.isBuffer(raw));
console.log(raw.toString("hex"));
console.log(Buffer.byteLength("héllo"), Buffer.byteLength("hello", "utf8"));
/* typed arrays are real ArrayBuffer-backed objects
   now — Buffer.isBuffer(u8) answers false like node, instanceof
   distinguishes the kinds (and Buffer itself since   arm). */
const u8 = new Uint8Array(2);
console.log(Buffer.isBuffer(u8), u8 instanceof Uint8Array, Buffer.from("xy") instanceof Buffer);
/* DataView signed members follow the same raw bytes as the typed-array
   tier: ToIntegerN wrap modulo 2^N on set (spec SetViewValue →
   numericToRawBytes — -1 stores as all-ones, 128 wraps to the -128
   pattern), sign-extension on get. Cross-member rows pin the shared
   backing store: an Int8Array view over the same buffer sees the
   identical bytes, and the big-endian arm reads back complemented. */
const dvb = new ArrayBuffer(9);
const dv = new DataView(dvb);
const mirror = new Uint8Array(dvb);
dv.setInt8(0, -1);
dv.setInt8(1, 255);
dv.setInt8(2, 128);
dv.setInt16(3, -32769);
dv.setInt32(5, 2147483648);
console.log(dv.getInt8(0), dv.getUint8(0), mirror[0]);
console.log(dv.getInt8(1), dv.getInt8(2), mirror[2]);
console.log(dv.getInt16(3), dv.getUint32(5));
console.log(dv.getInt8(0) === -1, mirror[0] === 255);
dv.setInt32(0, NaN, false);
console.log(dv.getUint32(0, true));
const dv2 = new DataView(new ArrayBuffer(4));
dv2.setInt16(0, -2, false);
dv2.setInt16(2, -1, true);
console.log(dv2.getUint16(0, false), dv2.getUint16(2, true), dv2.getInt16(2, true));
/* Buffer.from(array) and Buffer.prototype.equals (node-true: array
   elements wrap mod 256 after ToNumber+trunc, holes read 0, an encoding
   argument is ignored, typed arrays ride the same values path — NOT a
   raw-byte copy; the ArrayBuffer source copies the whole store). */
console.log(Buffer.from([104, 101, 108, 108, 111]).toString());
console.log(Buffer.from([256, 257, -1, 300, 65.9, NaN, Infinity]).toString("hex"));
console.log(Buffer.from([]).length);
const holed = Buffer.from([,,]);
console.log(holed.length, holed.toString("hex"));
console.log(Buffer.from([1, 2, 3], "hex").toString("hex"));
console.log(Buffer.from(new Uint16Array([0x0201, 0x0403])).toString("hex"));
console.log(Buffer.from(new Float64Array([1.5, 2.9, NaN])).toString("hex"));
const ab = new ArrayBuffer(4);
new Uint8Array(ab).set([1, 2, 3, 4]);
console.log(Buffer.from(ab).toString("hex"));
const ef = Buffer.from([0xfe, 0xed, 0xfa, 0xce]);
console.log(ef.equals(Buffer.from([0xfe, 0xed, 0xfa, 0xce])));
console.log(ef.equals(Buffer.from([0xfe, 0xed])));
console.log(ef.equals(Buffer.from([0xfe, 0xed, 0xfa, 0xcf])));
console.log(ef.equals(new Uint8Array([0xfe, 0xed, 0xfa, 0xce])));
console.log(Buffer.alloc(0).equals(Buffer.alloc(0)));
try { ef.equals(new Uint16Array([0xfe, 0xed, 0xfa, 0xce])); } catch (e) { console.log("eq-u16:", e.message); }
try { ef.equals([0xfe]); } catch (e) { console.log("eq-arr:", e.message); }
try { ef.equals(); } catch (e) { console.log("eq-undef:", e.message); }
