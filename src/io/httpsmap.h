#ifndef MIKRO_HTTPSMAP_H
#define MIKRO_HTTPSMAP_H

#include "url.h"

/* / : the loopback TLS-forwarder lane. Returns 1 when
 * the map covers p's hostname (p mutated in place to the mapped http
 * lane, hostHeader receives the original authority); 0 when nothing
 * applied; -1 with err filled for the loud refusals. */
int lane_apply(UrlParts* p, char hostHeader[312], char err[1024]);

#endif
