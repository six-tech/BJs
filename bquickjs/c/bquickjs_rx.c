/*
 * Native C23 Solid 1.9 Reactive Engine for QuickJS-NG (`BJs/bquickjs`).
 *
 * Native C23 Solid 1.9 reactive graph + callable JS classes:
 * - 4 zero-wrapper callable `JSClassDef`s (`Signal`, `SignalSetter`, `Memo`, `Resource`)
 *   inheriting `Function.prototype` (`JS_GetFunctionProto(ctx)`).
 * - Packed `(gen << 32) | id` directly in `JS_SetOpaque` (0 heap alloc per signal/memo).
 * - Exact `gc_mark` (`held_by_handle(id)` invariant prevents live-memo cycle collection).
 * - Synchronous `finalizer` -> `drop_handle(id)` with `JS_FreeValueRT` (0 signal leaks).
 * - ~5 ns signal/memo reads with ZERO coroutine swaps, ZERO JS closures, ZERO JS Maps.
 * - Full Solid 1.9 diamond-free `run_updates`/`complete_updates`/`run_top`/`look_upstream`,
 *   render-effect-before-user-effect phase ordering, owner-scoped disposal/cleanups/nodes,
 *   owner-walk contexts, ErrorBoundary & Loading boundaries, and 4-queued listener trampoline.
 */

#include "bquickjs_rx.h"
#include "bquickjs_ops.h"

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define BQS_RX_NONE            0u
#define BQS_RX_PROBE_SENTINEL  0xFFFFFFFFu
#define BQS_RX_MAX_FLUSH_GUARD 100000u
#define BQS_RX_TRAMPOLINE_MIN  4u

enum {
    BQS_RX_KIND_SIGNAL        = 0,
    BQS_RX_KIND_MEMO          = 1,
    BQS_RX_KIND_RENDER_EFFECT = 2,
    BQS_RX_KIND_USER_EFFECT   = 3,
    BQS_RX_KIND_OWNER         = 4
};

enum {
    BQS_RX_LIFE_FREE      = 0,
    BQS_RX_LIFE_LIVE      = 1,
    BQS_RX_LIFE_DISPOSING = 2,
    BQS_RX_LIFE_DISPOSED  = 3
};

enum {
    BQS_RX_STATE_CLEAN   = 0,
    BQS_RX_STATE_STALE   = 1,
    BQS_RX_STATE_PENDING = 2
};

enum {
    BQS_RX_EQ_DEFAULT = 0,
    BQS_RX_EQ_NEVER   = 1,
    BQS_RX_EQ_CUSTOM  = 2
};

/* ---------- Packed Opaque Handle Helpers (0 alloc per Signal/Memo) ---------- */

#if UINTPTR_MAX > 0xFFFFFFFFu
#define BQS_RX_GEN_MASK 0xFFFFFFFFu
static inline void *bqs_rx_pack(uint32_t id, uint32_t gen) {
    return (void *)(uintptr_t)(((uint64_t)gen << 32) | (uint64_t)id);
}
static inline void bqs_rx_unpack(void *p, uint32_t *out_id, uint32_t *out_gen) {
    uint64_t v = (uint64_t)(uintptr_t)p;
    *out_id = (uint32_t)(v & 0xFFFFFFFFu);
    *out_gen = (uint32_t)(v >> 32);
}
#else
#define BQS_RX_GEN_MASK 0x7FFu
static inline void *bqs_rx_pack(uint32_t id, uint32_t gen) {
    uint32_t v = (1u << 31) | ((gen & 0x7FFu) << 20) | (id & 0xFFFFFu);
    return (void *)(uintptr_t)v;
}
static inline void bqs_rx_unpack(void *p, uint32_t *out_id, uint32_t *out_gen) {
    uint32_t v = (uint32_t)(uintptr_t)p;
    *out_id = v & 0xFFFFFu;
    *out_gen = (v >> 20) & 0x7FFu;
}
#endif

/* ---------- Dynamic Small Vectors ---------- */

typedef struct BqsU32Vec {
    uint32_t *data;
    uint32_t len;
    uint32_t cap;
} BqsU32Vec;

typedef struct BqsValVec {
    JSValue *data;
    uint32_t len;
    uint32_t cap;
} BqsValVec;

typedef struct BqsCtxEntry {
    uint32_t key;
    JSValue val;
} BqsCtxEntry;

typedef struct BqsCtxVec {
    BqsCtxEntry *data;
    uint32_t len;
    uint32_t cap;
} BqsCtxVec;

static inline bool bqs_u32_push(BqsU32Vec *v, uint32_t x) {
    if (v->len == v->cap) {
        uint32_t nc = v->cap ? v->cap * 2u : 4u;
        uint32_t *np = (uint32_t *)realloc(v->data, (size_t)nc * sizeof(uint32_t));
        if (!np) return false;
        v->data = np;
        v->cap = nc;
    }
    v->data[v->len++] = x;
    return true;
}

static inline void bqs_u32_free(BqsU32Vec *v) {
    free(v->data);
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
}

static inline bool bqs_val_push(BqsValVec *v, JSValue x) {
    if (v->len == v->cap) {
        uint32_t nc = v->cap ? v->cap * 2u : 4u;
        JSValue *np = (JSValue *)realloc(v->data, (size_t)nc * sizeof(JSValue));
        if (!np) return false;
        v->data = np;
        v->cap = nc;
    }
    v->data[v->len++] = x;
    return true;
}

static inline void bqs_val_free(BqsValVec *v, JSRuntime *rt) {
    if (rt) {
        for (uint32_t i = 0; i < v->len; i++) {
            JS_FreeValueRT(rt, v->data[i]);
        }
    }
    free(v->data);
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
}

static inline void bqs_ctx_free(BqsCtxVec *v, JSRuntime *rt) {
    if (rt) {
        for (uint32_t i = 0; i < v->len; i++) {
            JS_FreeValueRT(rt, v->data[i].val);
        }
    }
    free(v->data);
    v->data = NULL;
    v->len = 0;
    v->cap = 0;
}

typedef struct BqsRxCtxFrame {
    struct BqsRxCtxFrame *parent;
    uint32_t key;
    uint32_t refcount;
    JSValue val;
} BqsRxCtxFrame;

static inline BqsRxCtxFrame *bqs_rx_ctx_retain(BqsRxCtxFrame *f) {
    if (f) f->refcount++;
    return f;
}

static void bqs_rx_ctx_release(BqsRxCtxFrame *f, JSRuntime *rt) {
    while (f) {
        if (f->refcount > 1u) {
            f->refcount--;
            return;
        }
        BqsRxCtxFrame *parent = f->parent;
        if (rt) JS_FreeValueRT(rt, f->val);
        free(f);
        f = parent;
    }
}

static BqsRxCtxFrame *bqs_rx_ctx_push(BqsRxCtxFrame *parent, JSContext *ctx, uint32_t key, JSValueConst val) {
    BqsRxCtxFrame *f = (BqsRxCtxFrame *)malloc(sizeof(BqsRxCtxFrame));
    if (!f) return parent;
    f->parent = bqs_rx_ctx_retain(parent);
    f->key = key;
    f->refcount = 1u;
    f->val = JS_DupValue(ctx, val);
    return f;
}

/* ---------- Reactive Graph Node & Resource Data ---------- */

enum {
    BQS_RX_BIND_NONE  = 0,
    BQS_RX_BIND_PROP  = 1,
    BQS_RX_BIND_CLASS = 2,
    BQS_RX_BIND_STYLE = 3
};

typedef struct BqsRxNode {
    uint32_t gen;
    uint8_t kind;
    uint8_t life;
    uint8_t state;
    uint8_t eq_mode;
    uint8_t bind_kind;
    bool has_handle;
    bool zero_arg;

    uint32_t owner;
    uint32_t run_seq;
    uint32_t bind_node_id;

    JSValue value;
    JSValue fn;
    JSValue custom_eq;
    JSValue boundary;
    JSValue bind_node;
    JSValue bind_name;
    JSValue bind_apply;

    /* Reactive dependency graph edges (two-way swap-remove). */
    BqsU32Vec sources;
    BqsU32Vec observers;

    /* Ownership tree, cleanups, owned DOM nodes, and lexical context chain. */
    BqsU32Vec owned;
    BqsValVec cleanups;
    BqsValVec owned_nodes;
    BqsRxCtxFrame *inherited_ctx;
    BqsRxCtxFrame *ctx_frame;
} BqsRxNode;

typedef struct BqsRxResource {
    uint32_t memo_id;
    uint32_t memo_gen;
    uint32_t run_seq;
    bool has_async;

    JSValue fn;
    JSValue state_sig;   /* Signal("ready" | "pending" | "refreshing" | "errored") */
    JSValue err_sig;     /* Signal(null | Error) */
    JSValue async_val;   /* Signal(undefined | T) */
    JSValue active_ac;   /* AbortController or JS_UNDEFINED */
    JSValue loading_bnd; /* active Loading boundary or JS_UNDEFINED */
} BqsRxResource;

typedef struct BqsProbeFrame {
    uint32_t id;
    uint32_t gen;
} BqsProbeFrame;

typedef struct BqsRxGraph {
    JSRuntime *rt;
    JSContext *ctx;

    JSClassID cls_signal;
    JSClassID cls_setter;
    JSClassID cls_memo;
    JSClassID cls_resource;

    BqsRxNode *nodes;
    uint32_t nodes_len; /* slot 0 is sentinel BQS_RX_NONE */
    uint32_t nodes_cap;
    BqsU32Vec free_list;
    uint32_t live_count;

    uint32_t current_observer;
    uint32_t current_owner;
    uint32_t current_root;

    uint32_t batch_depth;
    uint32_t handler_depth;
    uint32_t running_depth;
    uint32_t probe_reads;
    bool last_probe_static;
    bool in_updates;
    BqsProbeFrame probe_stack[32];
    uint32_t probe_sp;

    BqsU32Vec updates; /* dirty memos + render effects */
    BqsU32Vec effects; /* dirty user effects */

    BqsValVec boundary_stack;
    BqsValVec loading_stack;
    BqsCtxVec ctx_stack; /* synchronous Provider stack */
    uint32_t next_ctx_key;

    bool has_error;
    JSValue pending_error;

    /* Hooks registered by core_rt.js */
    JSValue on_flush;
    JSValue on_release_node;

    /* Cached listener trampoline `(function(end){end()})` */
    JSValue trampoline_fn;
    JSValue end_batch_fn;

    /* Cached JS atoms */
    JSAtom atom_equals;
    JSAtom atom_length;
    JSAtom atom_then;
    JSAtom atom_abort;
    JSAtom atom_inc;
    JSAtom atom_dec;
    JSAtom atom_owner_root;
    JSAtom atom_abort_controller;
    JSAtom atom_signal;
    JSAtom atom_released;
    JSAtom atom_node_id;
    JSAtom atom_last_class_fast;
    JSAtom atom_last_props;
    JSAtom atom_last_prop_json;
    JSAtom atom_last_style_hash;
    JSAtom atom_last_style_obj;
    JSAtom atom_last_plain_style;
    JSAtom atom_last_style_json_val;
    JSAtom atom_last_ty;
    JSAtom atom_has_style_anim;
    JSAtom atom_has_drag_value;
    JSAtom atom_user_cursor;
    JSAtom atom_style_pointer_events;
    JSAtom atom_class;
} BqsRxGraph;

/* ---------- Forward Declarations ---------- */

static void bqs_rx_complete_updates(BqsRxGraph *rx, JSContext *ctx);
static void bqs_rx_run_top(BqsRxGraph *rx, JSContext *ctx, uint32_t id);
static void bqs_rx_update_computation(BqsRxGraph *rx, JSContext *ctx, uint32_t id);
static void bqs_rx_dispose_node(BqsRxGraph *rx, JSContext *ctx, uint32_t id, bool detach_from_owner, BqsU32Vec *out_slots);
static JSValue bqs_rx_make_signal_obj(BqsRxGraph *rx, JSContext *ctx, uint32_t id);
static bool bqs_rx_write_id(BqsRxGraph *rx, JSContext *ctx, uint32_t id, JSValue next_val);

static inline BqsRxGraph *bqs_rx_of_ctx(JSContext *ctx) {
    struct BqsAppVm *vm = (struct BqsAppVm *)JS_GetContextOpaque(ctx);
    return vm ? bqs_app_vm_rx(vm) : NULL;
}

static inline BqsRxGraph *bqs_rx_of_rt(JSRuntime *rt) {
    struct BqsAppVm *vm = bqs_app_vm_of_runtime(rt);
    return vm ? bqs_app_vm_rx(vm) : NULL;
}

static inline bool bqs_rx_is_live_gen(const BqsRxGraph *rx, uint32_t id, uint32_t gen) {
    if (!rx || id == BQS_RX_NONE || id >= rx->nodes_len) return false;
    const BqsRxNode *n = &rx->nodes[id];
    return n->life != BQS_RX_LIFE_FREE && ((n->gen & BQS_RX_GEN_MASK) == (gen & BQS_RX_GEN_MASK));
}

static inline bool bqs_rx_held_by_handle(const BqsRxNode *n) {
    return (n->life == BQS_RX_LIFE_LIVE && n->kind == BQS_RX_KIND_SIGNAL)
        || n->life == BQS_RX_LIFE_DISPOSED;
}

/* ---------- Node Slab Allocation & Recycling ---------- */

static uint32_t bqs_rx_alloc_node(BqsRxGraph *rx, uint8_t kind) {
    uint32_t id = BQS_RX_NONE;
    if (rx->free_list.len > 0) {
        id = rx->free_list.data[--rx->free_list.len];
        BqsRxNode *n = &rx->nodes[id];
        uint32_t next_gen = n->gen + 1u;
        if ((next_gen & BQS_RX_GEN_MASK) == 0u) next_gen = 1u;
        memset(n, 0, sizeof(*n));
        n->gen = next_gen;
    } else {
        if (rx->nodes_len == rx->nodes_cap) {
            uint32_t nc = rx->nodes_cap ? rx->nodes_cap * 2u : 64u;
            BqsRxNode *np = (BqsRxNode *)realloc(rx->nodes, (size_t)nc * sizeof(BqsRxNode));
            if (!np) return BQS_RX_NONE;
            rx->nodes = np;
            rx->nodes_cap = nc;
        }
        id = rx->nodes_len++;
        BqsRxNode *n = &rx->nodes[id];
        memset(n, 0, sizeof(*n));
        n->gen = 1u;
    }
    BqsRxNode *n = &rx->nodes[id];
    n->kind = kind;
    n->life = BQS_RX_LIFE_LIVE;
    n->state = BQS_RX_STATE_CLEAN;
    n->eq_mode = BQS_RX_EQ_DEFAULT;
    n->bind_kind = BQS_RX_BIND_NONE;
    n->bind_node_id = 0u;
    n->value = JS_UNDEFINED;
    n->fn = JS_UNDEFINED;
    n->custom_eq = JS_UNDEFINED;
    n->boundary = JS_UNDEFINED;
    n->bind_node = JS_UNDEFINED;
    n->bind_name = JS_UNDEFINED;
    n->bind_apply = JS_UNDEFINED;
    /* Inherit lexical context chain from current owner (even across createRoot!). */
    if (rx->current_owner != BQS_RX_NONE && rx->current_owner < rx->nodes_len &&
        rx->nodes[rx->current_owner].life == BQS_RX_LIFE_LIVE) {
        BqsRxCtxFrame *parent_ctx = rx->nodes[rx->current_owner].ctx_frame;
        n->inherited_ctx = bqs_rx_ctx_retain(parent_ctx);
        n->ctx_frame = bqs_rx_ctx_retain(parent_ctx);
    }
    rx->live_count++;
    return id;
}

