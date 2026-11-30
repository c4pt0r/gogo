/* Single-owner, level-triggered readiness. Registrations carry a full
 * generation; stale kernel events never acquire a replacement fd's identity. */
#ifndef GOGO_SERVER_POLLER_H
#define GOGO_SERVER_POLLER_H
#include "inbox.h"

typedef struct ServerPoller ServerPoller;
typedef enum ServerPollBackend { SERVER_POLL_AUTO, SERVER_POLL_PORTABLE, SERVER_POLL_EPOLL, SERVER_POLL_KQUEUE } ServerPollBackend;
enum { SERVER_READ = 1, SERVER_WRITE = 2, SERVER_END = 4 };
typedef struct ServerPollEvent { uint32_t slot, events; uint64_t generation; } ServerPollEvent;

ServerResult server_poller_new(uint32_t capacity, ServerPollBackend backend, ServerPoller **out);
/* Does not own/close fd. events==0 removes the registration. Failure removes
 * the old registration too, so the caller must fail the associated session. */
ServerResult server_poller_set(ServerPoller *p, uint32_t slot, int fd, uint64_t generation, uint32_t events);
void server_poller_remove(ServerPoller *p, uint32_t slot);
/* >=0 event count, -1 on poller failure; EINTR is a zero-event wake. */
int server_poller_wait(ServerPoller *p, ServerPollEvent *events, uint32_t max, int timeout_ms);
ServerPollBackend server_poller_backend(const ServerPoller *p);
void server_poller_free(ServerPoller *p);
#endif
