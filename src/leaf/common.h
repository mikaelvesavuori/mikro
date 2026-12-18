#ifndef MIKRO_COMMON_H
#define MIKRO_COMMON_H

#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif

#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MIKRO_VERSION "0.1.1"

/* Fatal diagnostics: the profile is a single-shot process — bail loudly. */
#define m_fatal(...) \
    do {                                                                     \
        fprintf(stderr, "mikro: ");                                          \
        fprintf(stderr, __VA_ARGS__);                                        \
        fprintf(stderr, "\n");                                               \
        exit(1);                                                             \
    } while (0)

#endif