static void bqs_rx_recycle_slot(BqsRxGraph *rx, uint32_t id) {
    BqsRxNode *n = &rx->nodes[id];
    bqs_u32_free(&n->sources);
    bqs_u32_free(&n->observers);
    bqs_u32_free(&n->owned);
    bqs_val_free(&n->cleanups, rx->rt);
    bqs_val_free(&n->owned_nodes, rx->rt);
    bqs_rx_ctx_release(n->ctx_frame, rx->rt);
    bqs_rx_ctx_release(n->inherited_ctx, rx->rt);
    n->ctx_frame = NULL;
    n->inherited_ctx = NULL;
    n->owner = BQS_RX_NONE;
    n->life = BQS_RX_LIFE_FREE;
    n->has_handle = false;
    if (rx->live_count > 0) rx->live_count--;
    bqs_u32_push(&rx->free_list, id);
}

/* ---------- Two-Way Edge Management ---------- */

static inline void bqs_u32_swap_remove(BqsU32Vec *v, uint32_t target) {
    /* Reverse scan: recently attached owned effects and active-page observers live at the tail (O(1) hit!). */
    for (uint32_t i = v->len; i > 0u; i--) {
        uint32_t idx = i - 1u;
        if (v->data[idx] == target) {
            v->data[idx] = v->data[v->len - 1u];
            v->len--;
            return;
        }
    }
}

static inline void bqs_rx_track(BqsRxGraph *rx, uint32_t src_id) {
    uint32_t obs_id = rx->current_observer;
    if (obs_id == BQS_RX_NONE || obs_id == src_id) return;
    if (obs_id == BQS_RX_PROBE_SENTINEL) {
        rx->probe_reads++;
        return;
    }
    BqsRxNode *obs = &rx->nodes[obs_id];
    if (obs->life != BQS_RX_LIFE_LIVE) return;
    /* Dedup: most reads hit the last source or a tiny source list. */
    for (uint32_t i = 0; i < obs->sources.len; i++) {
        if (obs->sources.data[i] == src_id) return;
    }
    bqs_u32_push(&obs->sources, src_id);
    bqs_u32_push(&rx->nodes[src_id].observers, obs_id);
}

static void bqs_rx_detach_sources(BqsRxGraph *rx, uint32_t obs_id) {
    BqsRxNode *obs = &rx->nodes[obs_id];
    for (uint32_t i = 0; i < obs->sources.len; i++) {
        uint32_t sid = obs->sources.data[i];
        if (sid != BQS_RX_NONE && sid < rx->nodes_len && rx->nodes[sid].life != BQS_RX_LIFE_FREE) {
            bqs_u32_swap_remove(&rx->nodes[sid].observers, obs_id);
        }
    }
    obs->sources.len = 0;
}

static void bqs_rx_detach_observers(BqsRxGraph *rx, uint32_t src_id) {
    BqsRxNode *src = &rx->nodes[src_id];
    for (uint32_t i = 0; i < src->observers.len; i++) {
        uint32_t oid = src->observers.data[i];
        if (oid != BQS_RX_NONE && oid < rx->nodes_len && rx->nodes[oid].life != BQS_RX_LIFE_FREE) {
            bqs_u32_swap_remove(&rx->nodes[oid].sources, src_id);
        }
    }
    src->observers.len = 0;
}

static void bqs_rx_attach_owner(BqsRxGraph *rx, uint32_t child_id) {
    uint32_t owner_id = rx->current_owner;
    if (owner_id == BQS_RX_NONE || owner_id >= rx->nodes_len) return;
    BqsRxNode *owner = &rx->nodes[owner_id];
    if (owner->life != BQS_RX_LIFE_LIVE) return;
    rx->nodes[child_id].owner = owner_id;
    bqs_u32_push(&owner->owned, child_id);
}

/* ---------- Error Delivery ---------- */

static void bqs_rx_handle_error(BqsRxGraph *rx, JSContext *ctx, JSValue err, uint32_t node_id) {
    JSValue bnd = JS_UNDEFINED;
    if (node_id != BQS_RX_NONE && node_id < rx->nodes_len && !JS_IsUndefined(rx->nodes[node_id].boundary)) {
        bnd = JS_DupValue(ctx, rx->nodes[node_id].boundary);
    } else if (rx->boundary_stack.len > 0) {
        bnd = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }
    if (JS_IsFunction(ctx, bnd)) {
        JSValue r = JS_Call(ctx, bnd, JS_UNDEFINED, 1, &err);
        JS_FreeValue(ctx, bnd);
        JS_FreeValue(ctx, err);
        if (JS_IsException(r)) {
            JSValue e2 = JS_GetException(ctx);
            if (!rx->has_error) {
                rx->has_error = true;
                rx->pending_error = e2;
            } else {
                JS_FreeValue(ctx, e2);
            }
        } else {
            JS_FreeValue(ctx, r);
        }
        return;
    }
    JS_FreeValue(ctx, bnd);
    if (!rx->has_error) {
        rx->has_error = true;
        rx->pending_error = err;
    } else {
        JS_FreeValue(ctx, err);
    }
}

static inline JSValue bqs_rx_finish(BqsRxGraph *rx, JSContext *ctx, JSValue ret) {
    if (rx->has_error && rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates && rx->running_depth == 0) {
        JSValue err = rx->pending_error;
        rx->pending_error = JS_UNDEFINED;
        rx->has_error = false;
        JS_FreeValue(ctx, ret);
        return JS_Throw(ctx, err);
    }
    return ret;
}

/* ---------- Cleanup & Owner Disposal ---------- */

static void bqs_rx_clean_node_children(BqsRxGraph *rx, JSContext *ctx, uint32_t id, BqsU32Vec *out_slots) {
    /* 1. Move out owned children, cleanups, owned DOM nodes, and contexts before calling JS! */
    BqsU32Vec owned = rx->nodes[id].owned;
    rx->nodes[id].owned.data = NULL;
    rx->nodes[id].owned.len = 0;
    rx->nodes[id].owned.cap = 0;

    BqsValVec cleanups = rx->nodes[id].cleanups;
    rx->nodes[id].cleanups.data = NULL;
    rx->nodes[id].cleanups.len = 0;
    rx->nodes[id].cleanups.cap = 0;

    BqsValVec owned_nodes = rx->nodes[id].owned_nodes;
    rx->nodes[id].owned_nodes.data = NULL;
    rx->nodes[id].owned_nodes.len = 0;
    rx->nodes[id].owned_nodes.cap = 0;

    /* Reset any contexts provided inside the previous run back to the inherited lexical chain. */
    BqsRxCtxFrame *old_ctx = rx->nodes[id].ctx_frame;
    rx->nodes[id].ctx_frame = bqs_rx_ctx_retain(rx->nodes[id].inherited_ctx);
    bqs_rx_ctx_release(old_ctx, rx->rt);

    /* Dispose owned child computations/owners first (matching Solid 1.9). */
    for (uint32_t i = 0; i < owned.len; i++) {
        uint32_t cid = owned.data[i];
        if (cid != BQS_RX_NONE && cid < rx->nodes_len && rx->nodes[cid].owner == id) {
            bqs_rx_dispose_node(rx, ctx, cid, false, out_slots);
        }
    }
    bqs_u32_free(&owned);

    /* Release tracked DOM nodes via hook (inside untrack). */
    if (owned_nodes.len > 0) {
        uint32_t prev_obs = rx->current_observer;
        rx->current_observer = BQS_RX_NONE;
        if (JS_IsFunction(ctx, rx->on_release_node)) {
            JSValue hook = JS_DupValue(ctx, rx->on_release_node);
            for (uint32_t i = 0; i < owned_nodes.len; i++) {
                JSValueConst nd = owned_nodes.data[i];
                if (JS_IsObject(nd)) {
                    JSValue rel = JS_GetProperty(ctx, nd, rx->atom_released);
                    bool already = JS_IsBool(rel) && JS_VALUE_GET_BOOL(rel);
                    JS_FreeValue(ctx, rel);
                    if (already) continue;
                }
                JSValue r = JS_Call(ctx, hook, JS_UNDEFINED, 1, &owned_nodes.data[i]);
                if (JS_IsException(r)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                } else {
                    JS_FreeValue(ctx, r);
                }
            }
            JS_FreeValue(ctx, hook);
        }
        rx->current_observer = prev_obs;
        bqs_val_free(&owned_nodes, rx->rt);
    }

    /* Run registered onCleanup callbacks inside untrack. */
    if (cleanups.len > 0) {
        uint32_t prev_obs = rx->current_observer;
        uint32_t prev_own = rx->current_owner;
        rx->current_observer = BQS_RX_NONE;
        rx->current_owner = BQS_RX_NONE;
        for (uint32_t i = 0; i < cleanups.len; i++) {
            if (JS_IsFunction(ctx, cleanups.data[i])) {
                JSValue r = JS_Call(ctx, cleanups.data[i], JS_UNDEFINED, 0, NULL);
                if (JS_IsException(r)) {
                    bqs_rx_handle_error(rx, ctx, JS_GetException(ctx), id);
                } else {
                    JS_FreeValue(ctx, r);
                }
            }
        }
        rx->current_observer = prev_obs;
        rx->current_owner = prev_own;
        bqs_val_free(&cleanups, rx->rt);
    }
}

static void bqs_rx_dispose_node(BqsRxGraph *rx, JSContext *ctx, uint32_t id, bool detach_from_owner, BqsU32Vec *out_slots) {
    if (id == BQS_RX_NONE || id >= rx->nodes_len) return;
    if (rx->nodes[id].life != BQS_RX_LIFE_LIVE) return;

    rx->nodes[id].life = BQS_RX_LIFE_DISPOSING;
    if (out_slots) {
        bqs_u32_push(out_slots, id);
    }

    if (detach_from_owner) {
        uint32_t own = rx->nodes[id].owner;
        if (own != BQS_RX_NONE && own < rx->nodes_len && rx->nodes[own].life != BQS_RX_LIFE_FREE) {
            bqs_u32_swap_remove(&rx->nodes[own].owned, id);
        }
        rx->nodes[id].owner = BQS_RX_NONE;
    }

    bqs_rx_detach_sources(rx, id);
    bqs_rx_clean_node_children(rx, ctx, id, out_slots);

    /* Re-index after cleanups (nodes array could have grown). */
    bqs_rx_detach_observers(rx, id);
    JSValue fn = rx->nodes[id].fn;
    JSValue bnd = rx->nodes[id].boundary;
    JSValue bn = rx->nodes[id].bind_node;
    JSValue bname = rx->nodes[id].bind_name;
    JSValue bapply = rx->nodes[id].bind_apply;
    rx->nodes[id].fn = JS_UNDEFINED;
    rx->nodes[id].boundary = JS_UNDEFINED;
    rx->nodes[id].bind_node = JS_UNDEFINED;
    rx->nodes[id].bind_name = JS_UNDEFINED;
    rx->nodes[id].bind_apply = JS_UNDEFINED;
    rx->nodes[id].bind_kind = BQS_RX_BIND_NONE;
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, bnd);
    JS_FreeValue(ctx, bn);
    JS_FreeValue(ctx, bname);
    JS_FreeValue(ctx, bapply);
    bqs_rx_ctx_release(rx->nodes[id].ctx_frame, rx->rt);
    bqs_rx_ctx_release(rx->nodes[id].inherited_ctx, rx->rt);
    rx->nodes[id].ctx_frame = NULL;
    rx->nodes[id].inherited_ctx = NULL;

    if (rx->nodes[id].kind == BQS_RX_KIND_MEMO && rx->nodes[id].has_handle) {
        /* Keep last value alive for disposed memo handle until JS GC finalizes it. */
        rx->nodes[id].life = BQS_RX_LIFE_DISPOSED;
        rx->nodes[id].state = BQS_RX_STATE_CLEAN;
    } else {
        JSValue val = rx->nodes[id].value;
        JSValue ceq = rx->nodes[id].custom_eq;
        rx->nodes[id].value = JS_UNDEFINED;
        rx->nodes[id].custom_eq = JS_UNDEFINED;
        JS_FreeValue(ctx, val);
        JS_FreeValue(ctx, ceq);
        bqs_rx_recycle_slot(rx, id);
    }
}

/* ---------- Solid 1.9 Propagation & Scheduling ---------- */

static void bqs_rx_mark_downstream(BqsRxGraph *rx, uint32_t id) {
    /* Iterative DFS to avoid C stack overflow on deep memo chains. */
    uint32_t stack_buf[64];
    uint32_t *stack = stack_buf;
    uint32_t sp = 0;
    uint32_t cap = 64;

    BqsRxNode *root = &rx->nodes[id];
    for (uint32_t i = 0; i < root->observers.len; i++) {
        uint32_t oid = root->observers.data[i];
        if (sp == cap) {
            uint32_t nc = cap * 2u;
            uint32_t *ns = (stack == stack_buf)
                ? (uint32_t *)malloc((size_t)nc * sizeof(uint32_t))
                : (uint32_t *)realloc(stack, (size_t)nc * sizeof(uint32_t));
            if (!ns) goto done;
            if (stack == stack_buf) memcpy(ns, stack_buf, sp * sizeof(uint32_t));
            stack = ns;
            cap = nc;
        }
        stack[sp++] = oid;
    }

    while (sp > 0) {
        uint32_t cur = stack[--sp];
        if (cur == BQS_RX_NONE || cur >= rx->nodes_len) continue;
        BqsRxNode *cn = &rx->nodes[cur];
        if (cn->life != BQS_RX_LIFE_LIVE || cn->state != BQS_RX_STATE_CLEAN) continue;
        cn->state = BQS_RX_STATE_PENDING;
        if (cn->kind == BQS_RX_KIND_USER_EFFECT) {
            bqs_u32_push(&rx->effects, cur);
        } else {
            bqs_u32_push(&rx->updates, cur);
        }
        for (uint32_t i = 0; i < cn->observers.len; i++) {
            uint32_t oid = cn->observers.data[i];
            if (sp == cap) {
                uint32_t nc = cap * 2u;
                uint32_t *ns = (stack == stack_buf)
                    ? (uint32_t *)malloc((size_t)nc * sizeof(uint32_t))
                    : (uint32_t *)realloc(stack, (size_t)nc * sizeof(uint32_t));
                if (!ns) goto done;
                if (stack == stack_buf) memcpy(ns, stack_buf, sp * sizeof(uint32_t));
                stack = ns;
                cap = nc;
            }
            stack[sp++] = oid;
        }
    }

done:
    if (stack != stack_buf) free(stack);
}

static void bqs_rx_notify_observers(BqsRxGraph *rx, uint32_t id) {
    uint32_t n_obs = rx->nodes[id].observers.len;
    if (n_obs == 0) return;
    /* Copy observer IDs to stack/heap since marking only mutates states/queues, not observers. */
    for (uint32_t i = 0; i < n_obs; i++) {
        uint32_t oid = rx->nodes[id].observers.data[i];
        if (oid == BQS_RX_NONE || oid >= rx->nodes_len) continue;
        BqsRxNode *on = &rx->nodes[oid];
        if (on->life != BQS_RX_LIFE_LIVE) continue;
        if (on->state == BQS_RX_STATE_CLEAN) {
            if (on->kind == BQS_RX_KIND_USER_EFFECT) {
                bqs_u32_push(&rx->effects, oid);
            } else {
                bqs_u32_push(&rx->updates, oid);
            }
            if (on->kind == BQS_RX_KIND_MEMO) {
                bqs_rx_mark_downstream(rx, oid);
            }
        }
        on->state = BQS_RX_STATE_STALE;
    }
}

