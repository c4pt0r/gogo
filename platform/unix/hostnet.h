/* gogovm --host-net (or GOGO_NET=host): the "tcp" and "tcp_listen" ports on
 * the host's own sockets instead of the simulated MCU stack, so a host VM
 * can be a real network peer (the server node of gogo/node). */
#ifndef GOGO_HOSTNET_H
#define GOGO_HOSTNET_H

#include "port.h"

struct Vm;
struct pollfd;
struct ServerReactorConfig;
struct ServerReactorStats;
struct ServerReactor;

extern const PortDriver hostnet_tcp_driver;
extern const PortDriver hostnet_listen_driver;
/* Node ports take their tcp connections over (runtime/dist, DistCarrier). */
extern const struct DistCarrier hostnet_carrier;

/* All calls (including port callbacks) run on this VM's owner thread.
 * Different VMs have independent state and may run concurrently.
 * Install after vm_init, before opening sockets. Idempotent; false on
 * allocation failure or when no event-source slot remains. */
bool hostnet_install(struct Vm *vm);
/* Opt-in connected-socket offload. Call after install, before opening
 * ports. Listener/dial/handshake remain on the owner; carried connections
 * use the reactor. NULL config supplies bounded defaults. */
bool hostnet_enable_reactor(struct Vm *vm, const struct ServerReactorConfig *config);
/* Borrow a process reactor; it must outlive uninstall and every call here.
 * The VM retains its own bounded RX inbox, tagged with domain/boot. Close
 * this VM's ports then uninstall before freeing the shared reactor. */
bool hostnet_share_reactor(struct Vm *vm, struct ServerReactor *reactor, uint32_t domain, uint64_t boot);
bool hostnet_reactor_stats(const struct Vm *vm, struct ServerReactorStats *out);

/* Releases the state and unregisters its source. Close all hostnet tcp,
 * listener and carried node ports first (normally vm_stop). False while
 * any remain; does not alter them. Idempotent when already uninstalled. */
bool hostnet_uninstall(struct Vm *vm);

/* Fds the host should wait for: p NULL counts, otherwise writes at most
 * max entries and returns how many. Run on the owner thread, like the
 * source's polling; the normal source drain collects readiness itself.
 * The host owns wait/wake integration, not a process-global hook here. */
int hostnet_pollfds(const struct Vm *vm, struct pollfd *p, int max);

#endif
