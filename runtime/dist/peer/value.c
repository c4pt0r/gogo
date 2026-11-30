#include "value.h"
#include "vm.h"
#include "../../vm/heap.h"
#include "../../vm/msg.h"
#include "../../vm/bytes.h"
#include "../../vm/wide.h"
#include <string.h>

/* Primitive tags retain v1's familiar values, in an independent v2 codec.
 * PID/Ref bodies are fixed 52-byte identities. Own structs require a shape
 * hash (tag 0x12); the legacy unshaped 0x11 representation is not accepted. */
enum {
    V_NIL, V_FALSE, V_TRUE, V_INT, V_INT64, V_STRING, V_BYTES, V_BYTESLICE,
    V_SLICE, V_NILSLICE, V_STRUCT, V_PID, V_ZEROPID, V_REF, V_ZEROREF,
    V_EMPTYSTR, V_EMPTYBYTES, V_OWN_LEGACY, V_OWN, V_F32, V_F64
};
static const uint8_t nfields[(TYPE_RESERVED_COUNT+1u)/2u] = TYPE_NFIELDS;
static uint32_t reserved_fields(uint32_t type) { return (nfields[type/2] >> ((type&1u)*4)) & 15u; }
static uint32_t read32(const uint8_t *p) {
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}
static void write32(uint8_t *p, uint32_t value) {
    for (unsigned i = 0; i < 4; i++) { p[i] = (uint8_t)value; value >>= 8; }
}
static const uint8_t *type_name(const Image *img, uint32_t row, uint32_t *length, uint32_t *shape) {
    if (row >= img->n_types) return NULL;
    uint32_t off = img->types[2*row+1];
    if (off >= img->consts_words || img->consts_words-off < 3) return NULL;
    const uint32_t *o = img->consts+off;
    uint32_t words = hdr_words(o[0]);
    if (hdr_kind(o[0]) != K_STRING || words < 3 || words > img->consts_words-off ||
        o[1] > (words-3)*4 || words != 3+(o[1]+3)/4) return NULL;
    *length = o[1]; *shape = o[words-1]; return (const uint8_t *)(o+2);
}
static PeerResult configured(const PeerCodec *c) {
    if (!c || !c->vm || !c->max_value_bytes || c->max_value_bytes > PEER_FRAME_MAX)
        return PEER_INVALID;
    if (!(c->capabilities & PEER_CAP_IDENTITY)) return PEER_CAPABILITY;
#if GOGO_WIDE_IDENTITY
    if (wide_state(c->vm)) {
        if (c->registry || !c->policy || !c->policy->begin || !c->policy->identity || !c->policy->finish)
            return PEER_INVALID;
        if ((c->ref_bits != 48 && c->ref_bits != 64) ||
            !(c->capabilities & (c->ref_bits == 48 ? PEER_CAP_REF48 : PEER_CAP_REF64))) return PEER_CAPABILITY;
        return PEER_OK; /* Ref exhaustion does not disable forwarding existing values. */
    }
#endif
    if (!c->registry || c->policy) return PEER_INVALID;
    if (c->capabilities & PEER_CAP_WIDE) return PEER_PROFILE; /* compact VM on a wide session */
    if (c->ref_bits != 48 || !(c->capabilities & PEER_CAP_IDENTITY) || !(c->capabilities & PEER_CAP_REF48))
        return PEER_CAPABILITY;
    if (!peer_vm_matches(c->vm, c->registry)) return PEER_INVALID;
    /* Corrupt state cannot be reinterpreted as a remote origin handle.
     * next==2^48 is safe: the allocator refuses any more local Refs. */
    if (!c->vm->next_ref || c->vm->next_ref > PEER_REF48_MAX+1) return PEER_EXHAUSTED;
    return PEER_OK;
}
typedef struct Operation {
    PeerCodec *codec;
    bool incoming;
#if GOGO_WIDE_IDENTITY
    VmWide *wide;
#endif
    union {
        PeerTransaction compact;
#if GOGO_WIDE_IDENTITY
        struct {
            uint32_t count;
            struct { uint32_t kind; uint8_t id[PEER_IDENTITY_BYTES]; } checked[PEER_TXN_MAX];
        } wide;
#endif
    } state;
} Operation;
static PeerResult operation_begin(Operation *op, PeerCodec *c, bool incoming) {
    memset(op, 0, sizeof *op); op->codec = c; op->incoming = incoming;
#if GOGO_WIDE_IDENTITY
    op->wide = wide_state(c->vm);
    if (op->wide) {
        if (op->wide->codec_busy) return PEER_BUSY;
        op->wide->codec_busy = true;
        PeerResult r = c->policy->begin(c->policy->ctx, incoming);
        if (r != PEER_OK) op->wide->codec_busy = false;
        return r;
    }
#endif
    return peer_transaction_begin(c->registry, &op->state.compact);
}
static void operation_finish(Operation *op, bool commit) {
#if GOGO_WIDE_IDENTITY
    if (op->wide) {
        op->codec->policy->finish(op->codec->policy->ctx, commit);
        op->wide->codec_busy = false; return;
    }
#endif
    if (commit) (void)peer_transaction_commit(&op->state.compact);
    else peer_transaction_abort(&op->state.compact);
}
#if GOGO_WIDE_IDENTITY
static PeerResult identity_check(Operation *op, uint32_t kind, const uint8_t id[PEER_IDENTITY_BYTES]) {
    if (!wide_valid(kind, id) || (kind != K_PID && kind != K_WIDE_REF)) return PEER_BAD_VALUE;
    bool local = memcmp(id, op->wide->domain, WIDE_DOMAIN_BYTES) == 0;
    if (kind == K_WIDE_REF) {
        if (op->codec->ref_bits == 48 && (id[50] || id[51])) return PEER_CAPABILITY;
        if (op->incoming && local) return PEER_FORGED;
    } else if (local && !wide_actor_lookup(op->codec->vm, id)) return PEER_STALE;
    for (uint32_t i = 0; i < op->state.wide.count; i++)
        if (op->state.wide.checked[i].kind == kind &&
            !memcmp(op->state.wide.checked[i].id, id, PEER_IDENTITY_BYTES)) return PEER_OK;
    if (op->state.wide.count == PEER_TXN_MAX) return PEER_SIZE;
    const PeerValuePolicy *p = op->codec->policy;
    PeerResult r = p->identity(p->ctx, op->incoming, kind, id);
    if (r != PEER_OK) return r;
    uint32_t i = op->state.wide.count++;
    op->state.wide.checked[i].kind = kind; memcpy(op->state.wide.checked[i].id, id, PEER_IDENTITY_BYTES);
    return PEER_OK;
}
#endif
typedef struct Encoder {
    PeerCodec *codec;
    Operation *operation;
    const Actor *actor;
    uint8_t *data;
    uint32_t used, capacity;
    PeerResult error;
} Encoder;
static void emit(Encoder *e, const uint8_t *data, uint32_t n) {
    if (e->error) return;
    if (n > e->capacity-e->used) { e->error = PEER_SIZE; return; }
    if (e->data && n) memcpy(e->data+e->used, data, n);
    e->used += n;
}
static void byte(Encoder *e, uint8_t b) { emit(e, &b, 1); }
static void varint(Encoder *e, uint64_t n) {
    do { byte(e, (uint8_t)(n & 127u) | (n >= 128 ? 128 : 0)); n >>= 7; } while (n && !e->error);
}
static void word(Encoder *e, uint32_t n) { uint8_t bytes[4]; write32(bytes, n); emit(e, bytes, 4); }
static void blob(Encoder *e, uint8_t tag, const uint8_t *data, uint32_t n) {
    byte(e, tag); varint(e, n); emit(e, data, n);
}
static void encode(Encoder *e, term t, unsigned depth) {
    if (e->error) return;
    if (depth > PEER_VALUE_DEPTH) { e->error = PEER_BAD_VALUE; return; }
    if (term_is_int(t)) {
        uint32_t u = (uint32_t)term_to_int(t); byte(e, V_INT); varint(e, (u << 1) ^ (0u-(u >> 31))); return;
    }
    switch (t) {
    case T_NIL: byte(e, V_NIL); return;
    case T_FALSE: byte(e, V_FALSE); return;
    case T_TRUE: byte(e, V_TRUE); return;
    case T_NILSLICE: byte(e, V_NILSLICE); return;
    case T_ZEROPID: byte(e, V_ZEROPID); return;
    case T_ZEROREF: byte(e, V_ZEROREF); return;
    case T_EMPTYSTR: byte(e, V_EMPTYSTR); return;
    case T_EMPTYBYTES: byte(e, V_EMPTYBYTES); return;
    default: break;
    }
    if (term_is_pid(t)) {
#if GOGO_WIDE_IDENTITY
        if (e->operation->wide) { e->error = PEER_BAD_VALUE; return; }
#endif
        PeerActor id; uint8_t bytes[PEER_IDENTITY_BYTES];
        e->error = peer_transaction_export(&e->operation->state.compact, t, &id);
        if (e->error) return;
        e->error = peer_actor_write(&id, bytes, sizeof bytes);
        byte(e, V_PID); emit(e, bytes, sizeof bytes); return;
    }
    if (term_is_handle(t)) {
        const uint8_t *data; uint32_t n;
        if (!bytes_view(e->codec->vm, e->actor, t, &data, &n)) e->error = PEER_BAD_VALUE;
        else blob(e, V_BYTES, data, n);
        return;
    }
    const uint32_t *o = obj_of(e->codec->vm, e->actor, t);
    if (!o) { e->error = term_is_const(t) ? PEER_BAD_CODE : PEER_BAD_VALUE; return; }
    uint32_t words = hdr_words(o[0]);
    switch (hdr_kind(o[0])) {
#if GOGO_WIDE_IDENTITY
    case K_PID: case K_WIDE_REF: {
        if (!e->operation->wide) break;
        const uint8_t *id = wide_body(o);
        if (!id) break;
        e->error = identity_check(e->operation, hdr_kind(o[0]), id);
        byte(e, hdr_kind(o[0]) == K_PID ? V_PID : V_REF); emit(e, id, WIDE_ID_BYTES); return;
    }
#endif
    case K_INT:
        if (words != 2) break;
        byte(e, V_INT); varint(e, (o[1] << 1) ^ (0u-(o[1] >> 31))); return;
    case K_INT64: {
        if (words != 3) break;
        uint64_t u = (uint64_t)o[1] | (uint64_t)o[2] << 32;
        byte(e, V_INT64); varint(e, (u << 1) ^ (UINT64_C(0)-(u >> 63))); return;
    }
    case K_FLOAT:
        if (!(e->codec->capabilities & PEER_CAP_FLOAT)) { e->error = PEER_CAPABILITY; return; }
        if (words != 2 && words != 3) break;
        byte(e, words == 2 ? V_F32 : V_F64);
        for (uint32_t i = 1; i < words; i++) word(e, o[i]);
        return;
    case K_STRING: case K_BYTES:
        if (o[1] > (words-2)*4) break;
        blob(e, hdr_kind(o[0]) == K_STRING ? V_STRING : V_BYTES, (const uint8_t *)(o+2), o[1]); return;
    case K_REF: {
#if GOGO_WIDE_IDENTITY
        if (e->operation->wide) break;
#endif
        if (words != 3) break;
        PeerRef ref; uint8_t data[PEER_IDENTITY_BYTES];
        e->error = peer_ref_export(e->codec->registry, (uint64_t)o[1] | (uint64_t)o[2] << 32, &ref);
        if (e->error) return;
        e->error = peer_ref_write(&ref, data, sizeof data);
        byte(e, V_REF); emit(e, data, sizeof data); return;
    }
    case K_STRUCT: {
        uint32_t type = o[1], fields = words-2;
        if (type & (STRUCT_FLAGS & ~STRUCT_BOX)) break; /* mutable/map/unknown flags */
        if ((type & 0xffffu) >= TYPE_OWN_BASE) {
            if (term_is_const(t)) type |= t & MOD_TAG_MASK;
            const ModEntry *m = module_of_tag(e->codec->vm, type);
            uint32_t row = m ? image_type_row(&m->img, type & 0xffffu) : 0, n = 0, shape = 0;
            const uint8_t *name = m ? type_name(&m->img, row, &n, &shape) : NULL;
            if (!name || image_type_nfields(&m->img, row) != fields ||
                (m->img.types[row*2] & STRUCT_FLAGS) != (type & STRUCT_FLAGS)) { e->error = PEER_BAD_CODE; return; }
            byte(e, V_OWN); word(e, shape); varint(e, fields); varint(e, n); emit(e, name, n);
        } else {
            if (type >= TYPE_RESERVED_COUNT || fields != reserved_fields(type)) break;
            byte(e, V_STRUCT); varint(e, type); varint(e, fields);
        }
        for (uint32_t i = 2; i < words && !e->error; i++) encode(e, field_term(t, o[i]), depth+1);
        return;
    }
    case K_SLICE: {
        if (words != 5) break;
        uint32_t off = o[1], len = o[2]; term at = field_term(t, o[4]);
        const uint32_t *array = at == T_NIL ? NULL : obj_of(e->codec->vm, e->actor, at);
        if (!array) { if (at != T_NIL || off || len || o[3]) break; byte(e, V_SLICE); varint(e, 0); return; }
        if (off > array[1] || len > array[1]-off || o[3] < len || o[3] > array[1]-off) break;
        if (hdr_kind(array[0]) == K_BYTEARR) {
            if (array[1] > (hdr_words(array[0])-2)*4) break;
            blob(e, V_BYTESLICE, (const uint8_t *)(array+2)+off, len); return;
        }
        if (hdr_kind(array[0]) != K_ARRAY || array[1] != hdr_words(array[0])-2) break;
        byte(e, V_SLICE); varint(e, len);
        for (uint32_t i = 0; i < len && !e->error; i++) encode(e, field_term(at, array[2+off+i]), depth+1);
        return;
    }
    default: break; /* closures, buffers, raw arrays and mutable objects stay local */
    }
    e->error = PEER_BAD_VALUE;
}
PeerResult peer_value_encode(PeerCodec *c, const Actor *a, term value, uint8_t *out, uint32_t capacity, uint32_t *written) {
    PeerResult result = configured(c);
    if (result != PEER_OK) return result;
    if (!a || !out || !written) return PEER_INVALID;
    if (actor_lookup_live(c->vm, a->id) != a) return PEER_STALE;
    Operation operation;
    result = operation_begin(&operation, c, false);
    if (result != PEER_OK) return result;
    Encoder e = { .codec = c, .operation = &operation, .actor = a, .capacity = c->max_value_bytes };
    encode(&e, value, 0);
    if (e.error || e.used > capacity) { result = e.error ? e.error : PEER_SIZE; goto fail; }
    uint32_t n = e.used; e.data = out; e.used = 0; e.capacity = n;
    encode(&e, value, 0);
    if (e.error || e.used != n) { result = e.error ? e.error : PEER_BAD_VALUE; goto fail; }
    operation_finish(&operation, true); *written = n; return PEER_OK;
fail:
    operation_finish(&operation, false); return result;
}