static void bqs_rx_look_upstream(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    if (id == BQS_RX_NONE || id >= rx->nodes_len) return;
    if (rx->nodes[id].life != BQS_RX_LIFE_LIVE) return;
    rx->nodes[id].state = BQS_RX_STATE_CLEAN;

    /* Snapshot source IDs because updating an upstream memo may reallocate rx->nodes. */
    uint32_t src_len = rx->nodes[id].sources.len;
    if (src_len == 0) return;
    uint32_t small_buf[16];
    uint32_t *srcs = src_len <= 16u ? small_buf : (uint32_t *)malloc((size_t)src_len * sizeof(uint32_t));
    if (!srcs) return;
    memcpy(srcs, rx->nodes[id].sources.data, (size_t)src_len * sizeof(uint32_t));

    for (uint32_t i = 0; i < src_len; i++) {
        uint32_t sid = srcs[i];
        if (sid == BQS_RX_NONE || sid >= rx->nodes_len) continue;
        BqsRxNode *sn = &rx->nodes[sid];
        if (sn->life != BQS_RX_LIFE_LIVE || sn->kind != BQS_RX_KIND_MEMO) continue;
        if (sn->state == BQS_RX_STATE_STALE) {
            bqs_rx_run_top(rx, ctx, sid);
        } else if (sn->state == BQS_RX_STATE_PENDING) {
            bqs_rx_look_upstream(rx, ctx, sid);
        }
        /* If an upstream memo changed, it marked `id` STALE; stop checking further sources! */
        if (rx->nodes[id].life != BQS_RX_LIFE_LIVE || rx->nodes[id].state == BQS_RX_STATE_STALE) {
            break;
        }
    }

    if (srcs != small_buf) free(srcs);
}

static bool bqs_rx_values_equal(BqsRxGraph *rx, JSContext *ctx, uint32_t id, JSValueConst prev, JSValueConst next) {
    uint8_t mode = rx->nodes[id].eq_mode;
    if (mode == BQS_RX_EQ_NEVER) return false;
    if (mode == BQS_RX_EQ_DEFAULT) {
        return JS_IsSameValue(ctx, prev, next);
    }
    JSValue ceq = JS_DupValue(ctx, rx->nodes[id].custom_eq);
    if (!JS_IsFunction(ctx, ceq)) {
        JS_FreeValue(ctx, ceq);
        return JS_IsSameValue(ctx, prev, next);
    }
    uint32_t prev_obs = rx->current_observer;
    rx->current_observer = BQS_RX_NONE;
    JSValue argv[2] = { (JSValue)prev, (JSValue)next };
    JSValue res = JS_Call(ctx, ceq, JS_UNDEFINED, 2, argv);
    rx->current_observer = prev_obs;
    JS_FreeValue(ctx, ceq);
    if (JS_IsException(res)) {
        bqs_rx_handle_error(rx, ctx, JS_GetException(ctx), id);
        return false;
    }
    bool eq = JS_ToBool(ctx, res) > 0;
    JS_FreeValue(ctx, res);
    return eq;
}

static void bqs_rx_update_computation(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    if (id == BQS_RX_NONE || id >= rx->nodes_len) return;
    if (rx->nodes[id].life != BQS_RX_LIFE_LIVE) return;
    if (!JS_IsFunction(ctx, rx->nodes[id].fn)) return;

    uint32_t expected_gen = rx->nodes[id].gen;
    uint8_t kind = rx->nodes[id].kind;
    uint8_t bind_kind = rx->nodes[id].bind_kind;
    bool zero_arg = rx->nodes[id].zero_arg;

    if (rx->nodes[id].sources.len > 0) {
        bqs_rx_detach_sources(rx, id);
    }
    if (rx->nodes[id].owned.len > 0 || rx->nodes[id].cleanups.len > 0
        || rx->nodes[id].owned_nodes.len > 0 || rx->nodes[id].ctx_frame != rx->nodes[id].inherited_ctx) {
        bqs_rx_clean_node_children(rx, ctx, id, NULL);
        /* Cleanup may have disposed this computation! */
        if (id >= rx->nodes_len || rx->nodes[id].gen != expected_gen || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
            return;
        }
    }

    rx->nodes[id].state = BQS_RX_STATE_CLEAN;
    JSValue fn = JS_DupValue(ctx, rx->nodes[id].fn);
    JSValue prev = bind_kind == BQS_RX_BIND_NONE ? JS_DupValue(ctx, rx->nodes[id].value) : JS_UNDEFINED;
    JSValue bnd = JS_DupValue(ctx, rx->nodes[id].boundary);
    JSValue b_node = bind_kind != BQS_RX_BIND_NONE ? JS_DupValue(ctx, rx->nodes[id].bind_node) : JS_UNDEFINED;
    JSValue b_name = bind_kind != BQS_RX_BIND_NONE ? JS_DupValue(ctx, rx->nodes[id].bind_name) : JS_UNDEFINED;
    JSValue b_apply = bind_kind != BQS_RX_BIND_NONE ? JS_DupValue(ctx, rx->nodes[id].bind_apply) : JS_UNDEFINED;
    uint32_t b_node_id = rx->nodes[id].bind_node_id;

    uint32_t prev_obs = rx->current_observer;
    uint32_t prev_own = rx->current_owner;
    rx->current_observer = id;
    rx->current_owner = id;
    bool pushed_bnd = false;
    if (JS_IsFunction(ctx, bnd)) {
        bqs_val_push(&rx->boundary_stack, bnd);
        pushed_bnd = true;
    } else {
        JS_FreeValue(ctx, bnd);
    }

    rx->running_depth++;
    JSValue next;
    if (bind_kind != BQS_RX_BIND_NONE) {
        JSValue val = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
        if (JS_IsException(val)) {
            next = val;
        } else {
            bool handled_c = false;
            struct BqsAppVm *vm = (struct BqsAppVm *)JS_GetContextOpaque(ctx);
            BqsOpWriter *ops = vm ? bqs_app_vm_ops(vm) : NULL;
            if (ops && b_node_id != 0u && JS_IsObject(b_node)) {
                JSValue rel_v = JS_GetProperty(ctx, b_node, rx->atom_released);
                bool released = JS_IsBool(rel_v) && JS_VALUE_GET_BOOL(rel_v);
                JS_FreeValue(ctx, rel_v);
                if (released) {
                    handled_c = true;
                } else if (bind_kind == BQS_RX_BIND_CLASS && JS_IsString(val)) {
                    JSValue prev_cls = JS_GetProperty(ctx, b_node, rx->atom_last_class_fast);
                    bool same_cls = JS_IsString(prev_cls) && JS_IsSameValue(ctx, prev_cls, val);
                    JS_FreeValue(ctx, prev_cls);
                    if (same_cls) {
                        handled_c = true;
                    } else {
                        JSValue lp = JS_GetProperty(ctx, b_node, rx->atom_last_props);
                        if (JS_IsObject(lp)) {
                            JSValue lpc = JS_GetProperty(ctx, lp, rx->atom_class);
                            bool same_lp = JS_IsString(lpc) && JS_IsSameValue(ctx, lpc, val);
                            JS_FreeValue(ctx, lpc);
                            if (same_lp) {
                                JS_SetProperty(ctx, b_node, rx->atom_last_class_fast, JS_DupValue(ctx, val));
                                JS_FreeValue(ctx, lp);
                                handled_c = true;
                            } else {
                                JS_SetProperty(ctx, lp, rx->atom_class, JS_DupValue(ctx, val));
                                JS_FreeValue(ctx, lp);
                            }
                        } else {
                            JS_FreeValue(ctx, lp);
                        }
                        if (!handled_c) {
                            JS_SetProperty(ctx, b_node, rx->atom_last_class_fast, JS_DupValue(ctx, val));
                            JSValue lpj = JS_GetProperty(ctx, b_node, rx->atom_last_prop_json);
                            if (JS_IsObject(lpj)) {
                                JS_DeleteProperty(ctx, lpj, rx->atom_class, 0);
                            }
                            JS_FreeValue(ctx, lpj);
                            if (bqs_ops_write_class_c(ops, ctx, b_node_id, val)) {
                                handled_c = true;
                            }
                        }
                    }
                } else if (bind_kind == BQS_RX_BIND_STYLE && JS_IsObject(val) && !JS_IsFunction(ctx, val)) {
                    JSValue ph_v = JS_GetProperty(ctx, b_node, rx->atom_last_style_hash);
                    int64_t prev_h = 0;
                    if (JS_IsNumber(ph_v)) JS_ToInt64(ctx, &prev_h, ph_v);
                    JS_FreeValue(ctx, ph_v);
                    bool fast_ok = true;
                    JSValue hd = JS_GetProperty(ctx, b_node, rx->atom_has_drag_value);
                    if (JS_ToBool(ctx, hd)) fast_ok = false;
                    JS_FreeValue(ctx, hd);
                    if (fast_ok && prev_h != 0) {
                        JSValue ha = JS_GetProperty(ctx, b_node, rx->atom_has_style_anim);
                        JSValue uc = JS_GetProperty(ctx, b_node, rx->atom_user_cursor);
                        JSValue spe = JS_GetProperty(ctx, b_node, rx->atom_style_pointer_events);
                        if (JS_ToBool(ctx, ha) || JS_ToBool(ctx, uc) || JS_ToBool(ctx, spe)) fast_ok = false;
                        JS_FreeValue(ctx, ha);
                        JS_FreeValue(ctx, uc);
                        JS_FreeValue(ctx, spe);
                    }
                    if (fast_ok) {
                        int64_t packed = bqs_ops_write_style_c(ops, ctx, b_node_id, val, prev_h);
                        if (packed == -2) {
                            handled_c = true;
                        } else if (packed >= 0 && (packed & 7) == 0) {
                            JS_SetProperty(ctx, b_node, rx->atom_last_style_hash, JS_NewInt64(ctx, packed));
                            JS_SetProperty(ctx, b_node, rx->atom_last_style_obj, JS_DupValue(ctx, val));
                            JS_SetProperty(ctx, b_node, rx->atom_last_plain_style, JS_DupValue(ctx, val));
                            if (prev_h != 0) {
                                JSValue lsj = JS_GetProperty(ctx, b_node, rx->atom_last_style_json_val);
                                if (!JS_IsUndefined(lsj)) {
                                    JS_SetProperty(ctx, b_node, rx->atom_last_style_json_val, JS_UNDEFINED);
                                }
                                JS_FreeValue(ctx, lsj);
                                JSValue lty = JS_GetProperty(ctx, b_node, rx->atom_last_ty);
                                if (!JS_IsUndefined(lty)) {
                                    JS_SetProperty(ctx, b_node, rx->atom_last_ty, JS_UNDEFINED);
                                }
                                JS_FreeValue(ctx, lty);
                            }
                            handled_c = true;
                        }
                    }
                }
            }
            if (handled_c) {
                next = JS_UNDEFINED;
            } else if (bind_kind == BQS_RX_BIND_CLASS) {
                JSValue cargs[2] = { b_node, val };
                next = JS_Call(ctx, b_apply, JS_UNDEFINED, 2, cargs);
            } else {
                JSValue pargs[3] = { b_node, b_name, val };
                next = JS_Call(ctx, b_apply, JS_UNDEFINED, 3, pargs);
            }
            JS_FreeValue(ctx, val);
        }
    } else if (zero_arg) {
        next = JS_Call(ctx, fn, JS_UNDEFINED, 0, NULL);
    } else {
        next = JS_Call(ctx, fn, JS_UNDEFINED, 1, &prev);
    }
    rx->running_depth--;

    if (pushed_bnd && rx->boundary_stack.len > 0) {
        JSValue popped = rx->boundary_stack.data[--rx->boundary_stack.len];
        JS_FreeValue(ctx, popped);
    }
    rx->current_observer = prev_obs;
    rx->current_owner = prev_own;
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, b_node);
    JS_FreeValue(ctx, b_name);
    JS_FreeValue(ctx, b_apply);

    if (JS_IsException(next)) {
        JS_FreeValue(ctx, prev);
        bqs_rx_handle_error(rx, ctx, JS_GetException(ctx), id);
        return;
    }

    /* Check still live after user callback. */
    if (id >= rx->nodes_len || rx->nodes[id].gen != expected_gen || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
        JS_FreeValue(ctx, prev);
        JS_FreeValue(ctx, next);
        return;
    }

    if (kind == BQS_RX_KIND_MEMO) {
        bool same = bqs_rx_values_equal(rx, ctx, id, prev, next);
        JS_FreeValue(ctx, prev);
        if (id >= rx->nodes_len || rx->nodes[id].gen != expected_gen || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
            JS_FreeValue(ctx, next);
            return;
        }
        if (!same) {
            JSValue old = rx->nodes[id].value;
            rx->nodes[id].value = next;
            JS_FreeValue(ctx, old);
            bqs_rx_notify_observers(rx, id);
        } else {
            JS_FreeValue(ctx, next);
        }
    } else {
        /* Effect / RenderEffect: if fn returned a cleanup function, register it on this owner! */
        JS_FreeValue(ctx, prev);
        if (JS_IsFunction(ctx, next)) {
            bqs_val_push(&rx->nodes[id].cleanups, next);
        } else {
            JS_FreeValue(ctx, next);
        }
    }
}

static void bqs_rx_run_top(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    if (id == BQS_RX_NONE || id >= rx->nodes_len) return;
    if (rx->nodes[id].life != BQS_RX_LIFE_LIVE) return;
    if (rx->nodes[id].state == BQS_RX_STATE_CLEAN) return;
    if (rx->nodes[id].state == BQS_RX_STATE_PENDING) {
        bqs_rx_look_upstream(rx, ctx, id);
        if (id >= rx->nodes_len || rx->nodes[id].life != BQS_RX_LIFE_LIVE || rx->nodes[id].state != BQS_RX_STATE_STALE) {
            return;
        }
    }

    /* Walk ancestor owners to run any dirty ancestor first (prevents running disposed children). */
    uint32_t anc_buf[32];
    uint32_t *anc = anc_buf;
    uint32_t anc_len = 0;
    uint32_t anc_cap = 32;

    uint32_t cur = rx->nodes[id].owner;
    while (cur != BQS_RX_NONE && cur < rx->nodes_len) {
        BqsRxNode *cn = &rx->nodes[cur];
        if (cn->life != BQS_RX_LIFE_LIVE) break;
        if (cn->state != BQS_RX_STATE_CLEAN) {
            if (anc_len == anc_cap) {
                uint32_t nc = anc_cap * 2u;
                uint32_t *na = (anc == anc_buf)
                    ? (uint32_t *)malloc((size_t)nc * sizeof(uint32_t))
                    : (uint32_t *)realloc(anc, (size_t)nc * sizeof(uint32_t));
                if (!na) break;
                if (anc == anc_buf) memcpy(na, anc_buf, anc_len * sizeof(uint32_t));
                anc = na;
                anc_cap = nc;
            }
            anc[anc_len++] = cur;
        }
        cur = cn->owner;
    }

    for (uint32_t i = anc_len; i > 0; i--) {
        uint32_t aid = anc[i - 1u];
        if (aid >= rx->nodes_len || rx->nodes[aid].life != BQS_RX_LIFE_LIVE) continue;
        if (rx->nodes[aid].state == BQS_RX_STATE_STALE) {
            bqs_rx_update_computation(rx, ctx, aid);
        } else if (rx->nodes[aid].state == BQS_RX_STATE_PENDING) {
            bqs_rx_look_upstream(rx, ctx, aid);
            if (aid < rx->nodes_len && rx->nodes[aid].life == BQS_RX_LIFE_LIVE && rx->nodes[aid].state == BQS_RX_STATE_STALE) {
                bqs_rx_update_computation(rx, ctx, aid);
            }
        }
    }

    if (anc != anc_buf) free(anc);

    if (id < rx->nodes_len && rx->nodes[id].life == BQS_RX_LIFE_LIVE && rx->nodes[id].state == BQS_RX_STATE_STALE) {
        bqs_rx_update_computation(rx, ctx, id);
    }
}

