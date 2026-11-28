/* One boot path for a board's firmware (ESP32-S3) and the unix VM: from
 * an image to a running VM on the board's hardware, in the order the
 * subsystems need. Pure C99; not part of libgogo (an embedded VM boots
 * through gogo_new / gogo_load instead).
 *
 * The board keeps every piece of state (runtime/ keeps none): the Vm
 * (too big for most stacks), its VfsState, InputState and NetState, in a
 * BoardRun it fills, plus hooks for what only it does. */
#ifndef GOGO_BOARD_MAIN_H
#define GOGO_BOARD_MAIN_H

#include <stdint.h>
#include "host.h"

struct Vm;
struct VmParams;
struct VfsState;
struct InputState;
struct NetState;

typedef struct BoardRun {
    struct Vm *vm;
    /* The VM's parameters (params.h), resolved by the board
     * (vm_params_resolve: its flags, the config keys, its defaults):
     * max_actors is vm_init's actor table, the rest vm_params_apply's.
     * NULL: the build's defaults and the config keys, resolved here. If
     * the VM does not fit with them (out of memory at vm_init or the
     * boot), the keys that changed them are named on stream 2 and it
     * boots with defaults (NULL: vm_params_default): what the platform
     * keeps whatever its keys say (gogovm: its defaults with its flags). */
    const struct VmParams *params, *defaults;
    struct VfsState *vfs;              /* NULL: no file system builtin */
    struct InputState *input;          /* NULL: no input source */
    struct NetState *net;              /* NULL: no network in this run */
    /* net_install (runtime/net), set by a build that has the network: a
     * pointer, so a build without it links no net code. */
    void (*net_install)(struct Vm *vm, struct NetState *st);
    /* Optional hooks, each with ctx:
     *  - booting: after vm_init, before vm_boot (unix: the wall clock);
     *  - ready: every subsystem attached, before the run;
     *  - run: runs the VM, returns its result (NULL: vm_run). */
    void (*booting)(struct Vm *vm, void *ctx);
    void (*ready)(struct Vm *vm, void *ctx);
    int (*run)(struct Vm *vm, void *ctx);
    void *ctx;
    /* A build with board ports (GOGO_BOARD_PORTS, board_ports.h): the
     * host table their posts and posters allocate from and wake through,
     * whose alloc, free and wake any task may call (the ESP's VM arena
     * may not be used from another task). NULL: h. */
    const gogo_host *ports_host;
    /* The board ports the build should have, comma-separated (the ESP:
     * CONFIG_GOGO_BOARD_PORT_NAMES), each one missing said at boot
     * (board_ports_expect); NULL or "": no check. */
    const char *ports_expected;
} BoardRun;

/* Boots words (nwords, the image) as module 0 on board b with host h
 * (its ctx NULL), and runs it: vm_init, vm_params_apply, the board ports
 * (a build with GOGO_BOARD_PORTS: registered the first time, then their
 * driver list and post inbox), booting, vm_boot (the requirement
 * check), then net_install (with r->net), vfs_init (mounting the board's
 * file systems), input_install, in that order, then ready and the run.
 * Returns VM_BOOT_OK after the run, with its result in *run_rc; else the
 * boot's error, with nothing attached and nothing run: VM_BOOT_NO_MEMORY,
 * VM_BOOT_REFUSED (the refusal line is written: a requirement the board
 * lacks, or no event source slot left for the board ports) or an image
 * error (IMG_ERR_*, negative). */
int gogo_board_main(const VmBoard *b, const gogo_host *h, BoardRun *r, const uint32_t *words, uint32_t nwords,
                    int *run_rc);

#endif
