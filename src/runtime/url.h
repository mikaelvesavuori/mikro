/*
 * node:url / URL / URLSearchParams, node:os, and the encode/decodeURIComponent
 * globals — the measured service-bundle surface, on POSIX semantics.
 *
 * Documented deviations (see the profile's deviation 21):
 * - URL parsing is a subset of WHATWG: scheme, authority (userinfo is
 * parsed for host computation but not exposed), hostname [brackets for
 * IPv6], port (digits only, else a TypeError), path (dot segments
 * removed for special schemes only), query (kept raw — never decoded),
 * fragment. No IDN/punycode, no \r\n stripping, no trailing-dot host
 * handling, no port default elision ("https://h:443/" keeps ":443").
 * - URL instances carry no username/password and no toJSON().
 * - href/search are plain own props kept fresh by every mutating
 * URLSearchParams op through a "\x01url" back-reference — observable
 * behavior matches a getter for the mutation paths that exist.
 * - URLSearchParams serialization is the x-www-form-urlencoded one
 * (space as '+'); parsing accepts a leading '?' and treats '+' as
 * space; malformed %-sequences pass through literally (WHATWG);
 * pairs are capped at 1024 (RangeError).
 * - decodeURIComponent validates the decoded bytes as UTF-8 strictly
 * and throws a URIError (not a global class) on malformed input.
 * - node:os exposes exactly loadavg/uptime/platform/arch/totalmem/
 * freemem/hostname — the measured surface. freemem is approximate
 * on macOS (vm.page_free_count * hw.pagesize).
 */
#ifndef MIKRO_URL_H
#define MIKRO_URL_H
#include "host.h"
#include "value.h"

const MNativeEntry* m_url_ctor_natives(uint32_t* count);
const MNativeEntry* m_url_methods_natives(uint32_t* count);
const MNativeEntry* m_urlsearchparams_ctor_natives(uint32_t* count);
const MNativeEntry* m_urlsearchparams_methods_natives(uint32_t* count);
const MNativeEntry* m_url_module_natives(uint32_t* count);
const MNativeEntry* m_os_natives(uint32_t* count);
const MNativeEntry* m_encode_uri_c_natives(uint32_t* count);
const MNativeEntry* m_decode_uri_c_natives(uint32_t* count);
const MNativeEntry* m_encode_uri_natives(uint32_t* count);  /* encodeURI  */
const MNativeEntry* m_decode_uri_natives(uint32_t* count);  /* decodeURI  */

/* absolute-URL parse for internal callers (fetch) — full UrlParts out */
typedef struct {
    char scheme[48];
    int isSpecial;
    int hasAuth;
    char host[512];
    char hostname[256];
    char port[16];
    char path[2048];
    char query[2048];
    char frag[2048];
} UrlParts;
int m_url_parse_absolute(const char* input, size_t len, UrlParts* out);

#endif