static void bqs_rx_complete_updates(BqsRxGraph *rx, JSContext *ctx) {
    if (rx->in_updates) return;
    rx->in_updates = true;
    uint32_t guard = 0;

    while ((rx->updates.len > 0 || rx->effects.len > 0) && guard < BQS_RX_MAX_FLUSH_GUARD) {
        guard++;
        /* Phase 1: drain all memos & renderEffects before user effects. */
        while (rx->updates.len > 0 && guard < BQS_RX_MAX_FLUSH_GUARD) {
            guard++;
            BqsU32Vec batch = rx->updates;
            rx->updates.data = NULL;
            rx->updates.len = 0;
            rx->updates.cap = 0;
            for (uint32_t i = 0; i < batch.len; i++) {
                bqs_rx_run_top(rx, ctx, batch.data[i]);
            }
            bqs_u32_free(&batch);
        }

        /* Phase 2: drain user effects. */
        if (rx->effects.len > 0) {
            BqsU32Vec batch = rx->effects;
            rx->effects.data = NULL;
            rx->effects.len = 0;
            rx->effects.cap = 0;
            for (uint32_t i = 0; i < batch.len; i++) {
                bqs_rx_run_top(rx, ctx, batch.data[i]);
            }
            bqs_u32_free(&batch);
        }
    }

    rx->in_updates = false;

    /* Trigger core_rt.js scheduleFlushOps() if installed. */
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && rx->running_depth == 0 && JS_IsFunction(ctx, rx->on_flush)) {
        JSValue hook = JS_DupValue(ctx, rx->on_flush);
        JSValue r = JS_Call(ctx, hook, JS_UNDEFINED, 0, NULL);
        JS_FreeValue(ctx, hook);
        if (JS_IsException(r)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        } else {
            JS_FreeValue(ctx, r);
        }
    }
}

/* ---------- Core Read & Write Operations (~5 ns hot path) ---------- */

static inline JSValue bqs_rx_read_id(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    BqsRxNode *n = &rx->nodes[id];
    if (n->kind == BQS_RX_KIND_MEMO && n->life == BQS_RX_LIFE_LIVE && n->state != BQS_RX_STATE_CLEAN) {
        if (n->state == BQS_RX_STATE_PENDING) {
            bqs_rx_look_upstream(rx, ctx, id);
        }
        if (id < rx->nodes_len && rx->nodes[id].life == BQS_RX_LIFE_LIVE && rx->nodes[id].state == BQS_RX_STATE_STALE) {
            bqs_rx_update_computation(rx, ctx, id);
        }
    }
    if (id < rx->nodes_len && rx->nodes[id].life == BQS_RX_LIFE_LIVE) {
        bqs_rx_track(rx, id);
    }
    JSValue ret = (id < rx->nodes_len) ? JS_DupValue(ctx, rx->nodes[id].value) : JS_UNDEFINED;
    return bqs_rx_finish(rx, ctx, ret);
}

static bool bqs_rx_write_id(BqsRxGraph *rx, JSContext *ctx, uint32_t id, JSValue next_val) {
    if (id == BQS_RX_NONE || id >= rx->nodes_len || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
        JS_FreeValue(ctx, next_val);
        return false;
    }
    JSValue prev = JS_DupValue(ctx, rx->nodes[id].value);
    bool same = bqs_rx_values_equal(rx, ctx, id, prev, next_val);
    JS_FreeValue(ctx, prev);
    if (same) {
        JS_FreeValue(ctx, next_val);
        return false;
    }
    if (id >= rx->nodes_len || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
        JS_FreeValue(ctx, next_val);
        return false;
    }
    JSValue old = rx->nodes[id].value;
    rx->nodes[id].value = next_val;
    JS_FreeValue(ctx, old);

    bqs_rx_notify_observers(rx, id);
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
        bqs_rx_complete_updates(rx, ctx);
    }
    return true;
}

/* ---------- 4 Native Callable JSClassDefs: Signal, SignalSetter, Memo, Resource ---------- */

static JSValue bqs_rx_signal_call(
    JSContext *ctx,
    JSValueConst func_obj,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int flags) {
    (void)this_val;
    (void)flags;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    JSClassID cid = JS_GetClassID(func_obj);
    void *p = JS_GetOpaque(func_obj, cid);
    if (!p) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return JS_UNDEFINED;

    if (argc == 0 || cid == rx->cls_memo) {
        return bqs_rx_read_id(rx, ctx, id);
    }

    /* 1+ arg on Signal: direct write or updater fn(prev). */
    JSValue val = JS_DupValue(ctx, argv[0]);
    if (JS_IsFunction(ctx, val)) {
        JSValue prev = JS_DupValue(ctx, rx->nodes[id].value);
        JSValue next = JS_Call(ctx, val, JS_UNDEFINED, 1, &prev);
        JS_FreeValue(ctx, prev);
        JS_FreeValue(ctx, val);
        if (JS_IsException(next)) return next;
        val = next;
    }
    JSValue returned = JS_DupValue(ctx, val);
    bqs_rx_write_id(rx, ctx, id, val);
    return bqs_rx_finish(rx, ctx, returned);
}

static JSValue bqs_rx_setter_call(
    JSContext *ctx,
    JSValueConst func_obj,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int flags) {
    (void)this_val;
    (void)flags;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    void *p = JS_GetOpaque(func_obj, rx->cls_setter);
    if (!p) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return JS_UNDEFINED;

    JSValue val = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    if (JS_IsFunction(ctx, val)) {
        JSValue prev = JS_DupValue(ctx, rx->nodes[id].value);
        JSValue next = JS_Call(ctx, val, JS_UNDEFINED, 1, &prev);
        JS_FreeValue(ctx, prev);
        JS_FreeValue(ctx, val);
        if (JS_IsException(next)) return next;
        val = next;
    }
    JSValue returned = JS_DupValue(ctx, val);
    bqs_rx_write_id(rx, ctx, id, val);
    return bqs_rx_finish(rx, ctx, returned);
}

static void bqs_rx_gc_mark(JSRuntime *rt, JSValueConst obj, JS_MarkFunc *mark_func) {
    BqsRxGraph *rx = bqs_rx_of_rt(rt);
    if (!rx) return;
    JSClassID cid = JS_GetClassID(obj);
    void *p = JS_GetOpaque(obj, cid);
    if (!p) return;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return;
    BqsRxNode *n = &rx->nodes[id];
    /* Critical GC invariant: ONLY mark values owned by the JS handle
     * (Signal or Disposed Memo). NEVER mark a Live Memo (owned by its reactive owner). */
    if (bqs_rx_held_by_handle(n)) {
        JS_MarkValue(rt, n->value, mark_func);
        if (n->eq_mode == BQS_RX_EQ_CUSTOM) {
            JS_MarkValue(rt, n->custom_eq, mark_func);
        }
    }
}

static void bqs_rx_finalize(JSRuntime *rt, JSValue obj) {
    BqsRxGraph *rx = bqs_rx_of_rt(rt);
    if (!rx) return;
    JSClassID cid = JS_GetClassID(obj);
    if (cid == rx->cls_setter) return;
    void *p = JS_GetOpaque(obj, cid);
    if (!p) return;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return;
    BqsRxNode *n = &rx->nodes[id];
    n->has_handle = false;
    if (bqs_rx_held_by_handle(n)) {
        if (n->life == BQS_RX_LIFE_LIVE && n->kind == BQS_RX_KIND_SIGNAL) {
            bqs_rx_detach_observers(rx, id);
        }
        JSValue val = n->value;
        JSValue ceq = n->custom_eq;
        n->value = JS_UNDEFINED;
        n->custom_eq = JS_UNDEFINED;
        JS_FreeValueRT(rt, val);
        JS_FreeValueRT(rt, ceq);
        bqs_rx_recycle_slot(rx, id);
    }
}

/* Lazy bound `signal.set` / `signal.update` (detached callbacks don't retain the Signal). */
static JSValue bqs_rx_bound_signal_method(
    JSContext *ctx,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int magic,
    JSValue *data) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    JS_ToUint32(ctx, &id, data[0]);
    JS_ToUint32(ctx, &gen, data[1]);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return JS_UNDEFINED;
    if (magic == 0) {
        /* .set(v) */
        JSValue v = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
        JSValue ret = JS_DupValue(ctx, v);
        bqs_rx_write_id(rx, ctx, id, v);
        return bqs_rx_finish(rx, ctx, ret);
    } else if (magic == 1) {
        /* .update(fn) */
        if (argc == 0 || !JS_IsFunction(ctx, argv[0])) {
            return JS_ThrowTypeError(ctx, "signal.update expects a function");
        }
        JSValue prev = JS_DupValue(ctx, rx->nodes[id].value);
        JSValue next = JS_Call(ctx, argv[0], JS_UNDEFINED, 1, &prev);
        JS_FreeValue(ctx, prev);
        if (JS_IsException(next)) return next;
        JSValue ret = JS_DupValue(ctx, next);
        bqs_rx_write_id(rx, ctx, id, next);
        return bqs_rx_finish(rx, ctx, ret);
    } else {
        /* .peek() */
        return JS_DupValue(ctx, rx->nodes[id].value);
    }
}

static JSValue bqs_rx_signal_bound_getter(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic) {
    (void)argc;
    (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    void *p = JS_GetOpaque(this_val, rx->cls_signal);
    if (!p) return JS_ThrowTypeError(ctx, "not a Signal");
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    JSValue data[2] = { JS_NewUint32(ctx, id), JS_NewUint32(ctx, gen) };
    JSValue fn = JS_NewCFunctionData(ctx, bqs_rx_bound_signal_method, magic == 2 ? 0 : 1, magic, 2, data);
    JS_FreeValue(ctx, data[0]);
    JS_FreeValue(ctx, data[1]);
    return fn;
}

static JSValue bqs_rx_signal_peek_method(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    JSClassID cid = JS_GetClassID(this_val);
    void *p = JS_GetOpaque(this_val, cid);
    if (!p) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return JS_UNDEFINED;
    return JS_DupValue(ctx, rx->nodes[id].value);
}

static JSValue bqs_rx_node_rxid_getter(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc;
    (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    JSClassID cid = JS_GetClassID(this_val);
    if (cid == rx->cls_resource) {
        BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(this_val, rx->cls_resource);
        return res ? JS_NewUint32(ctx, res->memo_id) : JS_UNDEFINED;
    }
    void *p = JS_GetOpaque(this_val, cid);
    if (!p) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    bqs_rx_unpack(p, &id, &gen);
    return JS_NewUint32(ctx, id);
}

static JSValue bqs_rx_memo_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NewString(ctx, "ready");
}

static JSValue bqs_rx_memo_loading(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_FALSE;
}

static JSValue bqs_rx_memo_error(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NULL;
}

static JSValue bqs_rx_memo_latest(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    return bqs_rx_signal_call(ctx, this_val, JS_UNDEFINED, argc, argv, 0);
}

static JSValue bqs_rx_make_signal_obj(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    JSValue obj = JS_NewObjectClass(ctx, (int)rx->cls_signal);
    if (JS_IsException(obj)) {
        bqs_rx_recycle_slot(rx, id);
        return obj;
    }
    rx->nodes[id].has_handle = true;
    JS_SetOpaque(obj, bqs_rx_pack(id, rx->nodes[id].gen));
    return obj;
}

static JSValue bqs_rx_make_setter_obj(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    JSValue obj = JS_NewObjectClass(ctx, (int)rx->cls_setter);
    if (JS_IsException(obj)) return obj;
    JS_SetOpaque(obj, bqs_rx_pack(id, rx->nodes[id].gen));
    return obj;
}

static JSValue bqs_rx_make_memo_obj(BqsRxGraph *rx, JSContext *ctx, uint32_t id) {
    JSValue obj = JS_NewObjectClass(ctx, (int)rx->cls_memo);
    if (JS_IsException(obj)) return obj;
    rx->nodes[id].has_handle = true;
    JS_SetOpaque(obj, bqs_rx_pack(id, rx->nodes[id].gen));
    return obj;
}

/* ---------- Resource Class (Async Computed / Promise-Returning Memo) ---------- */

static void bqs_rx_resource_gc_mark(JSRuntime *rt, JSValueConst obj, JS_MarkFunc *mark_func) {
    BqsRxGraph *rx = bqs_rx_of_rt(rt);
    if (!rx) return;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(obj, rx->cls_resource);
    if (!res) return;
    JS_MarkValue(rt, res->fn, mark_func);
    JS_MarkValue(rt, res->state_sig, mark_func);
    JS_MarkValue(rt, res->err_sig, mark_func);
    JS_MarkValue(rt, res->async_val, mark_func);
    JS_MarkValue(rt, res->active_ac, mark_func);
    JS_MarkValue(rt, res->loading_bnd, mark_func);
}

static void bqs_rx_resource_finalize(JSRuntime *rt, JSValue obj) {
    BqsRxGraph *rx = bqs_rx_of_rt(rt);
    if (!rx) return;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(obj, rx->cls_resource);
    if (!res) return;
    JS_SetOpaque(obj, NULL);
    JS_FreeValueRT(rt, res->fn);
    JS_FreeValueRT(rt, res->state_sig);
    JS_FreeValueRT(rt, res->err_sig);
    JS_FreeValueRT(rt, res->async_val);
    JS_FreeValueRT(rt, res->active_ac);
    JS_FreeValueRT(rt, res->loading_bnd);
    free(res);
}

static JSValue bqs_rx_resource_ensure_sig(BqsRxGraph *rx, JSContext *ctx, JSValue *slot, JSValue initial) {
    if (!JS_IsUndefined(*slot)) {
        JS_FreeValue(ctx, initial);
        return *slot;
    }
    uint32_t sid = bqs_rx_alloc_node(rx, BQS_RX_KIND_SIGNAL);
    if (sid == BQS_RX_NONE) {
        JS_FreeValue(ctx, initial);
        return JS_ThrowOutOfMemory(ctx);
    }
    rx->nodes[sid].value = initial;
    JSValue s = bqs_rx_make_signal_obj(rx, ctx, sid);
    if (JS_IsException(s)) return s;
    *slot = s;
    return s;
}

static JSValue bqs_rx_resource_call(
    JSContext *ctx,
    JSValueConst func_obj,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int flags) {
    (void)this_val; (void)argc; (void)argv; (void)flags;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(func_obj, rx->cls_resource);
    if (!res) return JS_UNDEFINED;
    JSValue mv = JS_UNDEFINED;
    if (bqs_rx_is_live_gen(rx, res->memo_id, res->memo_gen)) {
        mv = bqs_rx_read_id(rx, ctx, res->memo_id);
        if (JS_IsException(mv)) return mv;
    }
    if (res->has_async && !JS_IsUndefined(res->async_val)) {
        JS_FreeValue(ctx, mv);
        return bqs_rx_signal_call(ctx, res->async_val, JS_UNDEFINED, 0, NULL, 0);
    }
    return mv;
}

static JSValue bqs_rx_resource_peek(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(this_val, rx->cls_resource);
    if (!res) return JS_UNDEFINED;
    if (res->has_async && !JS_IsUndefined(res->async_val)) {
        return bqs_rx_signal_peek_method(ctx, res->async_val, 0, NULL);
    }
    if (bqs_rx_is_live_gen(rx, res->memo_id, res->memo_gen)) {
        return JS_DupValue(ctx, rx->nodes[res->memo_id].value);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_rx_resource_state(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_NewString(ctx, "ready");
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(this_val, rx->cls_resource);
    if (!res) return JS_NewString(ctx, "ready");
    JSValue sig = bqs_rx_resource_ensure_sig(rx, ctx, &res->state_sig, JS_NewString(ctx, "ready"));
    if (JS_IsException(sig)) return sig;
    return bqs_rx_signal_call(ctx, sig, JS_UNDEFINED, 0, NULL, 0);
}

static JSValue bqs_rx_resource_loading(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    JSValue st = bqs_rx_resource_state(ctx, this_val, argc, argv);
    if (JS_IsException(st)) return st;
    const char *s = JS_ToCString(ctx, st);
    bool is_loading = s && (strcmp(s, "pending") == 0 || strcmp(s, "refreshing") == 0);
    if (s) JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, st);
    return JS_NewBool(ctx, is_loading);
}

static JSValue bqs_rx_resource_error(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_NULL;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(this_val, rx->cls_resource);
    if (!res) return JS_NULL;
    JSValue sig = bqs_rx_resource_ensure_sig(rx, ctx, &res->err_sig, JS_NULL);
    if (JS_IsException(sig)) return sig;
    return bqs_rx_signal_call(ctx, sig, JS_UNDEFINED, 0, NULL, 0);
}

static JSValue bqs_rx_resource_latest(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    return bqs_rx_resource_call(ctx, this_val, JS_UNDEFINED, argc, argv, 0);
}

static JSValue bqs_rx_resource_abort_cb(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    (void)this_val; (void)argc; (void)argv; (void)magic;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(data[0], rx->cls_resource);
    if (!res || JS_IsUndefined(res->active_ac)) return JS_UNDEFINED;
    JSValue ac = res->active_ac;
    res->active_ac = JS_UNDEFINED;
    JSValue abort_fn = JS_GetProperty(ctx, ac, rx->atom_abort);
    if (JS_IsFunction(ctx, abort_fn)) {
        JSValue r = JS_Call(ctx, abort_fn, ac, 0, NULL);
        if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        else JS_FreeValue(ctx, r);
    }
    JS_FreeValue(ctx, abort_fn);
    JS_FreeValue(ctx, ac);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_resource_settle(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    /* data: [res_obj, ac, seq_u32, is_first_bool] ; magic: 0 = resolve, 1 = reject */
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(data[0], rx->cls_resource);
    if (!res) return JS_UNDEFINED;
    uint32_t seq = 0;
    JS_ToUint32(ctx, &seq, data[2]);
    if (seq != res->run_seq) return JS_UNDEFINED;
    bool first = JS_ToBool(ctx, data[3]) > 0;
    if (!JS_IsUndefined(res->active_ac) && JS_IsSameValue(ctx, res->active_ac, data[1])) {
        JS_FreeValue(ctx, res->active_ac);
        res->active_ac = JS_UNDEFINED;
    }
    JSValue arg0 = argc > 0 ? argv[0] : JS_UNDEFINED;
    rx->batch_depth++;
    if (magic == 0) {
        if (!JS_IsUndefined(res->async_val)) {
            void *p = JS_GetOpaque(res->async_val, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_DupValue(ctx, arg0));
                }
            }
        }
        if (!JS_IsUndefined(res->state_sig)) {
            void *p = JS_GetOpaque(res->state_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_NewString(ctx, "ready"));
                }
            }
        }
    } else {
        if (!JS_IsUndefined(res->err_sig)) {
            void *p = JS_GetOpaque(res->err_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_DupValue(ctx, arg0));
                }
            }
        }
        if (!JS_IsUndefined(res->state_sig)) {
            void *p = JS_GetOpaque(res->state_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_NewString(ctx, "errored"));
                }
            }
        }
    }
    if (first && !JS_IsUndefined(res->loading_bnd)) {
        JSValue dec_fn = JS_GetProperty(ctx, res->loading_bnd, rx->atom_dec);
        if (JS_IsFunction(ctx, dec_fn)) {
            JSValue r = JS_Call(ctx, dec_fn, res->loading_bnd, 0, NULL);
            if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
            else JS_FreeValue(ctx, r);
        }
        JS_FreeValue(ctx, dec_fn);
    }
    rx->batch_depth--;
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
        bqs_rx_complete_updates(rx, ctx);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_ctx_signal_getter(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    /* data: [res_obj, ac_holder_arr] */
    (void)this_val; (void)argc; (void)argv; (void)magic;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    JSValue existing = JS_GetPropertyUint32(ctx, data[1], 0);
    if (!JS_IsUndefined(existing)) {
        JSValue sig = JS_GetProperty(ctx, existing, rx->atom_signal);
        JS_FreeValue(ctx, existing);
        return sig;
    }
    JS_FreeValue(ctx, existing);

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue ac_ctor = JS_GetProperty(ctx, global, rx->atom_abort_controller);
    JS_FreeValue(ctx, global);
    if (!JS_IsFunction(ctx, ac_ctor)) {
        JS_FreeValue(ctx, ac_ctor);
        return JS_UNDEFINED;
    }
    JSValue ac = JS_CallConstructor(ctx, ac_ctor, 0, NULL);
    JS_FreeValue(ctx, ac_ctor);
    if (JS_IsException(ac)) return ac;

    JS_SetPropertyUint32(ctx, data[1], 0, JS_DupValue(ctx, ac));
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(data[0], rx->cls_resource);
    if (res) {
        JS_FreeValue(ctx, res->active_ac);
        res->active_ac = JS_DupValue(ctx, ac);
    }
    /* Register cleanup on current computation owner so re-run/dispose aborts! */
    if (rx->current_owner != BQS_RX_NONE && rx->current_owner < rx->nodes_len) {
        JSValue cb = JS_NewCFunctionData(ctx, bqs_rx_resource_abort_cb, 0, 0, 1, &data[0]);
        if (!JS_IsException(cb)) {
            bqs_val_push(&rx->nodes[rx->current_owner].cleanups, cb);
        }
    }
    JSValue sig = JS_GetProperty(ctx, ac, rx->atom_signal);
    JS_FreeValue(ctx, ac);
    return sig;
}

