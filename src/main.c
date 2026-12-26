/*
 * mikro — the Mikro runtime entrypoint.
 *
 * CLI surface: `mikro <bundle>`, `mikro --check <bundle>` (compile-only
 * profile enforcement), `mikro --version`. Everything else stays
 * deliberately tiny — the bytecode disassembler lives in engine/dump.c.
 */
#include "common.h"
#include "value.h"
#include "compile.h"
#include "vm.h"
#include "loop.h"
#include "net.h"
#include "host.h"

#include <signal.h>

static char* read_file(const char* path, size_t* outLen) {
    FILE* f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "mikro: cannot open '%s'\n", path);
        return NULL;
    }
    if (fseek(f, 0, SEEK_END) != 0) m_fatal("seek failed on '%s'", path);
    long size = ftell(f);
    if (size < 0) m_fatal("ftell failed on '%s'", path);
    rewind(f);

    char* buf = malloc((size_t)size + 1);
    if (!buf) m_fatal("out of memory");
    if (fread(buf, 1, (size_t)size, f) != (size_t)size) m_fatal("short read on '%s'", path);
    buf[size] = '\0';
    fclose(f);

    *outLen = (size_t)size;
    return buf;
}

int main(int argc, char** argv) {
    /* a write to a socket whose peer closed raises SIGPIPE — its
     * default disposition kills the whole process mid-request. The
     * EPIPE error paths handle the failure (node installs SIG_IGN
     * for the same reason); the signal must not preempt them */
    signal(SIGPIPE, SIG_IGN);
    const char* path = NULL;
    int checkOnly = 0;
    int dumpOnly = 0;
    /* [0]=runtime name, [1]=bundle (filled in after the parse loop),
     * then script args verbatim — node's process.argv shape */
    const char* scriptArgv[259];
    int scriptArgc = 2;
    scriptArgv[0] = "mikro";
    scriptArgv[1] = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--version") == 0) {
            printf("mikro %s\n", MIKRO_VERSION);
            return 0;
        } else if (strcmp(argv[i], "--check") == 0) {
            checkOnly = 1;
        } else if (strcmp(argv[i], "--dump") == 0) {
            dumpOnly = 1;
        } else if (!path) {
            path = argv[i];
        } else {
            if (scriptArgc >= 257) {
                fprintf(stderr, "mikro: too many script arguments\n");
                return 1;
            }
            scriptArgv[scriptArgc++] = argv[i];
        }
    }

    if (!path) {
        fprintf(stderr, "usage: mikro [--check] [--version] <bundle.mjs> [args...]\n");
        return 1;
    }
    m_net_check_config();
    scriptArgv[1] = path;
    m_host_set_script_argv(scriptArgv, scriptArgc);

    size_t len = 0;
    char* src = read_file(path, &len);
    if (!src) return 1;

    /* the event loop exists from process start; OP_HALT pumps it */
    if (loop_init() != 0) m_fatal("event loop init failed");

    Program* prog = compile_program(src, len);
    if (!prog) {
        loop_close();
        return 1;
    }

    if (dumpOnly) {
        m_dump_program(prog);
        loop_close();
        return 0;
    }

    if (checkOnly) {
        printf("%s: profile ok\n", path);
        loop_close();
        return 0;
    }

    /* the composition root wires the loop's single I/O consumer —
     * the engine never names the io tier */
    m_loop_set_io_handler(m_net_io_ready);
    int status = vm_run(prog);
    loop_close();
    return status;
}
