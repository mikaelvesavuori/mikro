#ifndef MIKRO_REGEX_H
#define MIKRO_REGEX_H

#include "common.h"

/*
 * The RegExp engine (deviation #14): a conservative byte-machine
 * backtracking matcher with code-unit atom truth (V8 non-unicode
 * semantics; the unit layer is documented in regex.c).
 *
 * Supported: literals (whole UTF-8 sequences), '.', anchors ^ $,
 * escapes \d \D \w \W \s \S, hex \xHH, \f/\v, punctuator identity
 * escapes (Annex B), character classes with ranges and negation,
 * groups (capturing and (?:)) with alternation, lookahead (?= / (?!)
 * (zero-width, captures persist), backreferences \1..\9 (* backward refs fail on unset/empty captures, forward refs match
 * empty per ES2020), quantifiers * + ? {n} {n,} {n,m} in both greedy
 * and lazy forms, word boundaries \b \B. Flags: i (simple folding —
 * ASCII/Latin-1/Greek/Cyrillic windows, or the full Unicode simple/
 * common fold table under /iu), g, m (per-line anchors), s (dot spans
 * terminators), y (sticky — the exec/test lastIndex law lives in the
 * faces), u (code-point atoms — \u{...} escapes, \p{...}/
 * \P{...} property escapes with General_Category/Script/
 * Script_Extensions/binary properties, whole-code-point matching;
 * the strict Annex-B-off early-error matrix). Runtime construction
 * via new RegExp(source[, flags]); String.prototype match/replace/
 * split carry the regex arms (captures, $-substitutions, the global
 * whole-match list, split captures and empty-match advance).
 *
 * Loud static rejects (never silent): the v/d flags, lookbehind,
 * named groups and \k, mixing \p with non-u mode (message names the
 * unicode-flag tier), unicode property classes outside u, and the
 * Annex-B extras the strict grammar refuses under u (bare brackets,
 * identity escapes beyond the syntax characters, quantifiable
 * assertions). In non-u mode the Annex-B byte truth is unchanged.
 */
typedef struct MRe MRe;

/* the flag word (compile + exec entries below) */
#define RE_F_ICASE 1u
#define RE_F_GLOBAL 2u /* parsed on the faces; not engine behavior */
#define RE_F_MULTILINE 4u
#define RE_F_DOTALL 8u
#define RE_F_STICKY 16u
#define RE_F_UNICODE 32u /* code-point atoms + \p escapes */

/* null on success, else a static message with *errAt at the offending
 * byte offset within src. `flags` steers the parse (u mode
 * validates under the strict grammar); pass 0 for the Annex-B shape. */
const char* mre_validate(const char* src, size_t len, unsigned flags,
                         size_t* errAt);

/* faces outside the regex tier: membership in the generated
 * Cased / Case_Ignorable binary-property tables (toLowerCase's
 * Final_Sigma conditional mapping — SpecialCasings, U180E test) */
int m_unicode_is_cased(uint32_t cp);
int m_unicode_is_case_ignorable(uint32_t cp);

MRe* mre_compile(const char* src, size_t len, int ignoreCase);
/* the flag-word compile every face arm uses */
MRe* mre_compile_flags(const char* src, size_t len, unsigned flags);
void mre_free(MRe* re);
uint32_t mre_ngroups(const MRe* re);

/* leftmost match over [0, len). Returns 1 on a match, 0 otherwise,
 * -1 when the native recursion budget was exceeded (the caller maps
 * that to a catchable RangeError). cap layout: cap[2*i] = start,
 * cap[2*i+1] = end for i in [0, ngroups]; group 0 is the whole match.
 * Non-participating captures are SIZE_MAX. */
int mre_exec(const MRe* re, const char* str, size_t len, size_t* cap,
             uint32_t capCap);
/* same, but the scan starts at absolute offset `from`; an anchored run
 * can still only match at 0 (non-multiline) */
int mre_exec_from(const MRe* re, const char* str, size_t len, size_t from,
                  size_t* cap, uint32_t capCap);
/* the sticky arm — exactly one try at `at`, never a scan (the
 * y-flag law; a miss is the face's business, not the engine's) */
int mre_exec_at(const MRe* re, const char* str, size_t len, size_t at,
                size_t* cap, uint32_t capCap);

#endif