static JSValue bqs_rx_resource_runner(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    /* data: [res_obj] */
    (void)this_val; (void)magic;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    BqsRxResource *res = (BqsRxResource *)JS_GetOpaque(data[0], rx->cls_resource);
    if (!res) return JS_UNDEFINED;

    /* Abort any pending async run (untracked). */
    if (!JS_IsUndefined(res->active_ac)) {
        uint32_t prev_obs = rx->current_observer;
        rx->current_observer = BQS_RX_NONE;
        bqs_rx_resource_abort_cb(ctx, JS_UNDEFINED, 0, NULL, 0, &data[0]);
        rx->current_observer = prev_obs;
    }

    JSValue prev = argc > 0 ? argv[0] : JS_UNDEFINED;
    JSValue ac_holder = JS_NewArray(ctx);
    JSValue cctx = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, cctx, "previous", JS_DupValue(ctx, prev), JS_PROP_C_W_E);
    JSValue gdata[2] = { data[0], ac_holder };
    JSValue getter = JS_NewCFunctionData(ctx, bqs_rx_ctx_signal_getter, 0, 0, 2, gdata);
    JS_DefinePropertyGetSet(ctx, cctx, rx->atom_signal, getter, JS_UNDEFINED, JS_PROP_CONFIGURABLE);

    JSValue fn = JS_DupValue(ctx, res->fn);
    JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, 1, &cctx);
    JS_FreeValue(ctx, fn);
    JS_FreeValue(ctx, cctx);
    if (JS_IsException(result)) {
        JS_FreeValue(ctx, ac_holder);
        return result;
    }

    /* Check if result is a Promise/thenable. */
    JSValue then_fn = JS_IsObject(result) ? JS_GetProperty(ctx, result, rx->atom_then) : JS_UNDEFINED;
    if (JS_IsFunction(ctx, then_fn)) {
        JSValue ac = JS_GetPropertyUint32(ctx, ac_holder, 0);
        JS_FreeValue(ctx, ac_holder);

        bool first = !res->has_async;
        res->has_async = true;
        uint32_t seq = ++res->run_seq;

        uint32_t prev_obs = rx->current_observer;
        rx->current_observer = BQS_RX_NONE;

        JSValue s_sig = bqs_rx_resource_ensure_sig(rx, ctx, &res->state_sig, JS_NewString(ctx, "ready"));
        JSValue e_sig = bqs_rx_resource_ensure_sig(rx, ctx, &res->err_sig, JS_NULL);
        JSValue a_sig = bqs_rx_resource_ensure_sig(rx, ctx, &res->async_val, JS_UNDEFINED);

        if (!JS_IsException(s_sig)) {
            void *p = JS_GetOpaque(s_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_NewString(ctx, first ? "pending" : "refreshing"));
                }
            }
        }
        if (!JS_IsException(e_sig)) {
            void *p = JS_GetOpaque(e_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_NULL);
                }
            }
        }
        if (first && !JS_IsUndefined(res->loading_bnd)) {
            JSValue inc_fn = JS_GetProperty(ctx, res->loading_bnd, rx->atom_inc);
            if (JS_IsFunction(ctx, inc_fn)) {
                JSValue r = JS_Call(ctx, inc_fn, res->loading_bnd, 0, NULL);
                if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
                else JS_FreeValue(ctx, r);
            }
            JS_FreeValue(ctx, inc_fn);
        }

        JSValue sdata[4] = { data[0], ac, JS_NewUint32(ctx, seq), JS_NewBool(ctx, first) };
        JSValue on_ok = JS_NewCFunctionData(ctx, bqs_rx_resource_settle, 1, 0, 4, sdata);
        JSValue on_err = JS_NewCFunctionData(ctx, bqs_rx_resource_settle, 1, 1, 4, sdata);
        JS_FreeValue(ctx, ac);
        JS_FreeValue(ctx, sdata[2]);
        JS_FreeValue(ctx, sdata[3]);

        JSValue targs[2] = { on_ok, on_err };
        JSValue pr = JS_Call(ctx, then_fn, result, 2, targs);
        JS_FreeValue(ctx, on_ok);
        JS_FreeValue(ctx, on_err);
        JS_FreeValue(ctx, then_fn);
        JS_FreeValue(ctx, result);
        if (JS_IsException(pr)) JS_FreeValue(ctx, JS_GetException(ctx));
        else JS_FreeValue(ctx, pr);

        JSValue ret = !JS_IsException(a_sig) ? bqs_rx_signal_peek_method(ctx, a_sig, 0, NULL) : JS_UNDEFINED;
        rx->current_observer = prev_obs;
        return ret;
    }

    JS_FreeValue(ctx, then_fn);
    JS_FreeValue(ctx, ac_holder);
    if (res->has_async) {
        res->has_async = false;
        if (!JS_IsUndefined(res->state_sig)) {
            uint32_t prev_obs = rx->current_observer;
            rx->current_observer = BQS_RX_NONE;
            void *p = JS_GetOpaque(res->state_sig, rx->cls_signal);
            if (p) {
                uint32_t id = 0, gen = 0;
                bqs_rx_unpack(p, &id, &gen);
                if (bqs_rx_is_live_gen(rx, id, gen)) {
                    bqs_rx_write_id(rx, ctx, id, JS_NewString(ctx, "ready"));
                }
            }
            rx->current_observer = prev_obs;
        }
    }
    return result;
}

/* ---------- Options Helper ---------- */

static void bqs_rx_parse_options(BqsRxGraph *rx, JSContext *ctx, JSValueConst opts, uint8_t *out_mode, JSValue *out_custom) {
    *out_mode = BQS_RX_EQ_DEFAULT;
    *out_custom = JS_UNDEFINED;
    if (!JS_IsObject(opts)) return;
    JSValue eq = JS_GetProperty(ctx, opts, rx->atom_equals);
    if (JS_IsException(eq)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return;
    }
    if (JS_IsFunction(ctx, eq)) {
        *out_mode = BQS_RX_EQ_CUSTOM;
        *out_custom = eq;
    } else if (JS_IsBool(eq) && !JS_ToBool(ctx, eq)) {
        *out_mode = BQS_RX_EQ_NEVER;
        JS_FreeValue(ctx, eq);
    } else {
        JS_FreeValue(ctx, eq);
    }
}

/* ---------- Public JS API Functions on `globalThis.__bjs_rx` ---------- */

static JSValue bqs_rx_js_signal(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_SIGNAL);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    rx->nodes[id].value = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    if (argc > 1) {
        bqs_rx_parse_options(rx, ctx, argv[1], &rx->nodes[id].eq_mode, &rx->nodes[id].custom_eq);
    }
    return bqs_rx_make_signal_obj(rx, ctx, id);
}

static JSValue bqs_rx_js_create_signal(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_SIGNAL);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    rx->nodes[id].value = argc > 0 ? JS_DupValue(ctx, argv[0]) : JS_UNDEFINED;
    if (argc > 1) {
        bqs_rx_parse_options(rx, ctx, argv[1], &rx->nodes[id].eq_mode, &rx->nodes[id].custom_eq);
    }
    JSValue sig = bqs_rx_make_signal_obj(rx, ctx, id);
    if (JS_IsException(sig)) return sig;
    JSValue set = bqs_rx_make_setter_obj(rx, ctx, id);
    if (JS_IsException(set)) {
        JS_FreeValue(ctx, sig);
        return set;
    }
    JSValue pair = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, pair, 0, sig);
    JS_SetPropertyUint32(ctx, pair, 1, set);
    return pair;
}

static bool bqs_rx_is_async_fn(JSContext *ctx, JSValueConst fn) {
    JSValue ctor = JS_GetPropertyStr(ctx, fn, "constructor");
    if (JS_IsException(ctor)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return false;
    }
    JSValue name = JS_GetPropertyStr(ctx, ctor, "name");
    JS_FreeValue(ctx, ctor);
    if (JS_IsException(name)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return false;
    }
    const char *s = JS_ToCString(ctx, name);
    bool is_async = s && strcmp(s, "AsyncFunction") == 0;
    if (s) JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, name);
    return is_async;
}

