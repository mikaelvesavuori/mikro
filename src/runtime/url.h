/*
 * node:url / URL / URLSearchParams, node:os, and the encode/decodeURIComponent
 * globals — the measured service-bundle surface, on POSIX semantics.
 *
 * Documented deviations (see the profile's deviation 21):
 * - URL parsing is a subset of WHATWG, kept node-true where it
 * matters for a server: TAB/LF/CR are stripped and leading/trailing
 * C0 controls trimmed (node does the same — those bytes never reach
 * a socket via fetch); scheme; authority with userinfo preserved —
 * percent-encoded per the userinfo set and emitted in href (no
 * username/password properties, no toJSON()); hostname [brackets for
 * IPv6], lowercased; C0/space/DEL/non-ASCII in a host is a TypeError
 * for every scheme; port (digits only, else a TypeError; values
 * above 65535 are a TypeError); path percent-encoded per the path
 * set (percent-decoded %2e segments participate in dot-segment
 * normalization, which runs for every base-URL path); query and
 * fragment percent-encoded per the query/fragment sets (special
 * schemes also encode U+0027 in queries). No IDN/punycode, no
 * trailing-dot host handling, no port default elision
 * ("https://h:443/" keeps ":443").
 * - The empty ref ("") and fragment-only refs resolve against an
 * opaque (cannot-be-a-base) base; every other ref against an opaque
 * base is a TypeError (node-true). A path-bearing ref without '?'
 * drops the base query; a ref without path bytes inherits it.
 * - href/search are plain own props kept fresh by every mutating
 * URLSearchParams op through a "\x01url" back-reference — observable
 * behavior matches a getter for the mutation paths that exist;
 * setting .hash/.pathname/... directly does not recompute href
 * (node's accessors do, a documented subset limit).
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
    char userinfo[256];   /* raw userinfo, percent-encoded; "" when absent */
} UrlParts;
int m_url_parse_absolute(const char* input, size_t len, UrlParts* out);

#endif
