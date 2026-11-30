/* Owner-local wide identity values. A 32-bit term is a relocatable heap
 * reference, not a proxy slot or an index into an origin table. */
#ifndef GOGO_WIDE_H
#define GOGO_WIDE_H
#include "actor.h"

#define WIDE_ID_BYTES 52u
#define WIDE_ID_WORDS 14u
#define WIDE_DOMAIN_BYTES 44u

static inline bool wide_kind(uint32_t kind) {
#if GOGO_WIDE_IDENTITY
    return kind == K_PID || kind == K_PORT_PID || kind == K_WIDE_REF;
#else
    (void)kind; return false;
#endif
}

#if GOGO_WIDE_IDENTITY
enum { WIDE_SEND, WIDE_CALL, WIDE_REPLY };
/* Owner-local remote operations. Addresses are stable snapshots, not heap
 * pointers. Hooks must not GC/yield/reenter the VM. Storage lives until VM
 * destruction. Only the peer dispatcher installs these; v1 stays separate. */
typedef struct WideDispatch {
    int (*message)(Vm *vm, Actor *from, const uint8_t to[WIDE_ID_BYTES],
                   uint64_t serial, term body, unsigned kind);
    void (*call_done)(Vm *vm, Actor *caller, uint64_t serial);
    void (*released)(Vm *vm, Actor *actor, uint64_t id);
    uint32_t (*monitor)(Vm *vm, Actor *actor, const uint8_t to[WIDE_ID_BYTES], uint64_t serial);
    bool (*link)(Vm *vm, Actor *actor, const uint8_t to[WIDE_ID_BYTES], bool on);
    void (*demonitor)(Vm *vm, Actor *actor, uint64_t serial);
    bool (*kill)(Vm *vm, Actor *actor, const uint8_t to[WIDE_ID_BYTES], uint32_t code);
    void (*exited)(Vm *vm, Actor *actor, uint32_t code);
} WideDispatch;
#endif

/* Language/native boundary. A resolved compact handle is owner-local;
 * a native resource retaining it must tie it to live-entity cleanup.
 * Wide mode never accepts a private compact PID as a language address. */
#if GOGO_WIDE_IDENTITY
bool pid_is_value(const Vm *vm, const Actor *owner, term value);
term pid_native(Vm *vm, const Actor *owner, term value);
bool pid_is_remote(const Vm *vm, const Actor *owner, term value);
uint32_t pid_box(Vm *vm, Actor *owner, term native, term *out);
/* Native message builders: reserve extra words, then append the complete
 * PID at *at and return its message-relative term. No allocation/GC.
 * Call on the owner thread while the native entity is still present;
 * a saved compact handle cannot reconstruct an old incarnation. */
uint32_t pid_msg_words(const Vm *vm, term native);
bool pid_msg_put(Vm *vm, uint32_t *data, uint32_t *at, term native, term *out);
/* Snapshots are raw objects, independent of a moving heap. Native export
 * includes an exiting Actor for preallocated notifications. */
bool wide_pid_snapshot(const Vm *vm, const Actor *owner, term value, uint32_t out[WIDE_ID_WORDS]);
bool wide_pid_native_object(Vm *vm, term native, uint32_t out[WIDE_ID_WORDS]);
#else
static inline bool pid_is_value(const Vm *vm, const Actor *a, term t) { (void)vm; (void)a; return term_is_pid(t); }
static inline term pid_native(Vm *vm, const Actor *a, term t) { (void)vm; (void)a; return t; }
static inline bool pid_is_remote(const Vm *vm, const Actor *a, term t) { (void)a; return vm_dist_of(vm, t) != NULL; }
static inline uint32_t pid_box(Vm *vm, Actor *a, term t, term *out) { (void)vm; (void)a; *out = t; return R_NORMAL; }
static inline uint32_t pid_msg_words(const Vm *vm, term t) { (void)vm; (void)t; return 0; }
static inline bool pid_msg_put(Vm *vm, uint32_t *d, uint32_t *at, term t, term *out) {
    (void)vm; (void)d; (void)at; *out = t; return true;
}
#endif

#if GOGO_WIDE_IDENTITY
/* Internal native lifecycle state. One owner; installed once before any
 * application Actors/ports/Refs are created. Allocation belongs to Vm.va and lives until
 * the VM is destroyed, not until a transport disconnects. No detach/reset.
 * Slot counters retain all 48 bits: private compact handles are never a
 * substitute for a full public identity. Native holders must follow the
 * audited entity/VM lifetime rules; async holders keep full incarnations.
 * The embedding profile is experimental; peer integration is unfinished.
 * A slot at WIDE_GENERATION_MAX is permanently retired after release. */