static JSValue bqs_rx_js_computed(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "computed expects a function");
    }

    int32_t fn_arity = 0;
    JSValue len_v = JS_GetProperty(ctx, argv[0], rx->atom_length);
    if (!JS_IsException(len_v)) {
        JS_ToInt32(ctx, &fn_arity, len_v);
    } else {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, len_v);

    bool needs_resource = (fn_arity > 0) || bqs_rx_is_async_fn(ctx, argv[0]);

    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_MEMO);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    bqs_rx_attach_owner(rx, id);
    if (rx->boundary_stack.len > 0) {
        rx->nodes[id].boundary = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }
    if (argc > 1) {
        bqs_rx_parse_options(rx, ctx, argv[1], &rx->nodes[id].eq_mode, &rx->nodes[id].custom_eq);
    }

    if (!needs_resource) {
        /* Ultra-fast pure C23 sync Memo path: 0 closures, 0 _ComputedCtx, ~5 ns reads! */
        rx->nodes[id].fn = JS_DupValue(ctx, argv[0]);
        rx->nodes[id].zero_arg = true;
        bqs_rx_update_computation(rx, ctx, id);
        /* Check if the sync 0-arg fn happened to return a Promise/thenable dynamically. */
        JSValue init_v = rx->nodes[id].value;
        JSValue then_v = JS_IsObject(init_v) ? JS_GetProperty(ctx, init_v, rx->atom_then) : JS_UNDEFINED;
        bool is_thenable = JS_IsFunction(ctx, then_v);
        JS_FreeValue(ctx, then_v);
        if (!is_thenable) {
            JSValue obj = bqs_rx_make_memo_obj(rx, ctx, id);
            return bqs_rx_finish(rx, ctx, obj);
        }
        /* Rare dynamic thenable returned from 0-arg fn: upgrade into Resource and re-run once. */
        JS_FreeValue(ctx, rx->nodes[id].fn);
        rx->nodes[id].fn = JS_UNDEFINED;
        JS_FreeValue(ctx, rx->nodes[id].value);
        rx->nodes[id].value = JS_UNDEFINED;
    }

    /* Native Resource class (supports async computed, AbortController, previous ctx, Loading boundary). */
    BqsRxResource *res = (BqsRxResource *)calloc(1, sizeof(BqsRxResource));
    if (!res) return JS_ThrowOutOfMemory(ctx);
    res->memo_id = id;
    res->memo_gen = rx->nodes[id].gen;
    res->fn = JS_DupValue(ctx, argv[0]);
    res->state_sig = JS_UNDEFINED;
    res->err_sig = JS_UNDEFINED;
    res->async_val = JS_UNDEFINED;
    res->active_ac = JS_UNDEFINED;
    res->loading_bnd = rx->loading_stack.len > 0
        ? JS_DupValue(ctx, rx->loading_stack.data[rx->loading_stack.len - 1u])
        : JS_UNDEFINED;

    JSValue robj = JS_NewObjectClass(ctx, (int)rx->cls_resource);
    if (JS_IsException(robj)) {
        JS_FreeValue(ctx, res->fn);
        JS_FreeValue(ctx, res->loading_bnd);
        free(res);
        return robj;
    }
    JS_SetOpaque(robj, res);

    JSValue runner = JS_NewCFunctionData(ctx, bqs_rx_resource_runner, 1, 0, 1, &robj);
    if (JS_IsException(runner)) {
        JS_FreeValue(ctx, robj);
        return runner;
    }
    rx->nodes[id].fn = runner;
    rx->nodes[id].zero_arg = false;
    bqs_rx_update_computation(rx, ctx, id);
    return bqs_rx_finish(rx, ctx, robj);
}

static JSValue bqs_rx_linked_sync_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    /* data: [fn, sig_obj] */
    (void)this_val; (void)argc; (void)argv; (void)magic;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    JSValue val = JS_Call(ctx, data[0], JS_UNDEFINED, 0, NULL);
    if (JS_IsException(val)) return val;
    void *p = JS_GetOpaque(data[1], rx->cls_signal);
    if (p) {
        uint32_t id = 0, gen = 0;
        bqs_rx_unpack(p, &id, &gen);
        if (bqs_rx_is_live_gen(rx, id, gen)) {
            bqs_rx_write_id(rx, ctx, id, val);
            return JS_UNDEFINED;
        }
    }
    JS_FreeValue(ctx, val);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_linked_signal(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "linkedSignal expects a function");
    }
    uint32_t sid = bqs_rx_alloc_node(rx, BQS_RX_KIND_SIGNAL);
    if (sid == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    if (argc > 1) {
        bqs_rx_parse_options(rx, ctx, argv[1], &rx->nodes[sid].eq_mode, &rx->nodes[sid].custom_eq);
    }
    JSValue sig = bqs_rx_make_signal_obj(rx, ctx, sid);
    if (JS_IsException(sig)) return sig;

    uint32_t eid = bqs_rx_alloc_node(rx, BQS_RX_KIND_RENDER_EFFECT);
    if (eid == BQS_RX_NONE) {
        JS_FreeValue(ctx, sig);
        return JS_ThrowOutOfMemory(ctx);
    }
    bqs_rx_attach_owner(rx, eid);
    if (rx->boundary_stack.len > 0) {
        rx->nodes[eid].boundary = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }
    JSValue d[2] = { argv[0], sig };
    JSValue sync_fn = JS_NewCFunctionData(ctx, bqs_rx_linked_sync_fn, 0, 0, 2, d);
    rx->nodes[eid].fn = sync_fn;
    rx->nodes[eid].zero_arg = true;
    bqs_rx_update_computation(rx, ctx, eid);
    return bqs_rx_finish(rx, ctx, sig);
}

static JSValue bqs_rx_create_effect_impl(JSContext *ctx, int argc, JSValueConst *argv, uint8_t kind) {
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        return JS_ThrowTypeError(ctx, "effect expects a function");
    }
    uint32_t id = bqs_rx_alloc_node(rx, kind);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    uint32_t expected_gen = rx->nodes[id].gen;
    bqs_rx_attach_owner(rx, id);
    if (rx->boundary_stack.len > 0) {
        rx->nodes[id].boundary = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }
    rx->nodes[id].fn = JS_DupValue(ctx, argv[0]);
    rx->nodes[id].zero_arg = false;
    bqs_rx_update_computation(rx, ctx, id);
    /* Zero-source auto-prune: an effect with no reactive deps, no owned children/nodes, and no cleanups can never re-run. */
    if (id < rx->nodes_len && rx->nodes[id].gen == expected_gen && rx->nodes[id].life == BQS_RX_LIFE_LIVE
        && rx->nodes[id].sources.len == 0 && rx->nodes[id].owned.len == 0
        && rx->nodes[id].cleanups.len == 0 && rx->nodes[id].owned_nodes.len == 0) {
        bqs_rx_dispose_node(rx, ctx, id, true, NULL);
    }
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates && rx->running_depth == 0 && JS_IsFunction(ctx, rx->on_flush)) {
        JSValue hook = JS_DupValue(ctx, rx->on_flush);
        JSValue r = JS_Call(ctx, hook, JS_UNDEFINED, 0, NULL);
        JS_FreeValue(ctx, hook);
        if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        else JS_FreeValue(ctx, r);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_create_bind_impl(
    JSContext *ctx,
    JSValueConst node,
    JSValueConst name,
    JSValueConst getter,
    JSValueConst apply_fn,
    uint8_t bind_kind) {
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || !JS_IsFunction(ctx, getter) || !JS_IsFunction(ctx, apply_fn)) return JS_UNDEFINED;
    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_RENDER_EFFECT);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    uint32_t expected_gen = rx->nodes[id].gen;
    bqs_rx_attach_owner(rx, id);
    if (rx->boundary_stack.len > 0) {
        rx->nodes[id].boundary = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }
    rx->nodes[id].bind_kind = bind_kind;
    rx->nodes[id].fn = JS_DupValue(ctx, getter);
    rx->nodes[id].bind_node = JS_DupValue(ctx, node);
    rx->nodes[id].bind_name = JS_DupValue(ctx, name);
    rx->nodes[id].bind_apply = JS_DupValue(ctx, apply_fn);
    if (bind_kind == BQS_RX_BIND_CLASS || bind_kind == BQS_RX_BIND_STYLE) {
        JSValue nid_v = JS_GetProperty(ctx, node, rx->atom_node_id);
        uint32_t nid = 0u;
        if (JS_IsNumber(nid_v)) JS_ToUint32(ctx, &nid, nid_v);
        JS_FreeValue(ctx, nid_v);
        rx->nodes[id].bind_node_id = nid;
    }
    bqs_rx_update_computation(rx, ctx, id);
    /* Zero-source auto-prune: static getter bindings recycle immediately with 0 retained BqsRxNodes. */
    if (id < rx->nodes_len && rx->nodes[id].gen == expected_gen && rx->nodes[id].life == BQS_RX_LIFE_LIVE
        && rx->nodes[id].sources.len == 0 && rx->nodes[id].owned.len == 0
        && rx->nodes[id].cleanups.len == 0 && rx->nodes[id].owned_nodes.len == 0) {
        bqs_rx_dispose_node(rx, ctx, id, true, NULL);
    }
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates && rx->running_depth == 0 && JS_IsFunction(ctx, rx->on_flush)) {
        JSValue hook = JS_DupValue(ctx, rx->on_flush);
        JSValue r = JS_Call(ctx, hook, JS_UNDEFINED, 0, NULL);
        JS_FreeValue(ctx, hook);
        if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
        else JS_FreeValue(ctx, r);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_js_probe_call(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        if (rx) rx->last_probe_static = true;
        return JS_UNDEFINED;
    }
    uint32_t prev_obs = rx->current_observer;
    uint32_t prev_reads = rx->probe_reads;
    rx->current_observer = BQS_RX_PROBE_SENTINEL;
    rx->probe_reads = 0u;
    JSValue res = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
    uint32_t reads = rx->probe_reads;
    rx->current_observer = prev_obs;
    rx->probe_reads = prev_obs == BQS_RX_PROBE_SENTINEL ? (prev_reads + reads) : prev_reads;
    rx->last_probe_static = (reads == 0u);
    return res;
}

static JSValue bqs_rx_js_was_probe_static(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    return JS_NewBool(ctx, rx ? rx->last_probe_static : false);
}

/* Zero-closure 2-step reactive insert probe:
 * - probeStart(valueFn): evaluates `valueFn()` ONCE under a fresh RENDER_EFFECT node.
 *   If `sources.len == 0`: reparents any created owned children/cleanups/nodes to parent_owner,
 *   recycles the effect node in O(1), sets `last_probe_static = true`, and returns `res` directly!
 *   If `sources.len > 0`: pushes `(id, gen)` on `probe_stack`, sets `last_probe_static = false`,
 *   and returns `res` directly so JS can mount & call `probeFinish(updaterFn)` with ZERO extra closures! */
static JSValue bqs_rx_js_probe_start(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) {
        if (rx) rx->last_probe_static = true;
        return JS_UNDEFINED;
    }
    if (rx->probe_sp >= 32u) {
        rx->last_probe_static = false;
        return JS_ThrowRangeError(ctx, "probe stack overflow");
    }
    uint32_t parent_owner = rx->current_owner;
    uint32_t prev_obs = rx->current_observer;
    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_RENDER_EFFECT);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    uint32_t expected_gen = rx->nodes[id].gen;
    bqs_rx_attach_owner(rx, id);
    if (rx->boundary_stack.len > 0) {
        rx->nodes[id].boundary = JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
    }

    rx->current_observer = id;
    rx->current_owner = id;
    rx->running_depth++;
    JSValue res = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
    rx->running_depth--;
    rx->current_observer = prev_obs;
    rx->current_owner = parent_owner;

    if (JS_IsException(res)) {
        bqs_rx_dispose_node(rx, ctx, id, true, NULL);
        rx->last_probe_static = true;
        bqs_rx_handle_error(rx, ctx, JS_GetException(ctx), parent_owner);
        return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
    }

    if (id >= rx->nodes_len || rx->nodes[id].gen != expected_gen || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
        rx->last_probe_static = true;
        return bqs_rx_finish(rx, ctx, res);
    }

    if (rx->nodes[id].sources.len == 0
        && (parent_owner != BQS_RX_NONE
            || (rx->nodes[id].owned.len == 0 && rx->nodes[id].cleanups.len == 0 && rx->nodes[id].owned_nodes.len == 0))) {
        /* Detach `id` from parent_owner FIRST while it is still at the tail (O(1)), then move any children. */
        if (parent_owner != BQS_RX_NONE && parent_owner < rx->nodes_len && rx->nodes[parent_owner].life == BQS_RX_LIFE_LIVE) {
            bqs_u32_swap_remove(&rx->nodes[parent_owner].owned, id);
            rx->nodes[id].owner = BQS_RX_NONE;

            if (rx->nodes[id].owned.len > 0) {
                BqsU32Vec moved_owned = rx->nodes[id].owned;
                rx->nodes[id].owned.data = NULL;
                rx->nodes[id].owned.len = 0;
                rx->nodes[id].owned.cap = 0;
                for (uint32_t i = 0; i < moved_owned.len; i++) {
                    uint32_t cid = moved_owned.data[i];
                    if (cid != BQS_RX_NONE && cid < rx->nodes_len && rx->nodes[cid].owner == id) {
                        rx->nodes[cid].owner = parent_owner;
                        bqs_u32_push(&rx->nodes[parent_owner].owned, cid);
                    }
                }
                bqs_u32_free(&moved_owned);
            }
            if (rx->nodes[id].cleanups.len > 0) {
                BqsValVec moved_cleanups = rx->nodes[id].cleanups;
                rx->nodes[id].cleanups.data = NULL;
                rx->nodes[id].cleanups.len = 0;
                rx->nodes[id].cleanups.cap = 0;
                for (uint32_t i = 0; i < moved_cleanups.len; i++) {
                    bqs_val_push(&rx->nodes[parent_owner].cleanups, moved_cleanups.data[i]);
                }
                free(moved_cleanups.data);
            }
            if (rx->nodes[id].owned_nodes.len > 0) {
                BqsValVec moved_nodes = rx->nodes[id].owned_nodes;
                rx->nodes[id].owned_nodes.data = NULL;
                rx->nodes[id].owned_nodes.len = 0;
                rx->nodes[id].owned_nodes.cap = 0;
                for (uint32_t i = 0; i < moved_nodes.len; i++) {
                    bqs_val_push(&rx->nodes[parent_owner].owned_nodes, moved_nodes.data[i]);
                }
                free(moved_nodes.data);
            }
        }
        bqs_rx_dispose_node(rx, ctx, id, false, NULL);
        rx->last_probe_static = true;
        return bqs_rx_finish(rx, ctx, res);
    }

    rx->probe_stack[rx->probe_sp].id = id;
    rx->probe_stack[rx->probe_sp].gen = expected_gen;
    rx->probe_sp++;
    rx->last_probe_static = false;
    return res;
}

static JSValue bqs_rx_js_probe_finish(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || rx->probe_sp == 0u) return JS_UNDEFINED;
    rx->probe_sp--;
    uint32_t id = rx->probe_stack[rx->probe_sp].id;
    uint32_t expected_gen = rx->probe_stack[rx->probe_sp].gen;
    if (id >= rx->nodes_len || rx->nodes[id].gen != expected_gen || rx->nodes[id].life != BQS_RX_LIFE_LIVE) {
        return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
    }
    if (argc >= 1 && JS_IsFunction(ctx, argv[0])) {
        rx->nodes[id].fn = JS_DupValue(ctx, argv[0]);
        rx->nodes[id].zero_arg = true;
        if (rx->nodes[id].state != BQS_RX_STATE_CLEAN) {
            bqs_rx_update_computation(rx, ctx, id);
        }
    } else {
        bqs_rx_dispose_node(rx, ctx, id, true, NULL);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_js_bind_prop(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 4) return JS_UNDEFINED;
    return bqs_rx_create_bind_impl(ctx, argv[0], argv[1], argv[2], argv[3], BQS_RX_BIND_PROP);
}

static JSValue bqs_rx_js_bind_class(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 3) return JS_UNDEFINED;
    return bqs_rx_create_bind_impl(ctx, argv[0], JS_UNDEFINED, argv[1], argv[2], BQS_RX_BIND_CLASS);
}

static JSValue bqs_rx_js_bind_style(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    if (argc < 4) return JS_UNDEFINED;
    return bqs_rx_create_bind_impl(ctx, argv[0], argv[1], argv[2], argv[3], BQS_RX_BIND_STYLE);
}

static JSValue bqs_rx_js_effect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return bqs_rx_create_effect_impl(ctx, argc, argv, BQS_RX_KIND_USER_EFFECT);
}

static JSValue bqs_rx_js_render_effect(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    return bqs_rx_create_effect_impl(ctx, argc, argv, BQS_RX_KIND_RENDER_EFFECT);
}

static JSValue bqs_rx_js_batch(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    rx->batch_depth++;
    JSValue ret = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
    rx->batch_depth--;
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
        bqs_rx_complete_updates(rx, ctx);
    }
    if (JS_IsException(ret)) return ret;
    return bqs_rx_finish(rx, ctx, ret);
}

