#ifndef GOGO_SERVER_INBOX_POSIX_H
#define GOGO_SERVER_INBOX_POSIX_H
#include "inbox.h"

/* Borrowed, nonblocking, close-on-exec read fd for poll/epoll/kqueue.
 * Only the consumer uses it. Do not read/close it directly: use ack.
 * It remains valid until the owner's reference is released. */
int server_inbox_fd(const ServerInbox *in);
/* pthread_create with every asynchronous signal blocked in the new thread,
 * whatever the caller's mask: process signals (SIGINT/SIGTERM/SIGHUP...)
 * reach only the controlling thread, and runtime threads never see EINTR
 * from them. Synchronous fault signals stay deliverable. */
#include <pthread.h>
int server_thread_create(pthread_t *thread, void *(*run)(void *), void *arg);
#endif
