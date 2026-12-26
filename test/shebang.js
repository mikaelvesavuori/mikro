#!/usr/bin/env mikro
// Hashbang grammar (ECMA-262 §12.4.2): Byte-0 '#!' strips through
// end-of-line (lf/CRLF/LS/PS/no-trailing-newline all lex correctly);
// the newline itself stays so ASI machinery sees it. A '#' anywhere
// else is still "unexpected character" — only Byte 0 counts.
console.log("shebang: stripped");
console.log("body runs:", 1 + 1);