static JSValue bqs_rx_js_untrack(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    uint32_t prev = rx->current_observer;
    rx->current_observer = BQS_RX_NONE;
    JSValue ret = JS_Call(ctx, argv[0], JS_UNDEFINED, argc > 1 ? argc - 1 : 0, argc > 1 ? argv + 1 : NULL);
    rx->current_observer = prev;
    return ret;
}

static JSValue bqs_rx_js_on_cleanup(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    uint32_t own = rx->current_owner;
    if (own != BQS_RX_NONE && own < rx->nodes_len && rx->nodes[own].life == BQS_RX_LIFE_LIVE) {
        bqs_val_push(&rx->nodes[own].cleanups, JS_DupValue(ctx, argv[0]));
    }
    return JS_UNDEFINED;
}

static JSValue bqs_rx_root_dispose_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv, int magic, JSValue *data) {
    (void)this_val; (void)argc; (void)argv; (void)magic;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    uint32_t id = 0, gen = 0;
    JS_ToUint32(ctx, &id, data[0]);
    JS_ToUint32(ctx, &gen, data[1]);
    if (!bqs_rx_is_live_gen(rx, id, gen)) return JS_UNDEFINED;
    bqs_rx_dispose_node(rx, ctx, id, false, NULL);
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_js_create_root(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    uint32_t id = bqs_rx_alloc_node(rx, BQS_RX_KIND_OWNER);
    if (id == BQS_RX_NONE) return JS_ThrowOutOfMemory(ctx);
    uint32_t gen = rx->nodes[id].gen;

    JSValue ddata[2] = { JS_NewUint32(ctx, id), JS_NewUint32(ctx, gen) };
    JSValue dispose_fn = JS_NewCFunctionData(ctx, bqs_rx_root_dispose_fn, 0, 0, 2, ddata);
    JS_FreeValue(ctx, ddata[0]);
    JS_FreeValue(ctx, ddata[1]);
    if (JS_IsException(dispose_fn)) {
        bqs_rx_recycle_slot(rx, id);
        return dispose_fn;
    }

    uint32_t prev_own = rx->current_owner;
    uint32_t prev_obs = rx->current_observer;
    uint32_t prev_root = rx->current_root;
    rx->current_owner = id;
    rx->current_observer = BQS_RX_NONE;
    rx->current_root = id;

    JSValue ret = JS_Call(ctx, argv[0], JS_UNDEFINED, 1, &dispose_fn);

    rx->current_owner = prev_own;
    rx->current_observer = prev_obs;
    rx->current_root = prev_root;
    JS_FreeValue(ctx, dispose_fn);
    return ret;
}

static JSValue bqs_rx_js_get_owner(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    return JS_NewUint32(ctx, rx ? rx->current_owner : 0u);
}

static JSValue bqs_rx_js_run_with_owner(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_UNDEFINED;
    uint32_t own = 0;
    JS_ToUint32(ctx, &own, argv[0]);
    uint32_t prev_own = rx->current_owner;
    uint32_t prev_obs = rx->current_observer;
    rx->current_owner = own;
    rx->current_observer = BQS_RX_NONE;
    JSValue ret = JS_Call(ctx, argv[1], JS_UNDEFINED, 0, NULL);
    rx->current_owner = prev_own;
    rx->current_observer = prev_obs;
    return ret;
}

/* Context helpers */
static JSValue bqs_rx_js_provide_context(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 2) return JS_FALSE;
    uint32_t key = 0;
    JS_ToUint32(ctx, &key, argv[0]);
    uint32_t own = rx->current_owner;
    if (own != BQS_RX_NONE && own < rx->nodes_len && rx->nodes[own].life == BQS_RX_LIFE_LIVE) {
        BqsRxCtxFrame *old_f = rx->nodes[own].ctx_frame;
        BqsRxCtxFrame *new_f = bqs_rx_ctx_push(old_f, ctx, key, argv[1]);
        rx->nodes[own].ctx_frame = new_f;
        if (new_f != old_f) bqs_rx_ctx_release(old_f, rx->rt);
        return JS_TRUE;
    }
    return JS_FALSE;
}

static JSValue bqs_rx_js_push_ctx(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 2) return JS_UNDEFINED;
    uint32_t key = 0;
    JS_ToUint32(ctx, &key, argv[0]);
    if (rx->ctx_stack.len == rx->ctx_stack.cap) {
        uint32_t nc = rx->ctx_stack.cap ? rx->ctx_stack.cap * 2u : 8u;
        BqsCtxEntry *np = (BqsCtxEntry *)realloc(rx->ctx_stack.data, (size_t)nc * sizeof(BqsCtxEntry));
        if (!np) return JS_ThrowOutOfMemory(ctx);
        rx->ctx_stack.data = np;
        rx->ctx_stack.cap = nc;
    }
    rx->ctx_stack.data[rx->ctx_stack.len].key = key;
    rx->ctx_stack.data[rx->ctx_stack.len].val = JS_DupValue(ctx, argv[1]);
    rx->ctx_stack.len++;
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_pop_ctx(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || rx->ctx_stack.len == 0) return JS_UNDEFINED;
    rx->ctx_stack.len--;
    JS_FreeValue(ctx, rx->ctx_stack.data[rx->ctx_stack.len].val);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_lookup_context(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_UNDEFINED;
    uint32_t key = 0;
    JS_ToUint32(ctx, &key, argv[0]);
    /* 1. Check synchronous Provider stack top-down. */
    for (uint32_t i = rx->ctx_stack.len; i > 0; i--) {
        if (rx->ctx_stack.data[i - 1u].key == key) {
            return JS_DupValue(ctx, rx->ctx_stack.data[i - 1u].val);
        }
    }
    /* 2. Walk lexical context chain upward (survives createRoot boundaries!). */
    uint32_t cur = rx->current_owner;
    if (cur != BQS_RX_NONE && cur < rx->nodes_len && rx->nodes[cur].life != BQS_RX_LIFE_FREE) {
        BqsRxCtxFrame *f = rx->nodes[cur].ctx_frame;
        uint32_t depth = 0;
        while (f && depth < 1024u) {
            depth++;
            if (f->key == key) {
                return JS_DupValue(ctx, f->val);
            }
            f = f->parent;
        }
    }
    return argc >= 2 ? JS_DupValue(ctx, argv[1]) : JS_UNDEFINED;
}

void bqs_rx_track_node_c(BqsRxGraph *rx, JSContext *ctx, JSValueConst node) {
    if (!rx || !JS_IsObject(node)) return;
    if (rx->current_root != BQS_RX_NONE) {
        JS_SetProperty(ctx, node, rx->atom_owner_root, JS_NewUint32(ctx, rx->current_root));
    }
    uint32_t own = rx->current_owner;
    if (own != BQS_RX_NONE && own < rx->nodes_len && rx->nodes[own].life == BQS_RX_LIFE_LIVE) {
        bqs_val_push(&rx->nodes[own].owned_nodes, JS_DupValue(ctx, node));
    }
}

bool bqs_rx_is_busy_c(BqsRxGraph *rx) {
    return rx && (rx->batch_depth > 0 || rx->handler_depth > 0 || rx->running_depth > 0 || rx->in_updates);
}

static JSValue bqs_rx_js_track_node(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_UNDEFINED;
    bqs_rx_track_node_c(rx, ctx, argv[0]);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_is_live(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_FALSE;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    bool live = (id != BQS_RX_NONE && id < rx->nodes_len && rx->nodes[id].life == BQS_RX_LIFE_LIVE);
    return JS_NewBool(ctx, live);
}

static JSValue bqs_rx_js_is_live_root(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_FALSE;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    bool live = (id != BQS_RX_NONE && id < rx->nodes_len
                 && rx->nodes[id].life == BQS_RX_LIFE_LIVE
                 && rx->nodes[id].kind == BQS_RX_KIND_OWNER);
    return JS_NewBool(ctx, live);
}

static JSValue bqs_rx_js_dispose_root(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_NULL;
    uint32_t id = 0;
    JS_ToUint32(ctx, &id, argv[0]);
    BqsU32Vec slots = { 0 };
    if (id != BQS_RX_NONE && id < rx->nodes_len && rx->nodes[id].life == BQS_RX_LIFE_LIVE) {
        bqs_rx_dispose_node(rx, ctx, id, true, &slots);
    }
    JSValue out = JS_NewObject(ctx);
    JSValue c_arr = JS_NewArray(ctx);
    JSValue s_arr = JS_NewArray(ctx);
    for (uint32_t i = 0; i < slots.len; i++) {
        JS_SetPropertyUint32(ctx, s_arr, i, JS_NewUint32(ctx, slots.data[i]));
    }
    bqs_u32_free(&slots);
    JS_DefinePropertyValueStr(ctx, out, "cleanups", c_arr, JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, out, "slots", s_arr, JS_PROP_C_W_E);
    return bqs_rx_finish(rx, ctx, out);
}

static JSValue bqs_rx_js_take_cleanups(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    return JS_NULL;
}

static JSValue bqs_rx_js_set_hooks(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    JSValue f = JS_GetPropertyStr(ctx, argv[0], "onFlush");
    if (JS_IsFunction(ctx, f)) {
        JS_FreeValue(ctx, rx->on_flush);
        rx->on_flush = f;
    } else {
        JS_FreeValue(ctx, f);
    }
    JSValue r = JS_GetPropertyStr(ctx, argv[0], "onReleaseNode");
    if (JS_IsFunction(ctx, r)) {
        JS_FreeValue(ctx, rx->on_release_node);
        rx->on_release_node = r;
    } else {
        JS_FreeValue(ctx, r);
    }
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_push_boundary(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    bqs_val_push(&rx->boundary_stack, JS_DupValue(ctx, argv[0]));
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_pop_boundary(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || rx->boundary_stack.len == 0) return JS_UNDEFINED;
    JSValue v = rx->boundary_stack.data[--rx->boundary_stack.len];
    JS_FreeValue(ctx, v);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_current_boundary(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || rx->boundary_stack.len == 0) return JS_NULL;
    return JS_DupValue(ctx, rx->boundary_stack.data[rx->boundary_stack.len - 1u]);
}

static JSValue bqs_rx_js_push_loading(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsObject(argv[0])) return JS_UNDEFINED;
    bqs_val_push(&rx->loading_stack, JS_DupValue(ctx, argv[0]));
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_pop_loading(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || rx->loading_stack.len == 0) return JS_UNDEFINED;
    JSValue v = rx->loading_stack.data[--rx->loading_stack.len];
    JS_FreeValue(ctx, v);
    return JS_UNDEFINED;
}

static JSValue bqs_rx_js_is_busy(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    return JS_NewBool(ctx, bqs_rx_is_busy_c(rx));
}

static JSValue bqs_rx_js_batch_depth(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    return JS_NewUint32(ctx, rx ? (rx->batch_depth + rx->handler_depth) : 0u);
}

static JSValue bqs_rx_js_flush(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    if (!rx->in_updates) {
        bqs_rx_complete_updates(rx, ctx);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_end_handler_batch_cb(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx) return JS_UNDEFINED;
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
        bqs_rx_complete_updates(rx, ctx);
    }
    return bqs_rx_finish(rx, ctx, JS_UNDEFINED);
}

static JSValue bqs_rx_js_call_listener(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    /* callListener(fn, ...args) — wraps handler in handler_batch + 4-queued trampoline. */
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
    rx->handler_depth++;
    JSValue ret = JS_Call(ctx, argv[0], JS_UNDEFINED, argc - 1, argc > 1 ? argv + 1 : NULL);
    rx->handler_depth--;
    if (JS_IsException(ret)) {
        if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
            bqs_rx_complete_updates(rx, ctx);
        }
        return ret;
    }
    if (rx->batch_depth == 0 && rx->handler_depth == 0 && !rx->in_updates) {
        uint32_t queued = rx->updates.len + rx->effects.len;
        if (queued >= BQS_RX_TRAMPOLINE_MIN && JS_IsFunction(ctx, rx->trampoline_fn)) {
            JSValue tr = JS_Call(ctx, rx->trampoline_fn, JS_UNDEFINED, 1, &rx->end_batch_fn);
            if (JS_IsException(tr)) {
                JS_FreeValue(ctx, ret);
                return tr;
            }
            JS_FreeValue(ctx, tr);
        } else if (queued > 0) {
            bqs_rx_complete_updates(rx, ctx);
        }
    }
    return bqs_rx_finish(rx, ctx, ret);
}

static JSValue bqs_rx_js_stats(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val; (void)argc; (void)argv;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    JSValue o = JS_NewObject(ctx);
    uint32_t total = (rx && rx->nodes_len > 0) ? (rx->nodes_len - 1u) : 0u;
    uint32_t live = rx ? rx->live_count : 0u;
    uint32_t free_n = rx ? rx->free_list.len : 0u;
    JS_DefinePropertyValueStr(ctx, o, "live", JS_NewUint32(ctx, live), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, o, "total", JS_NewUint32(ctx, total), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, o, "free", JS_NewUint32(ctx, free_n), JS_PROP_C_W_E);
    return o;
}

static JSValue bqs_rx_js_is_accessor(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsRxGraph *rx = bqs_rx_of_ctx(ctx);
    if (!rx || argc < 1) return JS_FALSE;
    JSClassID cid = JS_GetClassID(argv[0]);
    bool ok = (cid == rx->cls_signal || cid == rx->cls_memo || cid == rx->cls_resource);
    return JS_NewBool(ctx, ok);
}

/* ---------- Install & Teardown ---------- */

extern void bqs_app_vm_set_rx(struct BqsAppVm *vm, BqsRxGraph *rx);

