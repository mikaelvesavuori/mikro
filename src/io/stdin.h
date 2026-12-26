/*
 * process.stdin — the one stdin tier. mikro has no node streams; this is
 * the narrow line-mode slice that the readline interface consumes:
 *
 * - the object is an EventEmitter (the shared natives) plus
 *   setEncoding/pause/resume and the isTTY/fd own props;
 * - fd 0 is registered with the poll loop lazily (first listener attach,
 *   resume(), or createInterface) — a bundle that never reads stdin
 *   never waits on it, and every existing run-to-completion program is
 *   unchanged;
 * - 'data' fires per read chunk: a Buffer by default, a decoded string
 *   when setEncoding('utf8'|'utf-8'|'ascii'|'latin1'|'binary'|'hex'|
 *   'base64'|'base64url'|'utf16le'|'ucs2') is in effect — a split
 *   multi-byte sequence carries across chunks for utf8/utf16le;
 * - 'end' fires at EOF (pipes, /dev/null, Ctrl-D), then 'close'; the
 *   fd is unregistered first so quiescence exit works again;
 * - readline's interface registers a C-level consumer (m_stdin_add_*)
 *   rather than 'line' listeners — raw bytes, this tier does no line
 *   splitting of its own.
 */
#ifndef MIKRO_STDIN_H
#define MIKRO_STDIN_H

#include "common.h"
#include "object.h"
#include "value.h"
#include "vm.h"

#define MIKRO_STDIN_CONSUMERS 4
/* profile bound: a single line may not exceed 1 MiB of buffered bytes */
#define MIKRO_STDIN_LINE_MAX (1024u * 1024u)

typedef void (*MStdinBytesFn)(VM* vm, const uint8_t* p, size_t n, MValue ctx);
typedef void (*MStdinEofFn)(VM* vm, MValue ctx);

/* -1 when the consumer table is full (a loud refusal lives with the
 * caller) */
int  m_stdin_add_consumer(MStdinBytesFn bytes, MStdinEofFn eof, MValue ctx);
void m_stdin_del_consumer(int id);

/* the process.stdin object — created once per process; the same MValue
 * is planted on the `process` global (vm-boot.c) and rooted here */
MValue m_stdin_object_new(VM* vm);
MValue m_stdin_value(void);
/* idempotent; registers fd 0 with the loop unless already flowing/EOF */
void m_stdin_ensure_flowing(void);
/* the demux entry (net.c's m_net_io_ready fd == 0 arm) */
void m_stdin_ready(VM* vm, int fd, int ev);
const MNativeEntry* m_stdin_natives(uint32_t* count);
void stdin_gc_boot(void);
/* decode one line's raw bytes with the stdin encoding in effect */
MString* m_stdin_decode_line(VM* vm, const uint8_t* p, size_t n);

#endif
