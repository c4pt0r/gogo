/* VM-lifetime compact identity binding. Owner thread only. */
#ifndef GOGO_PEER_VM_H
#define GOGO_PEER_VM_H
#include "registry.h"
#include "../../vm/actor.h"

typedef struct PeerVm {
    VmIdentity identity; /* first: reached from Vm.identity */
    PeerRegistry *registry;
} PeerVm;

/* Bind a fresh registry once, before any peer values are admitted. Existing
 * local Refs are allowed only if they fit Ref48. Ref allocation thereafter
 * stops before bit 48; every released Actor loses its exports before slot
 * reuse. Also permanently revokes a released door for this domain instance.
 * No network hooks are installed. v1 and v2 cannot share one VM.
 *
 * Binding, registry and its storage must outlive the VM (including stop/free).
 * They belong to this VM/domain lifetime, not to a node agent or connection:
 * disconnect only clears session proxies, never detaches or reinitializes
 * this binding. After VM destruction destroy them together. No detach API.
 * Callbacks must obey the registry's no-VM-reentry/no-yield transaction rule. */
PeerResult peer_vm_attach(PeerVm *binding, Vm *vm, PeerRegistry *registry);
bool peer_vm_matches(const Vm *vm, const PeerRegistry *registry);
#endif