bool bqs_rx_install(struct BqsAppVm *vm, JSRuntime *rt, JSContext *ctx) {
    BqsRxGraph *rx = (BqsRxGraph *)calloc(1, sizeof(BqsRxGraph));
    if (!rx) return false;
    rx->rt = rt;
    rx->ctx = ctx;
    rx->next_ctx_key = 1u;
    rx->pending_error = JS_UNDEFINED;
    rx->on_flush = JS_UNDEFINED;
    rx->on_release_node = JS_UNDEFINED;
    rx->trampoline_fn = JS_UNDEFINED;
    rx->end_batch_fn = JS_UNDEFINED;

    /* Reserve slot 0 as BQS_RX_NONE sentinel. */
    rx->nodes_cap = 64u;
    rx->nodes = (BqsRxNode *)calloc(rx->nodes_cap, sizeof(BqsRxNode));
    if (!rx->nodes) {
        free(rx);
        return false;
    }
    rx->nodes_len = 1u;

    /* Cache hot atoms. */
    rx->atom_equals = JS_NewAtom(ctx, "equals");
    rx->atom_length = JS_NewAtom(ctx, "length");
    rx->atom_then = JS_NewAtom(ctx, "then");
    rx->atom_abort = JS_NewAtom(ctx, "abort");
    rx->atom_inc = JS_NewAtom(ctx, "inc");
    rx->atom_dec = JS_NewAtom(ctx, "dec");
    rx->atom_owner_root = JS_NewAtom(ctx, "__ownerRoot");
    rx->atom_abort_controller = JS_NewAtom(ctx, "AbortController");
    rx->atom_signal = JS_NewAtom(ctx, "signal");
    rx->atom_released = JS_NewAtom(ctx, "__released");
    rx->atom_node_id = JS_NewAtom(ctx, "__nodeId");
    rx->atom_last_class_fast = JS_NewAtom(ctx, "__lastClassFast");
    rx->atom_last_props = JS_NewAtom(ctx, "__lastProps");
    rx->atom_last_prop_json = JS_NewAtom(ctx, "__lastPropJson");
    rx->atom_last_style_hash = JS_NewAtom(ctx, "__lastStyleHash");
    rx->atom_last_style_obj = JS_NewAtom(ctx, "__lastStyleObj");
    rx->atom_last_plain_style = JS_NewAtom(ctx, "__lastPlainStyle");
    rx->atom_last_style_json_val = JS_NewAtom(ctx, "__lastStyleJsonVal");
    rx->atom_last_ty = JS_NewAtom(ctx, "__lastTy");
    rx->atom_has_style_anim = JS_NewAtom(ctx, "__hasStyleAnim");
    rx->atom_has_drag_value = JS_NewAtom(ctx, "__hasDragValue");
    rx->atom_user_cursor = JS_NewAtom(ctx, "__userCursor");
    rx->atom_style_pointer_events = JS_NewAtom(ctx, "__stylePointerEvents");
    rx->atom_class = JS_NewAtom(ctx, "class");

    /* Register 4 callable JSClassDefs inheriting Function.prototype! */
    JSValue fn_proto = JS_GetFunctionProto(ctx);

    /* 1. Signal */
    JS_NewClassID(rt, &rx->cls_signal);
    JSClassDef sig_def;
    memset(&sig_def, 0, sizeof(sig_def));
    sig_def.class_name = "Signal";
    sig_def.call = bqs_rx_signal_call;
    sig_def.gc_mark = bqs_rx_gc_mark;
    sig_def.finalizer = bqs_rx_finalize;
    if (JS_NewClass(rt, rx->cls_signal, &sig_def) < 0) goto fail;

    JSValue sig_proto = JS_NewObjectProto(ctx, fn_proto);
    {
        JSAtom a_set = JS_NewAtom(ctx, "set");
        JSAtom a_upd = JS_NewAtom(ctx, "update");
        JSAtom a_peek = JS_NewAtom(ctx, "peek");
        JSAtom a_rxid = JS_NewAtom(ctx, "__rxId");
        JSValue g_set = JS_NewCFunction2(ctx, (JSCFunction *)bqs_rx_signal_bound_getter, "get set", 0, JS_CFUNC_generic_magic, 0);
        JSValue g_upd = JS_NewCFunction2(ctx, (JSCFunction *)bqs_rx_signal_bound_getter, "get update", 0, JS_CFUNC_generic_magic, 1);
        JSValue g_peek = JS_NewCFunction2(ctx, (JSCFunction *)bqs_rx_signal_bound_getter, "get peek", 0, JS_CFUNC_generic_magic, 2);
        JSValue g_rxid = JS_NewCFunction(ctx, bqs_rx_node_rxid_getter, "get __rxId", 0);
        JS_DefinePropertyGetSet(ctx, sig_proto, a_set, g_set, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_DefinePropertyGetSet(ctx, sig_proto, a_upd, g_upd, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_DefinePropertyGetSet(ctx, sig_proto, a_peek, g_peek, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_DefinePropertyGetSet(ctx, sig_proto, a_rxid, g_rxid, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a_set);
        JS_FreeAtom(ctx, a_upd);
        JS_FreeAtom(ctx, a_peek);
        JS_FreeAtom(ctx, a_rxid);
    }
    JS_SetClassProto(ctx, rx->cls_signal, sig_proto);

    /* 2. SignalSetter */
    JS_NewClassID(rt, &rx->cls_setter);
    JSClassDef setter_def;
    memset(&setter_def, 0, sizeof(setter_def));
    setter_def.class_name = "SignalSetter";
    setter_def.call = bqs_rx_setter_call;
    setter_def.finalizer = bqs_rx_finalize;
    if (JS_NewClass(rt, rx->cls_setter, &setter_def) < 0) goto fail;
    JS_SetClassProto(ctx, rx->cls_setter, JS_DupValue(ctx, fn_proto));

    /* 3. Memo */
    JS_NewClassID(rt, &rx->cls_memo);
    JSClassDef memo_def;
    memset(&memo_def, 0, sizeof(memo_def));
    memo_def.class_name = "Memo";
    memo_def.call = bqs_rx_signal_call;
    memo_def.gc_mark = bqs_rx_gc_mark;
    memo_def.finalizer = bqs_rx_finalize;
    if (JS_NewClass(rt, rx->cls_memo, &memo_def) < 0) goto fail;

    JSValue memo_proto = JS_NewObjectProto(ctx, fn_proto);
    JS_DefinePropertyValueStr(ctx, memo_proto, "peek", JS_NewCFunction(ctx, bqs_rx_signal_peek_method, "peek", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, memo_proto, "state", JS_NewCFunction(ctx, bqs_rx_memo_state, "state", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, memo_proto, "loading", JS_NewCFunction(ctx, bqs_rx_memo_loading, "loading", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, memo_proto, "error", JS_NewCFunction(ctx, bqs_rx_memo_error, "error", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, memo_proto, "latest", JS_NewCFunction(ctx, bqs_rx_memo_latest, "latest", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    {
        JSAtom a_rxid = JS_NewAtom(ctx, "__rxId");
        JS_DefinePropertyGetSet(ctx, memo_proto, a_rxid, JS_NewCFunction(ctx, bqs_rx_node_rxid_getter, "get __rxId", 0), JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a_rxid);
    }
    JS_SetClassProto(ctx, rx->cls_memo, memo_proto);

    /* 4. Resource */
    JS_NewClassID(rt, &rx->cls_resource);
    JSClassDef res_def;
    memset(&res_def, 0, sizeof(res_def));
    res_def.class_name = "Resource";
    res_def.call = bqs_rx_resource_call;
    res_def.gc_mark = bqs_rx_resource_gc_mark;
    res_def.finalizer = bqs_rx_resource_finalize;
    if (JS_NewClass(rt, rx->cls_resource, &res_def) < 0) goto fail;

    JSValue res_proto = JS_NewObjectProto(ctx, fn_proto);
    JS_DefinePropertyValueStr(ctx, res_proto, "peek", JS_NewCFunction(ctx, bqs_rx_resource_peek, "peek", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, res_proto, "state", JS_NewCFunction(ctx, bqs_rx_resource_state, "state", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, res_proto, "loading", JS_NewCFunction(ctx, bqs_rx_resource_loading, "loading", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, res_proto, "error", JS_NewCFunction(ctx, bqs_rx_resource_error, "error", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_DefinePropertyValueStr(ctx, res_proto, "latest", JS_NewCFunction(ctx, bqs_rx_resource_latest, "latest", 0), JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    {
        JSAtom a_rxid = JS_NewAtom(ctx, "__rxId");
        JS_DefinePropertyGetSet(ctx, res_proto, a_rxid, JS_NewCFunction(ctx, bqs_rx_node_rxid_getter, "get __rxId", 0), JS_UNDEFINED, JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, a_rxid);
    }
    JS_SetClassProto(ctx, rx->cls_resource, res_proto);

    JS_FreeValue(ctx, fn_proto);

    /* Cached listener trampoline `(function(end){end()})` for nested reactive listener flushing. */
    const char *tramp_src = "(function(end){end()})";
    rx->trampoline_fn = JS_Eval(ctx, tramp_src, strlen(tramp_src), "<bqs-rx-tramp>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(rx->trampoline_fn)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        rx->trampoline_fn = JS_UNDEFINED;
    }
    rx->end_batch_fn = JS_NewCFunction(ctx, bqs_rx_end_handler_batch_cb, "__bqs_rx_end_batch", 0);

    /* Install `globalThis.__bjs_rx`. */
    JSValue api = JS_NewObject(ctx);
    JS_DefinePropertyValueStr(ctx, api, "signal", JS_NewCFunction(ctx, bqs_rx_js_signal, "signal", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createSignal", JS_NewCFunction(ctx, bqs_rx_js_create_signal, "createSignal", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "computed", JS_NewCFunction(ctx, bqs_rx_js_computed, "computed", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "linkedSignal", JS_NewCFunction(ctx, bqs_rx_js_linked_signal, "linkedSignal", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "effect", JS_NewCFunction(ctx, bqs_rx_js_effect, "effect", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "renderEffect", JS_NewCFunction(ctx, bqs_rx_js_render_effect, "renderEffect", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "bindProp", JS_NewCFunction(ctx, bqs_rx_js_bind_prop, "bindProp", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "bindClass", JS_NewCFunction(ctx, bqs_rx_js_bind_class, "bindClass", 3), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "bindStyle", JS_NewCFunction(ctx, bqs_rx_js_bind_style, "bindStyle", 4), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "probeCall", JS_NewCFunction(ctx, bqs_rx_js_probe_call, "probeCall", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "wasProbeStatic", JS_NewCFunction(ctx, bqs_rx_js_was_probe_static, "wasProbeStatic", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "probeStart", JS_NewCFunction(ctx, bqs_rx_js_probe_start, "probeStart", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "probeFinish", JS_NewCFunction(ctx, bqs_rx_js_probe_finish, "probeFinish", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "batch", JS_NewCFunction(ctx, bqs_rx_js_batch, "batch", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "untrack", JS_NewCFunction(ctx, bqs_rx_js_untrack, "untrack", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "onCleanup", JS_NewCFunction(ctx, bqs_rx_js_on_cleanup, "onCleanup", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "createRoot", JS_NewCFunction(ctx, bqs_rx_js_create_root, "createRoot", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "getOwner", JS_NewCFunction(ctx, bqs_rx_js_get_owner, "getOwner", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "runWithOwner", JS_NewCFunction(ctx, bqs_rx_js_run_with_owner, "runWithOwner", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "provideContext", JS_NewCFunction(ctx, bqs_rx_js_provide_context, "provideContext", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "pushCtx", JS_NewCFunction(ctx, bqs_rx_js_push_ctx, "pushCtx", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "popCtx", JS_NewCFunction(ctx, bqs_rx_js_pop_ctx, "popCtx", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "lookupContext", JS_NewCFunction(ctx, bqs_rx_js_lookup_context, "lookupContext", 2), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "trackNode", JS_NewCFunction(ctx, bqs_rx_js_track_node, "trackNode", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "isLive", JS_NewCFunction(ctx, bqs_rx_js_is_live, "isLive", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "isLiveRoot", JS_NewCFunction(ctx, bqs_rx_js_is_live_root, "isLiveRoot", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "currentOwner", JS_NewCFunction(ctx, bqs_rx_js_get_owner, "currentOwner", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "disposeRoot", JS_NewCFunction(ctx, bqs_rx_js_dispose_root, "disposeRoot", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "takeCleanups", JS_NewCFunction(ctx, bqs_rx_js_take_cleanups, "takeCleanups", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "setHooks", JS_NewCFunction(ctx, bqs_rx_js_set_hooks, "setHooks", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "pushBoundary", JS_NewCFunction(ctx, bqs_rx_js_push_boundary, "pushBoundary", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "popBoundary", JS_NewCFunction(ctx, bqs_rx_js_pop_boundary, "popBoundary", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "currentBoundary", JS_NewCFunction(ctx, bqs_rx_js_current_boundary, "currentBoundary", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "pushLoading", JS_NewCFunction(ctx, bqs_rx_js_push_loading, "pushLoading", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "popLoading", JS_NewCFunction(ctx, bqs_rx_js_pop_loading, "popLoading", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "isBusy", JS_NewCFunction(ctx, bqs_rx_js_is_busy, "isBusy", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "batchDepth", JS_NewCFunction(ctx, bqs_rx_js_batch_depth, "batchDepth", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "flush", JS_NewCFunction(ctx, bqs_rx_js_flush, "flush", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "callListener", JS_NewCFunction(ctx, bqs_rx_js_call_listener, "callListener", 1), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "stats", JS_NewCFunction(ctx, bqs_rx_js_stats, "stats", 0), JS_PROP_C_W_E);
    JS_DefinePropertyValueStr(ctx, api, "isAccessor", JS_NewCFunction(ctx, bqs_rx_js_is_accessor, "isAccessor", 1), JS_PROP_C_W_E);

    JSValue global = JS_GetGlobalObject(ctx);
    JS_DefinePropertyValueStr(ctx, global, "__bjs_rx", api, JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_FreeValue(ctx, global);

    bqs_app_vm_set_rx(vm, rx);
    return true;

fail:
    JS_FreeValue(ctx, fn_proto);
    bqs_rx_free_all(rx, rt);
    return false;
}

void bqs_rx_free_all(BqsRxGraph *rx, JSRuntime *rt) {
    if (!rx) return;
    if (rx->nodes) {
        for (uint32_t i = 0; i < rx->nodes_len; i++) {
            BqsRxNode *n = &rx->nodes[i];
            if (n->life != BQS_RX_LIFE_FREE && rt) {
                JS_FreeValueRT(rt, n->value);
                JS_FreeValueRT(rt, n->fn);
                JS_FreeValueRT(rt, n->custom_eq);
                JS_FreeValueRT(rt, n->boundary);
                JS_FreeValueRT(rt, n->bind_node);
                JS_FreeValueRT(rt, n->bind_name);
                JS_FreeValueRT(rt, n->bind_apply);
            }
            bqs_u32_free(&n->sources);
            bqs_u32_free(&n->observers);
            bqs_u32_free(&n->owned);
            bqs_val_free(&n->cleanups, rt);
            bqs_val_free(&n->owned_nodes, rt);
            bqs_rx_ctx_release(n->ctx_frame, rt);
            bqs_rx_ctx_release(n->inherited_ctx, rt);
            n->ctx_frame = NULL;
            n->inherited_ctx = NULL;
        }
        free(rx->nodes);
    }
    bqs_u32_free(&rx->free_list);
    bqs_u32_free(&rx->updates);
    bqs_u32_free(&rx->effects);
    bqs_val_free(&rx->boundary_stack, rt);
    bqs_val_free(&rx->loading_stack, rt);
    bqs_ctx_free(&rx->ctx_stack, rt);

    if (rt) {
        JS_FreeValueRT(rt, rx->pending_error);
        JS_FreeValueRT(rt, rx->on_flush);
        JS_FreeValueRT(rt, rx->on_release_node);
        JS_FreeValueRT(rt, rx->trampoline_fn);
        JS_FreeValueRT(rt, rx->end_batch_fn);
        JS_FreeAtomRT(rt, rx->atom_equals);
        JS_FreeAtomRT(rt, rx->atom_length);
        JS_FreeAtomRT(rt, rx->atom_then);
        JS_FreeAtomRT(rt, rx->atom_abort);
        JS_FreeAtomRT(rt, rx->atom_inc);
        JS_FreeAtomRT(rt, rx->atom_dec);
        JS_FreeAtomRT(rt, rx->atom_owner_root);
        JS_FreeAtomRT(rt, rx->atom_abort_controller);
        JS_FreeAtomRT(rt, rx->atom_signal);
        JS_FreeAtomRT(rt, rx->atom_released);
        JS_FreeAtomRT(rt, rx->atom_node_id);
        JS_FreeAtomRT(rt, rx->atom_last_class_fast);
        JS_FreeAtomRT(rt, rx->atom_last_props);
        JS_FreeAtomRT(rt, rx->atom_last_prop_json);
        JS_FreeAtomRT(rt, rx->atom_last_style_hash);
        JS_FreeAtomRT(rt, rx->atom_last_style_obj);
        JS_FreeAtomRT(rt, rx->atom_last_plain_style);
        JS_FreeAtomRT(rt, rx->atom_last_style_json_val);
        JS_FreeAtomRT(rt, rx->atom_last_ty);
        JS_FreeAtomRT(rt, rx->atom_has_style_anim);
        JS_FreeAtomRT(rt, rx->atom_has_drag_value);
        JS_FreeAtomRT(rt, rx->atom_user_cursor);
        JS_FreeAtomRT(rt, rx->atom_style_pointer_events);
        JS_FreeAtomRT(rt, rx->atom_class);
    }
    free(rx);
}
