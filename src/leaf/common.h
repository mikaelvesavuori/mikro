#ifndef MIKRO_COMMON_H
#define MIKRO_COMMON_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
/* glibc/musl gate POSIX file calls behind __USE_MISC /
 * __USE_XOPEN_EXTENDED — and features.h evaluates once, at the first
 * system header of the TU, so a define buried mid-tree fixes nothing.
 * The authoritative exposes live in the build flags (Makefile
 * CFLAGS, tools/coverage.py) — these are the floor for flag-less
 * compilation, not the fix. */
#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIKRO_VERSION "0.2.15"

/* Fatal diagnostics: the profile is a single-shot process — bail loudly. */
#define m_fatal(...) \
    do {                                                                     \
        fprintf(stderr, "mikro: ");                                          \
        fprintf(stderr, __VA_ARGS__);                                        \
        fprintf(stderr, "\n");                                               \
        exit(1);                                                             \
    } while (0)

#endif
