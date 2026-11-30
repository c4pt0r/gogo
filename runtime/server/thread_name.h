/* Names the calling host thread for per-thread CPU accounting (ps -M,
 * /proc/PID/task/TID/comm, perf). Best effort; at most 15 characters. */
#ifndef GOGO_SERVER_THREAD_NAME_H
#define GOGO_SERVER_THREAD_NAME_H
#if defined(__linux__)
#include <sys/prctl.h>
static inline void server_thread_name(const char *name) { (void)prctl(PR_SET_NAME, name, 0, 0, 0); }
#elif defined(__APPLE__)
int pthread_setname_np(const char *name);
static inline void server_thread_name(const char *name) { (void)pthread_setname_np(name); }
#else
static inline void server_thread_name(const char *name) { (void)name; }
#endif
#endif
