#include "wide.h"
#if GOGO_WIDE_IDENTITY
#include "heap.h"
#include "msg.h"
#include "out.h"
#include "../include/gogo_errors.h"
#include <string.h>

static bool nonzero(const uint8_t *p, uint32_t n) {
    uint8_t any = 0;
    for (uint32_t i = 0; i < n; i++) any |= p[i];
    return any != 0;
}
bool wide_valid(uint32_t kind, const uint8_t id[WIDE_ID_BYTES]) {
    return wide_kind(kind) && id && nonzero(id, 16) && nonzero(id+16, 16) &&
           nonzero(id+36, 8) && (kind == K_PID || nonzero(id+44, 8));
}
const uint8_t *wide_body(const uint32_t *obj) {
    if (!obj || hdr_words(obj[0]) != WIDE_ID_WORDS) return NULL;
    const uint8_t *id = (const uint8_t *)(obj+1);
    return wide_valid(hdr_kind(obj[0]), id) ? id : NULL;
}
uint32_t wide_new(Vm *vm, Actor *a, uint32_t kind, const uint8_t id[WIDE_ID_BYTES], term *out) {
    if (!out || !wide_valid(kind, id)) return R_BAD_CODE;
    uint8_t copy[WIDE_ID_BYTES]; memcpy(copy, id, sizeof copy);
    uint32_t off = heap_alloc(vm, a, WIDE_ID_WORDS, NULL, 0);
    if (off == UINT32_MAX) return R_OUT_OF_MEMORY;
    a->mem[off] = hdr_make(WIDE_ID_WORDS, kind);
    memcpy(a->mem+off+1, copy, sizeof copy);
    *out = term_from_ref(off); return R_NORMAL;
}
bool wide_equal(const Vm *vm, const Actor *a, term x, term y, bool *equal) {
    const uint32_t *ox = obj_of(vm, a, x), *oy = obj_of(vm, a, y);
    const uint8_t *px = wide_body(ox), *py = wide_body(oy);
    if (!px && !py) return false;
    *equal = px && py && hdr_kind(ox[0]) == hdr_kind(oy[0]) && !memcmp(px, py, WIDE_ID_BYTES);
    return true;
}
static uint64_t number(const uint8_t *p, uint32_t n) {
    uint64_t v = 0;
    while (n) v = v << 8 | p[--n];
    return v;
}
static void store(uint8_t *p, uint64_t value, uint32_t n) {
    for (uint32_t i = 0; i < n; i++) { p[i] = (uint8_t)value; value >>= 8; }
}
static void released(Vm *vm, term pid) {
    VmWide *w = (VmWide *)(uintptr_t)vm->identity;
    uint32_t slot = term_pid_slot(pid);
    uint64_t id = w->generations[slot] << 16 | slot;
    if (w->dispatch) w->dispatch->released(vm, actor_lookup(vm, pid), w->door == id ? 0 : id);
    if (w->door == id) w->door = 0; /* never rebind ID zero in this domain */
}
VmWide *wide_state(const Vm *vm) {
    return vm && vm->identity && vm->identity->released == released
         ? (VmWide *)(uintptr_t)vm->identity : NULL;
}
int wide_message(Vm *vm, Actor *from, const uint8_t to[WIDE_ID_BYTES], uint64_t serial, term body, unsigned kind) {
    VmWide *w = wide_state(vm);
    return w && w->dispatch ? w->dispatch->message(vm, from, to, serial, body, kind)
                           : msg_send(vm, from, T_ZEROPID, body);
}
void wide_call_done(Vm *vm, Actor *caller, uint64_t serial) {
    VmWide *w = wide_state(vm);
    if (w && w->dispatch && serial) w->dispatch->call_done(vm, caller, serial);
}
int wide_vm_init(Vm *vm, const uint8_t domain[WIDE_DOMAIN_BYTES]) {
    if (!vm || !vm->table || !vm->table_cap || !domain || !nonzero(domain, 16) ||
        !nonzero(domain+16, 16) || !nonzero(domain+36, 8))
        return GOGO_E_BADARG;
    if (vm->identity || vm->dist || vm->live || vm->port_n || vm->next_ref != 1 || vm->run_state)
        return GOGO_E_BUSY;
    size_t bytes = sizeof(VmWide) + ((size_t)vm->table_cap + vm->port_max)*sizeof(uint64_t);
    VmWide *w = va_alloc(vm, bytes);
    if (!w) return GOGO_E_NOMEMORY;
    memset(w, 0, bytes);
    w->policy = (VmIdentity){UINT64_MAX, released};
    memcpy(w->domain, domain, WIDE_DOMAIN_BYTES);
    w->actors = vm->table_cap; w->ports = vm->port_max;
    vm->identity = &w->policy;
    return GOGO_E_OK;
}
static bool native_actor(const Vm *vm, const VmWide *w, const Actor *actor, uint32_t *slot) {
    if (!actor || !vm->table || vm->table_cap != w->actors) return false;
    *slot = term_pid_slot(actor->id);
    return *slot < w->actors && vm->table[*slot] == (uintptr_t)actor && w->generations[*slot];
}
int wide_bind_door(Vm *vm, Actor *door) {
    VmWide *w = wide_state(vm); uint32_t slot;
    if (!w || !native_actor(vm, w, door, &slot) || door->state == A_EXITED || (door->flags & AF_EXIT_PENDING))
        return GOGO_E_BADARG;
    if (w->door_bound || w->published) return GOGO_E_BUSY;
    w->door = w->generations[slot] << 16 | slot; w->door_bound = true;
    return GOGO_E_OK;
}
bool wide_actor_available(const Vm *vm, uint32_t slot) {
    const VmWide *w = wide_state(vm);
    return !w || (slot < w->actors && w->generations[slot] < WIDE_GENERATION_MAX);
}
void wide_actor_born(Vm *vm, uint32_t slot) {
    VmWide *w = wide_state(vm);
    if (w) { GOGO_ASSERT(wide_actor_available(vm, slot)); w->generations[slot]++; }
}
bool wide_port_available(const Vm *vm, uint32_t index) {
    const VmWide *w = wide_state(vm);
    return !w || (index < w->ports && w->generations[w->actors+index] < WIDE_GENERATION_MAX);
}
void wide_port_born(Vm *vm, uint32_t index) {
    VmWide *w = wide_state(vm);
    if (w) { GOGO_ASSERT(wide_port_available(vm, index)); w->generations[w->actors+index]++; }
}
bool wide_actor_address(Vm *vm, const Actor *actor, uint8_t out[WIDE_ID_BYTES]) {
    VmWide *w = wide_state(vm); uint32_t slot;
    if (!w || !out || !native_actor(vm, w, actor, &slot)) return false;
    uint64_t id = w->generations[slot] << 16 | slot;
    memcpy(out, w->domain, WIDE_DOMAIN_BYTES); store(out+44, id == w->door ? 0 : id, 8);
    w->published = true; return true;
}
bool wide_port_address(Vm *vm, const Port *port, uint8_t out[WIDE_ID_BYTES]) {
    VmWide *w = wide_state(vm);
    if (!w || !out || !port || !port->drv) return false;
    uint32_t slot = term_pid_slot(port->id), index = slot - vm->port_base;
    if (index >= vm->port_n || index >= w->ports || port_at(vm, index) != port ||
        !w->generations[w->actors+index]) return false;
    memcpy(out, w->domain, WIDE_DOMAIN_BYTES);
    store(out+44, w->generations[w->actors+index] << 16 | slot, 8);
    w->published = true; return true;
}
static bool local(const VmWide *w, uint32_t kind, const uint8_t id[WIDE_ID_BYTES]) {
    return w && wide_valid(kind, id) && !memcmp(w->domain, id, WIDE_DOMAIN_BYTES);
}
Actor *wide_actor_lookup(Vm *vm, const uint8_t id[WIDE_ID_BYTES]) {
    const VmWide *w = wide_state(vm);
    if (!local(w, K_PID, id) || !vm->table || vm->table_cap != w->actors) return NULL;
    uint64_t serial = number(id+44, 8);
    if (!serial) serial = w->door;
    else if (serial == w->door) return NULL; /* only the canonical door ID */
    uint32_t slot = (uint16_t)serial;
    if (!serial || slot >= w->actors || w->generations[slot] != serial >> 16 ||
        (vm->table[slot] & 1u)) return NULL;
    Actor *a = (Actor *)vm->table[slot];
    return a->state != A_EXITED && !(a->flags & AF_EXIT_PENDING) ? a : NULL;
}
Port *wide_port_lookup(Vm *vm, const uint8_t id[WIDE_ID_BYTES]) {
    const VmWide *w = wide_state(vm);
    if (!local(w, K_PORT_PID, id)) return NULL;
    uint64_t serial = number(id+44, 8);
    uint32_t slot = (uint16_t)serial, index = slot - vm->port_base;
    if (index >= vm->port_n || index >= w->ports || w->generations[w->actors+index] != serial >> 16)
        return NULL;
    Port *p = port_at(vm, index);
    return p->drv ? p : NULL;
}
Actor *wide_actor_value(Vm *vm, const Actor *owner, term pid) {
    if (!owner || actor_lookup(vm, owner->id) != owner) return NULL;
    const uint32_t *o = obj_of(vm, owner, pid);
    return o && hdr_kind(o[0]) == K_PID ? wide_actor_lookup(vm, wide_body(o)) : NULL;
}
Port *wide_port_value(Vm *vm, const Actor *owner, term pid) {
    if (!owner || actor_lookup(vm, owner->id) != owner) return NULL;
    const uint32_t *o = obj_of(vm, owner, pid);
    return o && hdr_kind(o[0]) == K_PORT_PID ? wide_port_lookup(vm, wide_body(o)) : NULL;
}
static const uint32_t *pid_object(const Vm *vm, const Actor *owner, term value) {
    const VmWide *w = wide_state(vm); uint32_t slot;
    if (!owner || (w && !native_actor(vm, w, owner, &slot))) return NULL;
    const uint32_t *o = obj_of(vm, owner, value);
    return o && (hdr_kind(o[0]) == K_PID || hdr_kind(o[0]) == K_PORT_PID) && wide_body(o) ? o : NULL;
}
bool pid_is_value(const Vm *vm, const Actor *owner, term value) {
    return wide_state(vm) ? value == T_ZEROPID || pid_object(vm, owner, value) != NULL : term_is_pid(value);
}
term pid_native(Vm *vm, const Actor *owner, term value) {
    if (!wide_state(vm)) return value;
    Actor *a = wide_actor_value(vm, owner, value);
    if (a) return a->id;
    Port *p = wide_port_value(vm, owner, value);
    return p ? p->id : T_ZEROPID;
}
bool pid_is_remote(const Vm *vm, const Actor *owner, term value) {
    const VmWide *w = wide_state(vm);
    if (!w) return vm_dist_of(vm, value) != NULL;
    const uint32_t *o = pid_object(vm, owner, value);
    return o && hdr_kind(o[0]) == K_PID && memcmp(w->domain, o+1, WIDE_DOMAIN_BYTES) != 0;
}
bool wide_pid_snapshot(const Vm *vm, const Actor *owner, term value, uint32_t out[WIDE_ID_WORDS]) {
    const uint32_t *o = pid_object(vm, owner, value);
    if (!o) return false;
    memcpy(out, o, WIDE_ID_WORDS*4u); return true;
}
bool wide_pid_native_object(Vm *vm, term native, uint32_t out[WIDE_ID_WORDS]) {
    Actor *a = actor_lookup(vm, native);
    if (a) {
        if (!wide_actor_address(vm, a, (uint8_t *)(out+1))) return false;
        out[0] = hdr_make(WIDE_ID_WORDS, K_PID); return true;
    }
    if (!port_is(vm, native)) return false;
    uint32_t i = term_pid_slot(native)-vm->port_base;
    if (i >= vm->port_n) return false;
    Port *p = port_at(vm, i);
    if (p->id != native || !wide_port_address(vm, p, (uint8_t *)(out+1))) return false;
    out[0] = hdr_make(WIDE_ID_WORDS, K_PORT_PID); return true;
}
uint32_t pid_box(Vm *vm, Actor *owner, term native, term *out) {
    if (!wide_state(vm) || native == T_ZEROPID) { *out = native; return R_NORMAL; }
    uint32_t slot;
    if (!native_actor(vm, wide_state(vm), owner, &slot)) return R_BAD_CODE;
    uint32_t object[WIDE_ID_WORDS];
    if (!wide_pid_native_object(vm, native, object)) return R_BAD_CODE;
    return wide_new(vm, owner, hdr_kind(object[0]), (const uint8_t *)(object+1), out);
}
uint32_t pid_msg_words(const Vm *vm, term native) {
    return wide_state(vm) && native != T_ZEROPID ? WIDE_ID_WORDS : 0;
}
bool pid_msg_put(Vm *vm, uint32_t *data, uint32_t *at, term native, term *out) {
    if (!pid_msg_words(vm, native)) { *out = native; return true; }
    if (!wide_pid_native_object(vm, native, data + *at)) return false;
    *out = term_from_ref(*at); *at += WIDE_ID_WORDS; return true;
}
bool wide_ref_address(const Vm *vm, uint64_t serial, uint8_t out[WIDE_ID_BYTES]) {
    const VmWide *w = wide_state(vm);
    if (!w || !serial || !out) return false;
    memcpy(out, w->domain, WIDE_DOMAIN_BYTES); store(out+44, serial, 8);
    return true;
}
term wide_ref_new(Vm *vm, Actor *owner, uint32_t *why) {
    const VmWide *w = wide_state(vm); uint32_t slot;
    if (!w || !native_actor(vm, w, owner, &slot)) { if (why) *why = R_BAD_CODE; return T_NIL; }
    if (!vm->next_ref) { if (why) *why = R_SYSTEM_LIMIT; return T_NIL; }
    uint8_t id[WIDE_ID_BYTES]; (void)wide_ref_address(vm, vm->next_ref, id);
    term value; uint32_t result = wide_new(vm, owner, K_WIDE_REF, id, &value);
    if (result) { if (why) *why = result; return T_NIL; }
    vm->next_ref++;
    return value;
}
bool wide_ref_local(const Vm *vm, const Actor *owner, term ref, uint64_t *serial) {
    const VmWide *w = wide_state(vm); uint32_t slot;
    if (!serial || !w || !native_actor(vm, w, owner, &slot)) return false;
    if (ref == T_ZEROREF) { *serial = 0; return true; }
    const uint32_t *o = obj_of(vm, owner, ref); const uint8_t *id = wide_body(o);
    if (!o || hdr_kind(o[0]) != K_WIDE_REF || !local(w, K_WIDE_REF, id)) return false;
    *serial = number(id+44, 8); return true;
}
static void hex(Out *out, const uint8_t *p) {
    static const char digits[] = "0123456789abcdef";
    char text[32];
    for (uint32_t i = 0; i < 16; i++) { text[2*i] = digits[p[i] >> 4]; text[2*i+1] = digits[p[i] & 15]; }
    out_bytes(out, text, sizeof text);
}
void wide_print(Out *out, uint32_t kind, const uint8_t id[WIDE_ID_BYTES]) {
    out_str(out, kind == K_PID ? "<pid " : kind == K_PORT_PID ? "<port " : "<ref ");
    hex(out, id); out_str(out, "/"); hex(out, id+16); out_str(out, "/");
    out_dec(out, number(id+32, 4), false); out_str(out, ":");
    out_dec(out, number(id+36, 8), false); out_str(out, "/");
    out_dec(out, number(id+44, 8), false); out_str(out, ">");
}
#endif
