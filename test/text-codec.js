// TextDecoder stream tier + TextEncoder encodeInto.
// The pin: WHATWG utf-8, node 26 byte-probed — chunk-boundary cp
// splits (2-, 3- and 4-byte sequences across chunks), flush, the fatal
// law (error at the poisoned chunk, empty flush after the throw, the
// truncated-at-flush throw), the bom law (stripped only in the
// decoder's initial state; a flush resets the cycle), and the
// encodeInto contract (read/written, cp-boundary split, all
// type-gated dest errors, return shape).

// — stream decode —
{
    const td = new TextDecoder();
    console.log("split-euro:", JSON.stringify(td.decode(new Uint8Array([0xE2, 0x82]), { stream: true })));
    console.log("euro-done:", JSON.stringify(td.decode(new Uint8Array([0xAC]), { stream: true })));
    console.log("euro-flush:", JSON.stringify(td.decode()));
}
{
    const td = new TextDecoder();
    console.log("one-shot-incomplete:", JSON.stringify(td.decode(new Uint8Array([0xE2, 0x82]))));
}
{
    const td = new TextDecoder();
    console.log("emoji-1:", JSON.stringify(td.decode(new Uint8Array([0xF0, 0x9F]), { stream: true })));
    console.log("emoji-2:", JSON.stringify(td.decode(new Uint8Array([0x98]), { stream: true })));
    console.log("emoji-3:", JSON.stringify(td.decode(new Uint8Array([0x80]), { stream: true })));
    console.log("emoji-flush:", JSON.stringify(td.decode()));
}
{
    const td = new TextDecoder("utf-8", { fatal: true });
    td.decode(new Uint8Array([0xE2, 0x82]), { stream: true });
    try { console.log("fatal-flush:", JSON.stringify(td.decode())); } catch (e) { console.log("fatal-flush threw:", e.name); }
    console.log("fatal-after:", JSON.stringify(td.decode()));
}
{
    const td = new TextDecoder("utf-8", { fatal: true });
    td.decode(new Uint8Array([0xE2]), { stream: true });
    try { td.decode(new Uint8Array([0x41]), { stream: true }); console.log("fatal-mid: no-throw"); } catch (e) { console.log("fatal-mid threw:", e.name); }
    try { console.log("fatal-post:", JSON.stringify(td.decode())); } catch (e) { console.log("fatal-post threw:", e.name); }
}
{
    const td = new TextDecoder();
    console.log("malformed-stream:", JSON.stringify(td.decode(new Uint8Array([0xE2, 0x41, 0x82]), { stream: true })));
    console.log("malformed-flush:", JSON.stringify(td.decode()));
}
{
    const td = new TextDecoder();
    td.decode(new Uint8Array([0x61]), { stream: true });
    td.decode();
    console.log("reuse-BOM:", JSON.stringify(td.decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x62]), { stream: true })));
    console.log("reuse-BOM-flush:", JSON.stringify(td.decode()));
}
{
    const td = new TextDecoder();
    console.log("fresh-first-BOM:", JSON.stringify(td.decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x62]), { stream: true })));
    console.log("fresh-second-BOM:", JSON.stringify(td.decode(new Uint8Array([0xEF, 0xBB, 0xBF, 0x63]), { stream: true })));
}
{
    console.log("empty-decode:", JSON.stringify(new TextDecoder().decode()));
}

// — encodeInto —
{
    const enc = new TextEncoder();
    const dest = new Uint8Array(4);
    const r = enc.encodeInto("a€中𐀀", dest);
    console.log("encodeInto basic:", r.read, r.written, dest.join(","));
    console.log("encodeInto keys:", Object.keys(r).join(","), "proto:", Object.getPrototypeOf(r) === Object.prototype);

    const dest0 = new Uint8Array(0);
    const r0 = enc.encodeInto("hello", dest0);
    console.log("empty dest:", r0.read, r0.written);

    const r1 = enc.encodeInto("中中", new Uint8Array(2));
    console.log("cp-boundary-split:", r1.read, r1.written);
    const r2 = enc.encodeInto("中", new Uint8Array(3));
    console.log("cp-exact:", r2.read, r2.written);
    const r3 = enc.encodeInto("中", new Uint8Array(4));
    console.log("cp-surplus:", r3.read, r3.written);
    const r4 = enc.encodeInto("𝄜", new Uint8Array(3));
    console.log("astral-split:", r4.read, r4.written);
    const r5 = enc.encodeInto("𝄜", new Uint8Array(4));
    console.log("astral-exact:", r5.read, r5.written);
    const big = new Uint8Array(100);
    const r6 = enc.encodeInto("héllo wörld", big);
    console.log("ascii-mix:", r6.read, r6.written);

    try { enc.encodeInto("abc", new Uint16Array(8)); } catch (e) { console.log("u16 dest:", e.name, "|", e.message); }
    try { enc.encodeInto("abc", [1, 2, 3]); } catch (e) { console.log("array dest:", e.name, "|", e.message); }
    try { enc.encodeInto("abc", new ArrayBuffer(8)); } catch (e) { console.log("buffer dest:", e.name, "|", e.message); }
    try { enc.encodeInto("abc"); } catch (e) { console.log("missing dest:", e.name, "|", e.message); }
    try { enc.encodeInto(); } catch (e) { console.log("no args:", e.name, "|", e.message); }
    try { enc.encodeInto(123); } catch (e) { console.log("num src:", e.name, "|", e.message); }
    try { enc.encodeInto("abc", {}); } catch (e) { console.log("obj dest:", e.name, "|", e.message); }
    try { enc.encodeInto("abc", null); } catch (e) { console.log("null dest:", e.name, "|", e.message); }
    try { enc.encodeInto("abc", "string"); } catch (e) { console.log("str dest:", e.name, "|", e.message); }
}
