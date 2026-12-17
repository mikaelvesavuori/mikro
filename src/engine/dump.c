/*
 * dump — the `--dump` disassembler over the Program shape.
 *
 * The opcode name table expands MIKRO_OPS (compile.h): the enum and the
 * names are one list, so an opcode can never gain a '?' name. main.c
 * stays pure wiring — the dump tier lives in the engine.
 */
#include "common.h"
#include "value.h"
#include "compile.h"

/* the --dump name lane: op -> its wire name, every opcode in the list */
#define MIKRO_OP_NAME(n, s) s
static const char* const op_names[] = { MIKRO_OPS(MIKRO_OP_NAME) };

static const char* op_name(uint8_t op) {
    return op < sizeof op_names / sizeof op_names[0] ? op_names[op] : "?";
}

static void dump_unit(Program* u, const char* title) {
    printf("== %s (%u instrs, %u pool) ==\n", title, u->codeCount, u->poolCount);
    for (uint32_t i = 0; i < u->poolCount; i++) {
        MValue v = u->pool[i];
        if (m_is_string(v)) {
            MString* s = m_as_string(v);
            char* sv = m_str_utf8dup(s);
            printf("  pool[%u] = \"%s\"\n", i, sv);
            free(sv);
        } else if (m_is_number(v)) {
            printf("  pool[%u] = %g\n", i, m_as_double(v));
        } else {
            printf("  pool[%u] = <%s>\n", i, v == M_UNDEFINED ? "undefined" : "lit");
        }
    }
    for (uint32_t i = 0; i < u->codeCount; i++) {
        Instr in = u->code[i];
        printf("  %04u  %-13s %u %u\n", i, op_name(in.op), in.a, in.b);
    }
}

void m_dump_program(Program* prog) {
    dump_unit(prog, "program");
    for (uint32_t i = 0; i < prog->functionsCount; i++) {
        char title[128];
        snprintf(title, sizeof title, "fn[%u] %s (nparams=%u, nUp=%u%s)", i,
                 prog->functions[i].name, prog->functions[i].nparams,
                 prog->functions[i].nUp, prog->functions[i].isArrow ? ", arrow" : "");
        dump_unit(prog->functions[i].code, title);
    }
}
