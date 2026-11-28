/* TCP keepalive timings, shared by the MCU stack (tcp.c) and the host's
 * real sockets (platform/unix/sockopts.c). Plain macros: no other
 * includes, so a platform file can take them alone. */
#ifndef GOGO_NET_KEEPALIVE_H
#define GOGO_NET_KEEPALIVE_H

/* Keepalive (RFC 1122 4.2.3.6): a connection with nothing in flight that
 * has heard nothing from the peer for GOGO_NET_KEEPALIVE_IDLE_MS is probed
 * every GOGO_NET_KEEPALIVE_INTVL_MS; when GOGO_NET_KEEPALIVE_PROBES probes
 * go unanswered it is reset and its owner gets Closed{Timeout} (tcp.c).
 * IDLE_MS 0: no keepalive. */
#ifndef GOGO_NET_KEEPALIVE_IDLE_MS
#define GOGO_NET_KEEPALIVE_IDLE_MS 120000u
#endif
#ifndef GOGO_NET_KEEPALIVE_INTVL_MS
#define GOGO_NET_KEEPALIVE_INTVL_MS 10000u
#endif
#ifndef GOGO_NET_KEEPALIVE_PROBES
#define GOGO_NET_KEEPALIVE_PROBES 3u
#endif
/* With keepalive on, the probes are spaced and at least one is sent: an
 * interval of 0 would send them all at once and reset a live connection,
 * 0 probes reset it at the first idle expiry (and the host's TCP_KEEPCNT
 * refuses 0). C99: a negative array size fails the build otherwise. */
typedef char gogo_net_keepalive_sane[!GOGO_NET_KEEPALIVE_IDLE_MS ||
                                     (GOGO_NET_KEEPALIVE_INTVL_MS > 0u && GOGO_NET_KEEPALIVE_PROBES >= 1u) ? 1 : -1];
#endif
