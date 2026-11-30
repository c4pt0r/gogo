/* Event ring: hands peripheral events from interrupt context to the
 * single-threaded scheduler without locks or allocation.
 *
 * One single-producer / single-consumer ring of GOGO_EVQ_CAP entries (a
 * power of two) per Vm: the indices sit among the Vm's hot scalars, the
 * slots at its end (actor.h). A producer names the VM it pushes to (an ISR
 * gets it through its handler argument), so two VMs never see each other's
 * events. The producer (an ISR or other async context) owns the
 * head index and only ever calls evq_push; the consumer (the scheduler)
 * owns the tail index and only ever calls evq_pop. Each side writes only its
 * own index and publishes it after the slot access, ordered with
 * vm_barrier(). When the ring is full the NEW event is dropped and
 * counted (the producer never touches the consumer's index), so the oldest
 * CAP events stay poppable in order.
 */
#ifndef GOGO_EVQ_H
#define GOGO_EVQ_H

#include <stdint.h>
#include <stdbool.h>
#include "config.h"

/* Captured on the owner thread when the port opens. Producers copy this
 * token; they must never read the VM's mutable incarnation table. */
#if GOGO_WIDE_IDENTITY
typedef uint64_t PortGeneration;
#else
typedef uint16_t PortGeneration;
#endif

typedef struct PortEvent {
    uint16_t port;
    PortGeneration gen;
    int32_t a, b;
    uint32_t time_ms;
} PortEvent;

struct Vm;

bool evq_push(struct Vm *vm, const PortEvent *e);   /* producer (ISR-safe); false + dropped++ when full */
bool evq_pop(struct Vm *vm, PortEvent *out);        /* consumer (scheduler) */
/* evq_empty (consumer: nothing to pop right now) and evq_dropped are
 * inline in actor.h, after Vm. */
void evq_reset(struct Vm *vm);                      /* tests and vm start; not concurrent-safe */

#endif
