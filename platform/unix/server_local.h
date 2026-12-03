/* gogo-server's local mode (gogo-server APP.ggb, which 'gogo run' starts
 * for target host): the board ports this computer can emulate, for the
 * one domain, as gogovm has them (platform/unix, the *_unix.c files): the screen on
 * the terminal, GPIO, and the keyboard, battery, motion sensor, infrared
 * and audio simulated from standard input (input_unix.c). Their state is
 * the process's, so there is one local domain per process. */
#ifndef GOGO_SERVER_LOCAL_H
#define GOGO_SERVER_LOCAL_H

#include "worker.h"

/* The hooks a local domain runs with (ServerRuntimeConfig.local). */
extern const ServerLocalPorts server_local_ports;

/* The hooks of board profile p simulated on this computer (gogo-server
 * --board P --simulate): p's drivers only (gpio with p's pins, reserved
 * lines and aliases; the screen at p's grid when p has one) and /flash
 * only. Call once, before the runtime is made. */
struct BoardProfile;
const ServerLocalPorts *server_local_board_sim(const struct BoardProfile *p);

#endif
