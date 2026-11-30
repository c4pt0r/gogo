/* gogo_version and gogo_image_format (gogo.h): stateless, so linked by
 * libgogo and by a board with board ports alike (a driver may check the
 * version wherever it runs). */
#include "../include/gogo.h"
#include "image.h"
#include <stddef.h>

/* No size-first struct of gogo.h ends in padding: a field appended later
 * would land in bytes an older host never initialized (C99 need not zero
 * an automatic struct's padding, nor copy it), and the library could not
 * tell its 0 from garbage. Compiled by every build that has the API
 * (libgogo, a board with board ports, check32's 32-bit target), so a new
 * field that leaves a tail fails the build: end the struct on its
 * alignment with a reserved word. */
#define GOGO_NO_TAIL_PAD(T, last) \
    typedef char T##_no_tail_pad[sizeof(T) == offsetof(T, last) + sizeof(((T *)0)->last) ? 1 : -1]
GOGO_NO_TAIL_PAD(gogo_host, destroy);
GOGO_NO_TAIL_PAD(gogo_config, reserved2);
GOGO_NO_TAIL_PAD(gogo_wide_identity, domain_boot);
GOGO_NO_TAIL_PAD(gogo_port_driver, close);
GOGO_NO_TAIL_PAD(gogo_port_driver64, close);
GOGO_NO_TAIL_PAD(gogo_board_port, ctx);
GOGO_NO_TAIL_PAD(gogo_stats, mem_peak);
GOGO_NO_TAIL_PAD(gogo_image_info, n_exports);

/* gogo_config's size and last field, as every 0.3 host sends them: 72 and
 * 68 with 8-byte pointers, 64 and 60 with 4-byte ones (uint64_t 8-aligned,
 * as on ARM, RISC-V and Xtensa, or 4-aligned, as on i386: the same). A
 * change here is an ABI break. */
typedef char gogo_config_size[sizeof(gogo_config) == (sizeof(void *) == 8 ? 72u : 64u) ? 1 : -1];
typedef char gogo_config_last[offsetof(gogo_config, reserved2) == (sizeof(void *) == 8 ? 68u : 60u) ? 1 : -1];

uint32_t gogo_version(void) { return GOGO_VERSION; }

uint32_t gogo_image_format(void) { return IMAGE_VERSION; }