#define WIDE_GENERATION_MAX (UINT64_MAX >> 16)
typedef struct VmWide {
    VmIdentity policy; /* first: Vm.identity points here */
    uint8_t domain[WIDE_DOMAIN_BYTES];
    uint32_t actors, ports;
    uint64_t door; /* actual slot incarnation; zero after door exit */
    bool door_bound, published;
    bool codec_busy; /* owner-local admission transaction; guards every codec for this VM */
    const WideDispatch *dispatch;
    uint64_t generations[]; /* actors first, then ports; monotonically increasing */
} VmWide;
VmWide *wide_state(const Vm *vm);
/* Message result as msg_send. Without a route/dispatcher validates the body
 * as a dropped local message and returns 1; no hidden compact proxy. */
int wide_message(Vm *vm, Actor *from, const uint8_t to[WIDE_ID_BYTES], uint64_t serial, term body, unsigned kind);
void wide_call_done(Vm *vm, Actor *caller, uint64_t serial);
/* GOGO_E_* result, with no partially installed state on failure. Internal
 * primitive: embedding callers use gogo_set_wide_identity before load.
 * Installing identities alone does not enable a peer server runtime. */
int wide_vm_init(Vm *vm, const uint8_t domain[WIDE_DOMAIN_BYTES]);
/* Bind at startup before publishing any local identity. Door ID zero then
 * uniquely names this Actor; it cannot be rebound within this instance. */
int wide_bind_door(Vm *vm, Actor *door);
bool wide_actor_available(const Vm *vm, uint32_t slot);
void wide_actor_born(Vm *vm, uint32_t slot);
bool wide_port_available(const Vm *vm, uint32_t index);
void wide_port_born(Vm *vm, uint32_t index);
/* Export current native entities; no allocation. Includes an exiting Actor
 * until actor_free, for preallocated exit notifications. Only open ports.
 * Marks identities published, fixing the startup door binding. */
bool wide_actor_address(Vm *vm, const Actor *actor, uint8_t out[WIDE_ID_BYTES]);
bool wide_port_address(Vm *vm, const Port *port, uint8_t out[WIDE_ID_BYTES]);
/* Resolve complete addresses in this exact domain, checking the full
 * incarnation in O(1), and return only live/non-pending entities. */
Actor *wide_actor_lookup(Vm *vm, const uint8_t id[WIDE_ID_BYTES]);
Port *wide_port_lookup(Vm *vm, const uint8_t id[WIDE_ID_BYTES]);
/* Context-aware lookup of language values. No fallback to compact PIDs. */
Actor *wide_actor_value(Vm *vm, const Actor *owner, term pid);
Port *wide_port_value(Vm *vm, const Actor *owner, term pid);
/* Local Ref creation: writes the complete origin and full u64 serial;
 * ordinary imported Ref bytes do not consume this counter. Address export
 * does not allocate or advance the counter (preallocated notifications). */
bool wide_ref_address(const Vm *vm, uint64_t serial, uint8_t out[WIDE_ID_BYTES]);
term wide_ref_new(Vm *vm, Actor *owner, uint32_t *why);
bool wide_ref_local(const Vm *vm, const Actor *owner, term ref, uint64_t *serial);

/* Bytes are canonical little-endian full identity data, not C struct
 * layout: PeerID[16], PeerBoot[16], DomainID:u32, DomainBoot:u64, ID:u64.
 * PeerID/PeerBoot/DomainBoot are nonzero. Actor ID 0 is the domain door;
 * Ref/port ID 0 is forbidden. Zero language values keep their specials.
 * Address bytes carry no authority: routing, instance/session admission
 * and reply permissions belong to the owning runtime/peer dispatcher. */
bool wide_valid(uint32_t kind, const uint8_t id[WIDE_ID_BYTES]);
/* Validated body or NULL. obj must already have a checked heap extent
 * (obj_of), or be a freshly allocated object. */
const uint8_t *wide_body(const uint32_t *obj);
/* R_NORMAL, R_BAD_CODE or R_OUT_OF_MEMORY. On failure out is unchanged.
 * Copies the input before allocating: it may point into a's moving heap.
 * May GC; the caller reloads heap/register pointers afterwards. */
uint32_t wide_new(Vm *vm, Actor *a, uint32_t kind, const uint8_t id[WIDE_ID_BYTES], term *out);
/* Handles equality if either operand is a valid wide value. All 52 bytes
 * and the object kind participate. A compact PID/Ref is never its alias. */
bool wide_equal(const Vm *vm, const Actor *a, term x, term y, bool *equal);
struct Out;
void wide_print(struct Out *out, uint32_t kind, const uint8_t id[WIDE_ID_BYTES]);
#endif
#endif
