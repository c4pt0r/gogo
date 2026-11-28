/* "test.pair": a pipe's two ends (Arg 0 and Arg 1). The close of either
 * end closes the other with gogo_port_close, whose close tries the first
 * back (GOGO_ECLOSED: its close has begun): closes nest. One pair at a
 * time. */
#include "gogo.h"

static gogo_port ends[2];

static int pair_open(void *ctx, gogo_vm *vm, gogo_port port, int32_t arg, const uint8_t *data, size_t len) {
    (void)ctx, (void)vm, (void)data, (void)len;
    if (arg < 0 || arg > 1) return GOGO_EINVAL;
    if (ends[arg]) return GOGO_EBUSY;
    ends[arg] = port;
    return 0;
}

static void pair_close(void *ctx, gogo_vm *vm, gogo_port port) {
    (void)ctx;
    int me = ends[0] == port ? 0 : 1;
    if (ends[!me]) (void)gogo_port_close(vm, ends[!me], GOGO_E_CLOSED);   /* its owner learns this end is gone */
    ends[me] = 0;
}

static const gogo_port_driver pair = { .size = sizeof(gogo_port_driver), .open = pair_open, .close = pair_close };

GOGO_BOARD_PORT("test.pair", &pair, NULL);
