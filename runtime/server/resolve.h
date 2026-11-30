/* The "resolve" port: host name resolution for server domains, run on the
 * bounded blocking pool (blocking.h). gogo/resolve is its library.
 *
 * Protocol (owner-only): port.Open("resolve", port.Host{}); the owner
 * sends port.Post{Kind: timeoutMs (1..60000), Data: name (1..253 bytes)};
 * the port answers its owner with one port.Post{From: the port, Kind:
 * code, Data: addresses}: code 0 with 1..8 IPv4 addresses (4 bytes each,
 * big-endian, in resolver order, duplicates removed), or a shared error
 * code (errors.NotFound, Timeout, IO, BadArg, Busy, Closed, NoMemory).
 * One request at a time per port: a second is answered Busy.
 *
 * Threading. The command handler runs on the VM owner: it copies the name
 * into a pool task and records (port index, full port incarnation, task
 * id, deadline) in an owner-only table. A pool thread runs getaddrinfo on
 * that copy and writes addresses into the task. The owner takes the
 * completion, checks the domain generation (pool client) and the port
 * incarnation, and only then builds the message. Closing the port or
 * reaching the deadline cancels the task; a late result is dropped.
 */
#ifndef GOGO_SERVER_RESOLVE_H
#define GOGO_SERVER_RESOLVE_H
#include "blocking.h"

struct Vm;
struct PortDriver;

#define SERVER_RESOLVE_OP 0u
#define SERVER_RESOLVE_ADDRESSES 8u
#define SERVER_RESOLVE_NAME_MAX 253u

/* Resolver behind the op: fills up to cap IPv4 addresses (host order) and
 * returns 0 or a positive GOGO_E_* code. Runs on a pool thread; may block.
 * NULL uses getaddrinfo (AF_INET). Tests and embedding hosts may replace
 * it; its ctx must stay valid while any pool thread may run it. */
typedef int (*ServerResolveFn)(void *ctx, const char *name, uint32_t *ipv4, size_t cap, size_t *count);
typedef struct ServerResolveHook { ServerResolveFn fn; void *ctx; } ServerResolveHook;

/* Blocking op adapter; ctx is a ServerResolveHook * (NULL: getaddrinfo).
 * The hook struct and its ctx belong to the caller and must outlive every
 * pool thread that may run it (server_blocking_detached() == 0). */
int server_resolve_op(void *ctx, const ServerBlockingWork *work, size_t *output_length);

/* VM owner only. attach registers the port's event source for this VM
 * incarnation and takes ownership of client; detach (after vm_stop has
 * closed every port) closes the client. slots bounds outstanding requests
 * of this VM. */
bool server_resolve_attach(struct Vm *vm, ServerBlockingClient *client, uint32_t slots);
void server_resolve_detach(struct Vm *vm);

extern const struct PortDriver server_resolve_driver;
#endif
