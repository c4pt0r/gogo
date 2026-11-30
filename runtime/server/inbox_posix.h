#ifndef GOGO_SERVER_INBOX_POSIX_H
#define GOGO_SERVER_INBOX_POSIX_H
#include "inbox.h"

/* Borrowed, nonblocking, close-on-exec read fd for poll/epoll/kqueue.
 * Only the consumer uses it. Do not read/close it directly: use ack.
 * It remains valid until the owner's reference is released. */
int server_inbox_fd(const ServerInbox *in);
#endif
