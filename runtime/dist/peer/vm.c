#include "vm.h"
#include "../../vm/config.h"

static void released(Vm *vm, term pid) {
    const PeerVm *binding = (const PeerVm *)vm->identity;
    GOGO_ASSERT(!binding->registry->transaction);
    (void)peer_export_forget(binding->registry, pid);
}

PeerResult peer_vm_attach(PeerVm *binding, Vm *vm, PeerRegistry *registry) {
    if (!binding || !vm || !registry || !peer_domain_valid(&registry->config.self) ||
        registry->config.local_slots != vm->table_cap || registry->config.port_base != vm->port_base ||
        !actor_lookup_live(vm, registry->config.door)) return PEER_INVALID;
    if (vm->identity || vm->dist || registry->transaction) return PEER_BUSY;
    if (!vm->next_ref || vm->next_ref > PEER_REF48_MAX+1) return PEER_EXHAUSTED;
    if (registry->next_export != 1 || registry->origin_count || registry->retired_proxies) return PEER_BUSY;
    for (uint32_t i = 0; i < registry->config.export_capacity; i++)
        if (registry->config.exports[i].local) return PEER_BUSY;
    for (uint32_t i = 0; i < registry->config.proxy_capacity; i++)
        if (registry->config.proxies[i].active || registry->config.proxies[i].generation != 1) return PEER_BUSY;
    *binding = (PeerVm){ .identity = { PEER_REF48_MAX, released }, .registry = registry };
    vm->identity = &binding->identity;
    return PEER_OK;
}

bool peer_vm_matches(const Vm *vm, const PeerRegistry *registry) {
    return vm && vm->identity && vm->identity->released == released &&
           vm->identity->ref_max == PEER_REF48_MAX &&
           ((const PeerVm *)vm->identity)->registry == registry;
}