typedef struct Decoder {
    PeerCodec *codec;
    Operation *operation;
    const Image *image;
    uint32_t module_tag;
    const uint8_t *data;
    uint32_t size, at, words, limit;
    uint32_t *out;
    PeerResult error;
} Decoder;
static const uint8_t *take(Decoder *d, uint32_t n) {
    if (d->error) return NULL;
    if (n > d->size-d->at) { d->error = PEER_BAD_VALUE; return NULL; }
    const uint8_t *p = d->data+d->at; d->at += n; return p;
}
static uint64_t integer(Decoder *d, unsigned bits) {
    uint64_t result = 0;
    for (unsigned shift = 0; shift < bits; shift += 7) {
        const uint8_t *p = take(d, 1); if (!p) return 0;
        unsigned group = *p & 127;
        if (bits-shift < 7 && (group >> (bits-shift))) break;
        result |= (uint64_t)group << shift;
        if (!(*p & 128)) { if (shift && !group) break; return result; }
    }
    d->error = PEER_BAD_VALUE; return 0;
}
static uint32_t allocate(Decoder *d, uint32_t n, uint32_t kind) {
    if (d->error) return 0;
    if (n > d->limit-d->words) { d->error = PEER_SIZE; return 0; }
    uint32_t off = d->words; d->words += n;
    if (d->out) d->out[off] = hdr_make(n, kind);
    return off;
}
static void store_word(Decoder *d, uint32_t offset, uint32_t value) {
    if (d->out && !d->error) d->out[offset] = value;
}
#if GOGO_WIDE_IDENTITY
static term decode_identity(Decoder *d, uint32_t kind, const uint8_t id[PEER_IDENTITY_BYTES]) {
    d->error = identity_check(d->operation, kind, id);
    uint32_t off = allocate(d, WIDE_ID_WORDS, kind);
    if (d->out && !d->error) memcpy(d->out+off+1, id, WIDE_ID_BYTES);
    return term_from_ref(off);
}
#endif
static term decode(Decoder *d, unsigned depth);
static term object_blob(Decoder *d, uint32_t kind, uint32_t n) {
    const uint8_t *bytes = take(d, n); if (!bytes) return T_NIL;
    uint32_t words = 2+(n+3)/4, off = allocate(d, words, kind);
    store_word(d, off+1, n);
    if (d->out && !d->error) { d->out[off+words-1] = 0; if (n) memcpy(d->out+off+2, bytes, n); }
    return term_from_ref(off);
}
static term decode_slice(Decoder *d, bool bytes, unsigned depth) {
    uint32_t n = (uint32_t)integer(d, 32);
    if (d->error || n > d->size-d->at) { d->error = PEER_BAD_VALUE; return T_NIL; }
    uint32_t off = allocate(d, 5, K_SLICE); term array = T_NIL;
    if (n && !d->error) {
        if (bytes) array = object_blob(d, K_BYTEARR, n);
        else {
            uint32_t at = allocate(d, 2+n, K_ARRAY); array = term_from_ref(at); store_word(d, at+1, n);
            for (uint32_t i = 0; i < n && !d->error; i++) { term v = decode(d, depth+1); store_word(d, at+2+i, v); }
        }
    }
    store_word(d, off+1, 0); store_word(d, off+2, n); store_word(d, off+3, n); store_word(d, off+4, array);
    return term_from_ref(off);
}
static term decode(Decoder *d, unsigned depth) {
    if (depth > PEER_VALUE_DEPTH) d->error = PEER_BAD_VALUE;
    const uint8_t *tag = take(d, 1); if (!tag) return T_NIL;
    switch (*tag) {
    case V_NIL: return T_NIL;
    case V_FALSE: return T_FALSE;
    case V_TRUE: return T_TRUE;
    case V_NILSLICE: return T_NILSLICE;
    case V_ZEROPID: return T_ZEROPID;
    case V_ZEROREF: return T_ZEROREF;
    case V_EMPTYSTR: return T_EMPTYSTR;
    case V_EMPTYBYTES: return T_EMPTYBYTES;
    case V_INT: {
        uint32_t z = (uint32_t)integer(d, 32), u = (z >> 1) ^ (0u-(z & 1));
        if (term_int_fits((int32_t)u)) return term_from_int((int32_t)u);
        uint32_t off = allocate(d, 2, K_INT); store_word(d, off+1, u); return term_from_ref(off);
    }
    case V_INT64: {
        uint64_t z = integer(d, 64), u = (z >> 1) ^ (UINT64_C(0)-(z & 1));
        uint32_t off = allocate(d, 3, K_INT64);
        store_word(d, off+1, (uint32_t)u); store_word(d, off+2, (uint32_t)(u >> 32)); return term_from_ref(off);
    }
    case V_F32: case V_F64: {
        if (!(d->codec->capabilities & PEER_CAP_FLOAT)) { d->error = PEER_CAPABILITY; return T_NIL; }
        uint32_t n = *tag == V_F32 ? 1 : 2; const uint8_t *bytes = take(d, n*4); if (!bytes) return T_NIL;
        uint32_t off = allocate(d, n+1, K_FLOAT);
        for (uint32_t i = 0; i < n; i++) store_word(d, off+i+1, read32(bytes+i*4));
        return term_from_ref(off);
    }
    case V_STRING: case V_BYTES: {
        uint32_t n = (uint32_t)integer(d, 32);
        if (!n) return *tag == V_STRING ? T_EMPTYSTR : T_EMPTYBYTES;
        return object_blob(d, *tag == V_STRING ? K_STRING : K_BYTES, n);
    }
    case V_BYTESLICE: return decode_slice(d, true, depth);
    case V_SLICE: return decode_slice(d, false, depth);
    case V_STRUCT: case V_OWN: {
        uint32_t type = 0, n = 0;
        if (*tag == V_STRUCT) {
            type = (uint32_t)integer(d, 32); n = (uint32_t)integer(d, 32);
            if (d->error || type >= TYPE_RESERVED_COUNT || n != reserved_fields(type)) { d->error = PEER_BAD_VALUE; return T_NIL; }
        } else {
            const uint8_t *hash = take(d, 4); if (!hash) return T_NIL;
            uint32_t shape = read32(hash); n = (uint32_t)integer(d, 32);
            uint32_t length = (uint32_t)integer(d, 32); const uint8_t *name = take(d, length); if (!name) return T_NIL;
            for (uint32_t row = d->image->n_reserved; row < d->image->n_types; row++) {
                uint32_t size, other; const uint8_t *text = type_name(d->image, row, &size, &other);
                uint32_t flags = d->image->types[2*row] & STRUCT_FLAGS;
                if (text && size == length && other == shape && !(flags & ~STRUCT_BOX) &&
                    image_type_nfields(d->image, row) == n && !memcmp(text, name, size)) {
                    type = (TYPE_OWN_BASE + row-d->image->n_reserved) | d->module_tag | flags; break;
                }
            }
            if (!type) { d->error = PEER_BAD_VALUE; return T_NIL; }
        }
        if (n > d->size-d->at) { d->error = PEER_BAD_VALUE; return T_NIL; }
        uint32_t off = allocate(d, n+2, K_STRUCT); store_word(d, off+1, type);
        for (uint32_t i = 0; i < n && !d->error; i++) { term v = decode(d, depth+1); store_word(d, off+2+i, v); }
        return term_from_ref(off);
    }
    case V_PID: {
        const uint8_t *bytes = take(d, PEER_IDENTITY_BYTES); if (!bytes) return T_NIL;
#if GOGO_WIDE_IDENTITY
        if (d->operation->wide) return decode_identity(d, K_PID, bytes);
#endif
        PeerActor id; uint32_t local = T_NIL; d->error = peer_actor_read(bytes, PEER_IDENTITY_BYTES, &id);
        if (!d->error) d->error = peer_transaction_import(&d->operation->state.compact, &id, &local);
        return local;
    }
    case V_REF: {
        const uint8_t *bytes = take(d, PEER_IDENTITY_BYTES); if (!bytes) return T_NIL;
#if GOGO_WIDE_IDENTITY
        if (d->operation->wide) return decode_identity(d, K_WIDE_REF, bytes);
#endif
        PeerRef id; uint64_t compact = 0; d->error = peer_ref_read(bytes, PEER_IDENTITY_BYTES, &id);
        if (!d->error) d->error = peer_transaction_ref(&d->operation->state.compact, &id, &compact);
        uint32_t off = allocate(d, 3, K_REF);
        store_word(d, off+1, (uint32_t)compact); store_word(d, off+2, (uint32_t)(compact >> 32));
        return term_from_ref(off);
    }
    default: d->error = PEER_BAD_VALUE; return T_NIL;
    }
}
static PeerResult receive(PeerCodec *c, Actor *to, const uint8_t *data, uint32_t size,
                          uint64_t serial, const uint8_t *caller) {
    PeerResult result = configured(c);
    if (result != PEER_OK) return result;
    if (!to || !data) return PEER_INVALID;
    if (!size || size > c->max_value_bytes) return PEER_SIZE;
    if (c->ref_bits == 48 && serial > PEER_REF48_MAX) return PEER_CAPABILITY;
    if (actor_lookup_live(c->vm, to->id) != to) return PEER_STALE;
    const ModEntry *module = c->vm->mods[to->mod];
    if (!module) return PEER_BAD_CODE;
    Operation operation;
    result = operation_begin(&operation, c, true);
    if (result != PEER_OK) return result;
    uint32_t skip = serial ? MSG_REPLY_HDR : 0;
#if GOGO_WIDE_IDENTITY
    uint8_t ref[PEER_IDENTITY_BYTES];
    if (caller) {
        if (!operation.wide || !serial) { result = PEER_INVALID; goto fail; }
        memcpy(ref, caller, sizeof ref);
        write32(ref+44, (uint32_t)serial); write32(ref+48, (uint32_t)(serial >> 32));
        result = identity_check(&operation, K_PID, caller);
        if (result == PEER_OK) result = identity_check(&operation, K_WIDE_REF, ref);
        if (result != PEER_OK) goto fail;
        skip = 5 + 2*WIDE_ID_WORDS;
    }
#else
    (void)caller;
#endif
    Decoder d = { .codec = c, .operation = &operation, .image = &module->img,
        .module_tag = module_tag(c->vm, to->mod), .data = data, .size = size,
        .words = skip, .limit = 2*size + 64 + skip };
    (void)decode(&d, 0);
    if (d.error || d.at != size) { result = d.error ? d.error : PEER_BAD_VALUE; goto fail; }
    Msg *message = msg_new(c->vm, d.words);
    if (!message) { result = PEER_NOMEM; goto fail; }
    d.limit = d.words; d.words = skip; d.at = 0; d.out = message->data;
    message->root = decode(&d, 0);
    if (d.error || d.words != d.limit || d.at != size) {
        result = d.error ? d.error : PEER_BAD_VALUE; msg_free(c->vm, message); goto fail;
    }
#if GOGO_WIDE_IDENTITY
    if (caller) {
        uint32_t *out = message->data;
        out[0] = hdr_make(5, K_STRUCT); out[1] = TYPE_REQUEST;
        out[2] = term_from_ref(5); out[3] = term_from_ref(5+WIDE_ID_WORDS); out[4] = message->root;
        out[5] = hdr_make(WIDE_ID_WORDS, K_PID); memcpy(out+6, caller, PEER_IDENTITY_BYTES);
        out[5+WIDE_ID_WORDS] = hdr_make(WIDE_ID_WORDS, K_WIDE_REF);
        memcpy(out+6+WIDE_ID_WORDS, ref, PEER_IDENTITY_BYTES);
        message->root = term_from_ref(0);
    } else
#endif
    if (serial) {
        message->flags = MSG_REPLY; message->data[0] = (uint32_t)serial; message->data[1] = (uint32_t)(serial >> 32);
    }
    if (!msg_try_enqueue(c->vm, to, message)) { msg_free(c->vm, message); result = PEER_QUOTA; goto fail; }
    operation_finish(&operation, true); return PEER_OK;
fail:
    operation_finish(&operation, false); return result;
}
PeerResult peer_value_receive(PeerCodec *c, Actor *to, const uint8_t *data, uint32_t size, uint64_t serial) {
    return receive(c, to, data, size, serial, NULL);
}
#if GOGO_WIDE_IDENTITY
PeerResult peer_value_request(PeerCodec *c, Actor *to, const uint8_t caller[PEER_IDENTITY_BYTES],
                               uint64_t serial, const uint8_t *data, uint32_t size) {
    if (!caller || !serial) return PEER_INVALID;
    return receive(c, to, data, size, serial, caller);
}
#endif
