/*
 * node:readline — the line-mode slice. mikro has no node streams and no
 * raw-mode terminal, so this is the non-editing subset of readline:
 *
 *   const rl = readline.createInterface({ input: process.stdin,
 *                                         output: process.stdout });
 *   rl.on('line', l => …); rl.question('q? ', a => …);
 *   for await (const line of rl) …; rl.close();
 *
 * - input must be process.stdin (or omitted) — foreign streams are
 *   refused with ERR_MIKRO_UNSUPPORTED (no node streams exist);
 * - output may be any object with a write(chunk) method (defaults to
 *   process.stdout); prompts and questions are written to it;
 * - the interface is an EventEmitter (on/once/off/… + its own 'line',
 *   'close') with question/prompt/setPrompt/getPrompt/close methods, a
 *   30-entry history, and self-as-async-iterator semantics for for-await;
 * - lines split on \n (a trailing \r is dropped); input bytes decode with
 *   the stdin encoding in effect (utf8/latin1 — utf16le splits on the raw
 *   \n byte); a 1 MiB bound guards a line buffer;
 * - 'line' fires for every line, including a question's answer line; the
 *   pending question callback fires first, then question/promise queue,
 *   then the async-iterator queue, then the event;
 * - close() is idempotent; at EOF the pending iterator's next() settles
 *   { done: true }; a pending question callback never fires (node's law);
 * - terminal/editing extras (keypress events, cursorTo, moveCursor,
 *   clearLine, emitKeypressEvents) are absent by design — the kernel's
 *   canonical tty line discipline provides backspace on a real tty.
 */
#ifndef MIKRO_READLINE_H
#define MIKRO_READLINE_H

#include "common.h"
#include "object.h"
#include "value.h"
#include "vm.h"

const MNativeEntry* m_readline_module_natives(uint32_t* count);   /* node:readline */
const MNativeEntry* m_readline_promises_natives(uint32_t* count); /* node:readline/promises */
const MNativeEntry* m_readline_methods_natives(uint32_t* count);  /* receiver methods */
void readline_gc_boot(void);

#endif
