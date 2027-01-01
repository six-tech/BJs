/*
 * Tier 2 pure-C23 async application host over vendored QuickJS-NG v0.18.0
 * for Blood's bquickjs package (zero Rust, JIT OFF, zero LLRT).
 *
 * Provides:
 * - Counting allocator with sticky atomic oom_latch (JS try/catch cannot survive OOM)
 * - Thread-CPU-time execution budget + atomic stop interrupt handler
 * - Same-thread coroutine trampoline (Windows Fiber with FIBER_FLAG_FLOAT_SWITCH
 *   and >= 8 MiB stack reserve; POSIX ping-pong pthread with immediate-return EXIT)
 * - Configurable intrinsics (Promise, Date, Proxy, BigInt, WeakRef, DOMException, AToB)
 * - Microtask job drain + HostPromiseRejectionTracker with same-turn suppression
 * - Opaque native classes (finalizer, C-side gc_mark via JS_MarkValue, callable call)
 * - Weak wrapper identity cache (a.x === a.x) & finalized queue + is_finalizing guard
 * - Fast generational JsValId handles, WTF-8 lone-surrogate sanitization to U+FFFD
 * - Zero-copy ArrayBuffer / Uint8Array / TypedArray / DataView & packed op-buffer
 * - Versioned bytecode precompilation (Strip.{Nothing,Source,All} + dynamic-import
 *   debug preservation), chunk loading, and HMR module cache invalidation
 */

#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <malloc.h>
#else
#include <pthread.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#if defined(__aarch64__) || defined(__x86_64__)
#define BQS_USE_POSIX_CORO 1
#endif
#endif

#include <limits.h>
#include <math.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bquickjs_tier2.h"
#include "bquickjs_rx.h"
#include "bquickjs_ops.h"
#include "vendor/quickjs.h"

#if defined(_MSC_VER) && !defined(__clang__)
#define BQS_THREAD_LOCAL __declspec(thread)
#else
#define BQS_THREAD_LOCAL _Thread_local
#endif

#define BQS_APP_FIBER_RESERVE_MIN (8u * 1024u * 1024u)
#define BQS_APP_FIBER_STACK_PAD   (2u * 1024u * 1024u)
#define BQS_APP_FIBER_COMMIT      (256u * 1024u)
#define BQS_APP_SETUP_STACK_MIN   (512u * 1024u)
#define BQS_APP_STACK_HEADROOM    (1u * 1024u * 1024u)

#define BQS_APP_BYTECODE_MAGIC    "BQBC"
#define BQS_APP_BYTECODE_VERSION  "quickjs-ng-0.18.0+d7215b0/bc29/le"

/* Inline tagged int32 JsValId: avoids BqsAppValSlot alloc/free and coroutine swaps. */
#define BQS_APP_VAL_INT32_TAG     (1ULL << 63)
#define BQS_APP_IS_I32_VAL(id)    (((id) & BQS_APP_VAL_INT32_TAG) != 0ULL)
#define BQS_APP_MAKE_I32_VAL(v)   (BQS_APP_VAL_INT32_TAG | (uint64_t)(uint32_t)(v))
#define BQS_APP_GET_I32_VAL(id)   ((int32_t)(uint32_t)((id) & 0xFFFFFFFFULL))

/* Worker loop opcodes */
enum {
    BQS_APP_OP_NONE = 0,
    BQS_APP_OP_SETUP,
    BQS_APP_OP_EXIT,
    BQS_APP_OP_RESUME,
    BQS_APP_OP_RUN_GC,
    BQS_APP_OP_DRAIN_MICROTASKS,
    BQS_APP_OP_DRAIN_REJECTIONS,
    BQS_APP_OP_REGISTER_CLASS,
    BQS_APP_OP_NEW_NATIVE_OBJ,
    BQS_APP_OP_WRAP_NATIVE_OBJ,
    BQS_APP_OP_GET_NATIVE_HOST_ID,
    BQS_APP_OP_SET_GC_REFS,
    BQS_APP_OP_DRAIN_FINALIZED,
    BQS_APP_OP_DUP_VAL,
    BQS_APP_OP_FREE_VAL,
    BQS_APP_OP_VAL_TAG,
    BQS_APP_OP_SAME_VALUE,
    BQS_APP_OP_NEW_I32,
    BQS_APP_OP_NEW_F64,
    BQS_APP_OP_NEW_STR,
    BQS_APP_OP_AS_BOOL,
    BQS_APP_OP_AS_I32,
    BQS_APP_OP_AS_F64,
    BQS_APP_OP_AS_STR,
    BQS_APP_OP_GET_PROP,
    BQS_APP_OP_SET_PROP,
    BQS_APP_OP_EVAL_SCRIPT,
    BQS_APP_OP_EVAL_MODULE,
    BQS_APP_OP_CALL_FN,
    BQS_APP_OP_BYTE_LENGTH,
    BQS_APP_OP_COPY_BYTES,
    BQS_APP_OP_NEW_UINT8_ARRAY,
    BQS_APP_OP_NEW_ARRAY_BUFFER,
    BQS_APP_OP_SUBMIT_PACKED_OPS,
    BQS_APP_OP_EVAL_BYTECODE,
    BQS_APP_OP_LOAD_CHUNK,
    BQS_APP_OP_INVALIDATE_CACHE
};

/* ---------- Platform Helpers ---------- */

static size_t bqs_app_usable_size(const void *ptr) {
    if (!ptr) {
        return 0;
    }
#ifdef _WIN32
    return _msize((void *)ptr);
#elif defined(__APPLE__)
    return malloc_size(ptr);
#else
    return malloc_usable_size((void *)ptr);
#endif
}

static uint64_t bqs_app_thread_cpu_ns(void) {
#ifdef _WIN32
    FILETIME created, exited, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) {
        return 0;
    }
    uint64_t k = ((uint64_t)kernel.dwHighDateTime << 32) | (uint64_t)kernel.dwLowDateTime;
    uint64_t u = ((uint64_t)user.dwHighDateTime << 32) | (uint64_t)user.dwLowDateTime;
    return (k + u) * 100ULL;
#elif defined(__APPLE__)
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
#else
    struct timespec ts;
    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) != 0) {
        return 0;
    }
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
#endif
}

/* ---------- Growable Byte Buffer ---------- */

typedef struct BqsAppBuf {
    uint8_t *data;
    size_t len;
    size_t cap;
} BqsAppBuf;

static void bqs_app_buf_free(BqsAppBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void bqs_app_buf_clear(BqsAppBuf *b) {
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

static bool bqs_app_buf_reserve(BqsAppBuf *b, size_t extra) {
    if (extra > SIZE_MAX - b->len - 1) {
        return false;
    }
    size_t need = b->len + extra + 1;
    if (need <= b->cap) {
        return true;
    }
    size_t new_cap = b->cap ? b->cap : 64;
    while (new_cap < need) {
        if (new_cap > SIZE_MAX / 2) {
            new_cap = need;
            break;
        }
        new_cap *= 2;
    }
    uint8_t *p = (uint8_t *)realloc(b->data, new_cap);
    if (!p) {
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

static bool bqs_app_buf_append(BqsAppBuf *b, const void *src, size_t len) {
    if (!bqs_app_buf_reserve(b, len)) {
        return false;
    }
    if (len > 0 && src) {
        memcpy(b->data + b->len, src, len);
    }
    b->len += len;
    b->data[b->len] = '\0';
    return true;
}

static bool bqs_app_buf_append_cstr(BqsAppBuf *b, const char *s) {
    return s ? bqs_app_buf_append(b, s, strlen(s)) : true;
}

static bool bqs_app_buf_set(BqsAppBuf *b, const void *src, size_t len) {
    bqs_app_buf_clear(b);
    return bqs_app_buf_append(b, src, len);
}

static bool bqs_app_buf_set_cstr(BqsAppBuf *b, const char *s) {
    return bqs_app_buf_set(b, s ? s : "", s ? strlen(s) : 0);
}

static bool bqs_app_buf_push_u8(BqsAppBuf *b, uint8_t v) {
    return bqs_app_buf_append(b, &v, 1);
}

static bool bqs_app_buf_push_u32_le(BqsAppBuf *b, uint32_t v) {
    uint8_t tmp[4] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu)
    };
    return bqs_app_buf_append(b, tmp, 4);
}

static bool bqs_app_buf_push_u64_le(BqsAppBuf *b, uint64_t v) {
    uint8_t tmp[8] = {
        (uint8_t)(v & 0xFFu),
        (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu),
        (uint8_t)((v >> 24) & 0xFFu),
        (uint8_t)((v >> 32) & 0xFFu),
        (uint8_t)((v >> 40) & 0xFFu),
        (uint8_t)((v >> 48) & 0xFFu),
        (uint8_t)((v >> 56) & 0xFFu)
    };
    return bqs_app_buf_append(b, tmp, 8);
}

static uint16_t bqs_app_read_u16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint32_t bqs_app_read_u32_le(const uint8_t *p) {
    return (uint32_t)p[0]
         | ((uint32_t)p[1] << 8)
         | ((uint32_t)p[2] << 16)
         | ((uint32_t)p[3] << 24);
}

static uint64_t bqs_app_read_u64_le(const uint8_t *p) {
    return (uint64_t)bqs_app_read_u32_le(p)
         | ((uint64_t)bqs_app_read_u32_le(p + 4) << 32);
}

/* Sanitize QuickJS WTF-8 lone surrogates (0xED 0xA0..0xBF 0x80..0xBF) to U+FFFD. */
static bool bqs_app_buf_append_utf8_from_wtf8(BqsAppBuf *out, const uint8_t *bytes, size_t len) {
    static const uint8_t FFFD[3] = { 0xEF, 0xBF, 0xBD };
    if (!bqs_app_buf_reserve(out, len)) {
        return false;
    }
    size_t i = 0;
    while (i < len) {
        uint8_t b0 = bytes[i];
        if (b0 < 0x80) {
            if (!bqs_app_buf_push_u8(out, b0)) return false;
            i += 1;
        } else if ((b0 & 0xE0) == 0xC0 && i + 1 < len && (bytes[i + 1] & 0xC0) == 0x80 && b0 >= 0xC2) {
            if (!bqs_app_buf_append(out, bytes + i, 2)) return false;
            i += 2;
        } else if ((b0 & 0xF0) == 0xE0 && i + 2 < len &&
                   (bytes[i + 1] & 0xC0) == 0x80 && (bytes[i + 2] & 0xC0) == 0x80) {
            /* Lone UTF-16 surrogate in WTF-8: 0xED 0xA0..0xBF 0x80..0xBF -> U+FFFD */
            if (b0 == 0xED && bytes[i + 1] >= 0xA0 && bytes[i + 1] <= 0xBF) {
                if (!bqs_app_buf_append(out, FFFD, 3)) return false;
            } else if (b0 == 0xE0 && bytes[i + 1] < 0xA0) {
                /* Overlong 3-byte sequence -> U+FFFD */
                if (!bqs_app_buf_append(out, FFFD, 3)) return false;
            } else {
                if (!bqs_app_buf_append(out, bytes + i, 3)) return false;
            }
            i += 3;
        } else if ((b0 & 0xF8) == 0xF0 && i + 3 < len &&
                   (bytes[i + 1] & 0xC0) == 0x80 &&
                   (bytes[i + 2] & 0xC0) == 0x80 &&
                   (bytes[i + 3] & 0xC0) == 0x80) {
            uint32_t cp = ((uint32_t)(b0 & 0x07) << 18)
                        | ((uint32_t)(bytes[i + 1] & 0x3F) << 12)
                        | ((uint32_t)(bytes[i + 2] & 0x3F) << 6)
                        | ((uint32_t)(bytes[i + 3] & 0x3F));
            if (cp >= 0x10000 && cp <= 0x10FFFF) {
                if (!bqs_app_buf_append(out, bytes + i, 4)) return false;
            } else {
                if (!bqs_app_buf_append(out, FFFD, 3)) return false;
            }
            i += 4;
        } else {
            if (!bqs_app_buf_append(out, FFFD, 3)) return false;
            i += 1;
        }
    }
    return true;
}

static size_t bqs_app_copy_buf(const BqsAppBuf *src, uint8_t *dst, size_t cap) {
    if (dst && cap > 0 && src->len > 0) {
        size_t n = src->len < cap ? src->len : cap;
        memcpy(dst, src->data, n);
    }
    return src->len;
}

/* ---------- Core Tier 2 Structures ---------- */

typedef struct BqsAppValSlot {
    JSValue val;
    uint64_t gen;
    bool occupied;
    uint32_t next_free;
} BqsAppValSlot;

typedef struct BqsAppMemberMeta {
    uint32_t class_id;
    uint32_t member_id;
    int32_t call_kind; /* BQS_APP_CALL_METHOD / GETTER / SETTER */
    bool is_static;
    char *name;
} BqsAppMemberMeta;

typedef struct BqsAppClassInfo {
    uint32_t ext_id;
    JSClassID qjs_id;
    char *name;
    bool callable;
    bool constructible;
    JSValue proto;
    JSValue ctor;
    BqsAppMemberMeta **members;
    size_t members_len;
} BqsAppClassInfo;

typedef struct BqsAppNativeData {
    uint32_t class_id;
    uint64_t host_id;
    JSClassID qjs_class_id;
    JSValue *gc_children;
    size_t gc_children_len;
    size_t gc_children_cap;
} BqsAppNativeData;

typedef struct BqsAppWrapperEntry {
    uint64_t host_id;
    uint32_t class_id;
    JSObject *obj;
    BqsAppNativeData *data;
    uint8_t state; /* 0 = empty, 1 = occupied, 2 = tombstone */
} BqsAppWrapperEntry;

typedef struct BqsAppFinalizedItem {
    uint32_t class_id;
    uint64_t host_id;
} BqsAppFinalizedItem;

typedef struct BqsAppRejectionItem {
    uintptr_t key;
    JSValue promise;
    JSValue reason;
} BqsAppRejectionItem;

typedef struct BqsAppChunk {
    char *spec;
    uint8_t *payload;
    size_t payload_len;
    bool is_bytecode;
    bool has_payload;
    JSModuleDef *mod_def;
    uint64_t generation;
} BqsAppChunk;

typedef struct BqsAppDispatchFrame {
    struct BqsAppDispatchFrame *prev;

    int32_t req_kind;
    uint32_t req_class_id;
    uint64_t req_host_id;
    uint32_t req_member_id;
    uint64_t req_receiver;
    uint64_t inline_args[8];
    uint64_t *req_args;
    uint32_t req_argc;
    BqsAppBuf req_name;
    const char *req_name_view;
    size_t req_name_view_len;
    BqsAppBuf req_payload;
    const uint8_t *req_payload_view;
    size_t req_payload_view_len;

    int32_t reply_kind;
    uint64_t reply_val_or_host_id;
    int32_t reply_diag_kind;
    BqsAppBuf reply_payload;
    const uint8_t *reply_payload_view;
    size_t reply_payload_view_len;
} BqsAppDispatchFrame;

typedef struct BqsAppVm {
    /* Resource limits & atomic safety flags */
    size_t memory_limit;
    size_t stack_limit;
    size_t fiber_reserve;
    uint64_t call_budget_ms;
    uint32_t flags;

    size_t alloc_used;
    bool alloc_enforcing;
    bool tearing_down;

    atomic_int oom_latch;
    atomic_int stop_requested;
    atomic_int finalizing_depth;

    /* Per-call thread-CPU budget */
    uint32_t budget_depth;
    bool has_deadline;
    uint64_t deadline_ns;
    bool budget_tripped;

    /* QuickJS runtime & context */
    JSRuntime *rt;
    JSContext *ctx;
    BqsRxGraph *rx;
    BqsOpWriter *ops;

    /* Value root slab (0..3 are immortals; slots map to index + 4) */
    BqsAppValSlot *vals;
    size_t vals_cap;
    uint32_t vals_free_head;
    uint64_t vals_next_gen;

    /* Registered native classes (1-based ext_id -> classes[ext_id - 1]) */
    BqsAppClassInfo *classes;
    size_t classes_len;
    size_t classes_cap;

    /* Weak wrapper identity hash table (host_id -> non-owning JSObject*) */
    BqsAppWrapperEntry *wrappers;
    size_t wrappers_cap;
    size_t wrappers_count;
    size_t wrappers_used; /* occupied + tombstones */

    /* Pending finalized objects queue (drained by Blood) */
    BqsAppFinalizedItem *finalized;
    size_t finalized_len;
    size_t finalized_cap;

    /* Pending unhandled promise rejections */
    BqsAppRejectionItem *rejections;
    size_t rejections_len;
    size_t rejections_cap;

    /* Module / chunk table with HMR generations */
    BqsAppChunk *chunks;
    size_t chunks_len;
    size_t chunks_cap;

    /* Coroutine trampoline state */
    int op;
    int status;
    uint32_t dispatch_depth;
    bool abort_flag;
    BqsAppDispatchFrame *active_frame;

    /* Current op arguments (valid during worker execution) */
    uint64_t arg_u64_0;
    uint64_t arg_u64_1;
    uint32_t arg_u32_0;
    int32_t arg_i32_0;
    double arg_f64_0;
    const uint8_t *arg_ptr_0;
    size_t arg_len_0;
    const uint8_t *arg_ptr_1;
    size_t arg_len_1;
    uint8_t *arg_mut_ptr;
    size_t arg_mut_cap;

    /* Current op outputs */
    uint64_t res_u64;
    uint32_t res_u32;
    int32_t res_i32;
    int32_t res_flag;
    double res_f64;
    BqsAppBuf out_buf;

    /* Diagnostic output */
    int32_t diag_kind;
    bool diag_has_line;
    uint32_t diag_line;
    bool diag_has_col;
    uint32_t diag_col;
    BqsAppBuf diag_message;
    BqsAppBuf diag_specifier;
    BqsAppBuf diag_stack;

#ifdef _WIN32
    LPVOID js_fiber;
    LPVOID caller_fiber;
    bool caller_converted;
#elif defined(BQS_USE_POSIX_CORO)
    void *coro_stack;
    size_t coro_stack_size;
    void *js_sp;
    void *caller_sp;
    bool coro_started;
#else
    pthread_t thread;
    bool thread_started;
    pthread_mutex_t mu;
    pthread_cond_t cv_worker;
    pthread_cond_t cv_caller;
    int turn; /* 0 = caller, 1 = worker */
#endif
} BqsAppVm;

/* ---------- Thread-Local STATES Map (JSRuntime* -> BqsAppVm*) ---------- */

typedef struct BqsAppStateEntry {
    JSRuntime *rt;
    BqsAppVm *vm;
} BqsAppStateEntry;

static BQS_THREAD_LOCAL BqsAppStateEntry *g_tl_states = NULL;
static BQS_THREAD_LOCAL size_t g_tl_states_len = 0;
static BQS_THREAD_LOCAL size_t g_tl_states_cap = 0;

static bool bqs_app_states_insert(JSRuntime *rt, BqsAppVm *vm) {
    for (size_t i = 0; i < g_tl_states_len; i++) {
        if (g_tl_states[i].rt == rt) {
            g_tl_states[i].vm = vm;
            return true;
        }
    }
    if (g_tl_states_len == g_tl_states_cap) {
        size_t nc = g_tl_states_cap ? g_tl_states_cap * 2 : 8;
        BqsAppStateEntry *ne = (BqsAppStateEntry *)realloc(g_tl_states, nc * sizeof(BqsAppStateEntry));
        if (!ne) {
            return false;
        }
        g_tl_states = ne;
        g_tl_states_cap = nc;
    }
    g_tl_states[g_tl_states_len].rt = rt;
    g_tl_states[g_tl_states_len].vm = vm;
    g_tl_states_len++;
    return true;
}

static void bqs_app_states_remove(JSRuntime *rt) {
    for (size_t i = 0; i < g_tl_states_len; i++) {
        if (g_tl_states[i].rt == rt) {
            g_tl_states[i] = g_tl_states[g_tl_states_len - 1];
            g_tl_states_len--;
            if (g_tl_states_len == 0) {
                free(g_tl_states);
                g_tl_states = NULL;
                g_tl_states_cap = 0;
            }
            return;
        }
    }
}

static BqsAppVm *bqs_app_state_of_runtime(JSRuntime *rt) {
    for (size_t i = 0; i < g_tl_states_len; i++) {
        if (g_tl_states[i].rt == rt) {
            return g_tl_states[i].vm;
        }
    }
    return NULL;
}

struct BqsAppVm *bqs_app_vm_of_runtime(JSRuntime *rt) {
    return bqs_app_state_of_runtime(rt);
}

BqsRxGraph *bqs_app_vm_rx(struct BqsAppVm *vm) {
    return vm ? vm->rx : NULL;
}

void bqs_app_vm_set_rx(struct BqsAppVm *vm, BqsRxGraph *rx) {
    if (vm) vm->rx = rx;
}

BqsOpWriter *bqs_app_vm_ops(struct BqsAppVm *vm) {
    return vm ? vm->ops : NULL;
}

void bqs_app_vm_set_ops(struct BqsAppVm *vm, BqsOpWriter *ops) {
    if (vm) vm->ops = ops;
}

/* ---------- Global VM Handle Table (thread-safe generational IDs) ---------- */

typedef struct BqsAppSlot {
    BqsAppVm *vm;
    uint64_t gen;
} BqsAppSlot;

static BqsAppSlot *g_app_slots = NULL;
static size_t g_app_slots_cap = 0;
static uint64_t g_app_next_gen = 1;
static atomic_uint_fast64_t g_app_slots_epoch = 1;
static BQS_THREAD_LOCAL uint64_t g_tl_slot_epoch = 0;
static BQS_THREAD_LOCAL uint64_t g_tl_slot_handle = 0;
static BQS_THREAD_LOCAL BqsAppVm *g_tl_slot_vm = NULL;

#ifdef _WIN32
static SRWLOCK g_app_slots_lock = SRWLOCK_INIT;
static void bqs_app_lock(void) { AcquireSRWLockExclusive(&g_app_slots_lock); }
static void bqs_app_unlock(void) { ReleaseSRWLockExclusive(&g_app_slots_lock); }
#else
static pthread_mutex_t g_app_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static void bqs_app_lock(void) { pthread_mutex_lock(&g_app_slots_lock); }
static void bqs_app_unlock(void) { pthread_mutex_unlock(&g_app_slots_lock); }
#endif

static uint64_t bqs_app_slot_insert(BqsAppVm *vm) {
    bqs_app_lock();
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < g_app_slots_cap; i++) {
        if (!g_app_slots[i].vm) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX) {
        size_t nc = g_app_slots_cap ? g_app_slots_cap * 2 : 16;
        if (nc > 0xFFFFFFu) {
            bqs_app_unlock();
            return 0;
        }
        BqsAppSlot *ns = (BqsAppSlot *)realloc(g_app_slots, nc * sizeof(BqsAppSlot));
        if (!ns) {
            bqs_app_unlock();
            return 0;
        }
        for (size_t i = g_app_slots_cap; i < nc; i++) {
            ns[i].vm = NULL;
            ns[i].gen = 0;
        }
        idx = g_app_slots_cap;
        g_app_slots = ns;
        g_app_slots_cap = nc;
    }
    uint64_t gen = g_app_next_gen++;
    if (gen > 0xFFFFFFFFFFULL) {
        g_app_next_gen = 1;
        gen = g_app_next_gen++;
    }
    g_app_slots[idx].vm = vm;
    g_app_slots[idx].gen = gen;
    uint64_t handle = (gen << 24) | (uint64_t)(idx + 1);
    bqs_app_unlock();
    return handle;
}

static BqsAppVm *bqs_app_slot_get(uint64_t handle) {
    if (handle == 0) {
        return NULL;
    }
    uint64_t ep = atomic_load_explicit(&g_app_slots_epoch, memory_order_acquire);
    if (ep == g_tl_slot_epoch && handle == g_tl_slot_handle && g_tl_slot_vm != NULL) {
        return g_tl_slot_vm;
    }
    size_t slot_1 = (size_t)(handle & 0xFFFFFFULL);
    uint64_t gen = handle >> 24;
    if (slot_1 == 0) {
        return NULL;
    }
    size_t idx = slot_1 - 1;
    bqs_app_lock();
    BqsAppVm *vm = NULL;
    if (idx < g_app_slots_cap && g_app_slots[idx].vm && g_app_slots[idx].gen == gen) {
        vm = g_app_slots[idx].vm;
    }
    bqs_app_unlock();
    if (vm != NULL) {
        g_tl_slot_epoch = ep;
        g_tl_slot_handle = handle;
        g_tl_slot_vm = vm;
    }
    return vm;
}

static BqsAppVm *bqs_app_slot_remove(uint64_t handle) {
    if (handle == 0) {
        return NULL;
    }
    size_t slot_1 = (size_t)(handle & 0xFFFFFFULL);
    uint64_t gen = handle >> 24;
    if (slot_1 == 0) {
        return NULL;
    }
    size_t idx = slot_1 - 1;
    bqs_app_lock();
    BqsAppVm *vm = NULL;
    if (idx < g_app_slots_cap && g_app_slots[idx].vm && g_app_slots[idx].gen == gen) {
        vm = g_app_slots[idx].vm;
        g_app_slots[idx].vm = NULL;
        g_app_slots[idx].gen = 0;
        atomic_fetch_add_explicit(&g_app_slots_epoch, 1, memory_order_release);
    }
    bqs_app_unlock();
    if (g_tl_slot_handle == handle) {
        g_tl_slot_handle = 0;
        g_tl_slot_vm = NULL;
    }
    return vm;
}

/* ---------- Custom Counting Allocator & Sticky OOM Latch ---------- */

static void bqs_app_trip_oom(BqsAppVm *vm) {
    atomic_store_explicit(&vm->oom_latch, 1, memory_order_release);
}

static bool bqs_app_is_oom_internal(BqsAppVm *vm) {
    return atomic_load_explicit(&vm->oom_latch, memory_order_acquire) != 0;
}

static bool bqs_app_is_stopped_internal(BqsAppVm *vm) {
    return atomic_load_explicit(&vm->stop_requested, memory_order_acquire) != 0;
}

static bool bqs_app_alloc_admit(BqsAppVm *vm, size_t size) {
    if (vm->tearing_down) {
        return true;
    }
    if (bqs_app_is_oom_internal(vm)) {
        return false;
    }
    if (vm->alloc_enforcing && vm->memory_limit > 0) {
        if (size > vm->memory_limit || vm->alloc_used > vm->memory_limit - size) {
            bqs_app_trip_oom(vm);
            return false;
        }
    }
    return true;
}

static void *bqs_app_malloc(void *opaque, size_t size) {
    BqsAppVm *vm = (BqsAppVm *)opaque;
    if (!bqs_app_alloc_admit(vm, size)) {
        return NULL;
    }
    void *p = malloc(size > 0 ? size : 1);
    if (!p) {
        if (size > 0) bqs_app_trip_oom(vm);
        return NULL;
    }
    vm->alloc_used += bqs_app_usable_size(p);
    return p;
}

static void *bqs_app_calloc(void *opaque, size_t count, size_t size) {
    BqsAppVm *vm = (BqsAppVm *)opaque;
    if (count > 0 && size > SIZE_MAX / count) {
        bqs_app_trip_oom(vm);
        return NULL;
    }
    size_t total = count * size;
    if (!bqs_app_alloc_admit(vm, total)) {
        return NULL;
    }
    void *p = calloc(count > 0 ? count : 1, size > 0 ? size : 1);
    if (!p) {
        if (total > 0) bqs_app_trip_oom(vm);
        return NULL;
    }
    vm->alloc_used += bqs_app_usable_size(p);
    return p;
}

static void bqs_app_free(void *opaque, void *ptr) {
    if (!ptr) {
        return;
    }
    BqsAppVm *vm = (BqsAppVm *)opaque;
    size_t sz = bqs_app_usable_size(ptr);
    if (vm->alloc_used >= sz) {
        vm->alloc_used -= sz;
    } else {
        vm->alloc_used = 0;
    }
    free(ptr);
}

static void *bqs_app_realloc(void *opaque, void *ptr, size_t new_size) {
    if (!ptr) {
        return bqs_app_malloc(opaque, new_size);
    }
    if (new_size == 0) {
        bqs_app_free(opaque, ptr);
        return NULL;
    }
    BqsAppVm *vm = (BqsAppVm *)opaque;
    size_t old_sz = bqs_app_usable_size(ptr);
    size_t grow = new_size > old_sz ? (new_size - old_sz) : 0;
    if (!bqs_app_alloc_admit(vm, grow)) {
        return NULL;
    }
    void *np = realloc(ptr, new_size);
    if (!np) {
        bqs_app_trip_oom(vm);
        return NULL;
    }
    if (vm->alloc_used >= old_sz) {
        vm->alloc_used -= old_sz;
    } else {
        vm->alloc_used = 0;
    }
    vm->alloc_used += bqs_app_usable_size(np);
    return np;
}

static const JSMallocFunctions BQS_APP_MALLOC_FUNCS = {
    bqs_app_calloc,
    bqs_app_malloc,
    bqs_app_free,
    bqs_app_realloc,
    bqs_app_usable_size
};

/* ---------- Interrupt Handler & Thread-CPU Budget ---------- */

static int bqs_app_interrupt_handler(JSContext *ctx, void *opaque) {
    (void)ctx;
    BqsAppVm *vm = (BqsAppVm *)opaque;
    if (bqs_app_is_oom_internal(vm)) {
        return 1;
    }
    if (bqs_app_is_stopped_internal(vm)) {
        return 1;
    }
    if (vm->has_deadline && bqs_app_thread_cpu_ns() >= vm->deadline_ns) {
        vm->budget_tripped = true;
        return 1;
    }
    return 0;
}

static void bqs_app_budget_begin(BqsAppVm *vm) {
    if (vm->budget_depth == 0) {
        vm->budget_tripped = false;
        if (vm->call_budget_ms == UINT64_MAX) {
            vm->has_deadline = false;
            vm->deadline_ns = 0;
        } else {
            uint64_t now = bqs_app_thread_cpu_ns();
            uint64_t add_ns = (vm->call_budget_ms > UINT64_MAX / 1000000ULL)
                ? UINT64_MAX
                : (vm->call_budget_ms * 1000000ULL);
            if (add_ns > UINT64_MAX - now) {
                vm->has_deadline = false;
                vm->deadline_ns = 0;
            } else {
                vm->has_deadline = true;
                vm->deadline_ns = now + add_ns;
            }
        }
        if (vm->rt) {
            JS_UpdateStackTop(vm->rt);
        }
    }
    vm->budget_depth++;
}

static void bqs_app_budget_end(BqsAppVm *vm) {
    if (vm->budget_depth > 0) {
        vm->budget_depth--;
        if (vm->budget_depth == 0) {
            vm->has_deadline = false;
            vm->deadline_ns = 0;
        }
    }
}

/* ---------- Diagnostics ---------- */

static void bqs_app_diag_clear(BqsAppVm *vm) {
    vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    vm->diag_has_line = false;
    vm->diag_line = 0;
    vm->diag_has_col = false;
    vm->diag_col = 0;
    bqs_app_buf_clear(&vm->diag_message);
    bqs_app_buf_clear(&vm->diag_specifier);
    bqs_app_buf_clear(&vm->diag_stack);
}

static void bqs_app_set_diag(BqsAppVm *vm, int32_t kind, const char *msg) {
    bqs_app_diag_clear(vm);
    vm->diag_kind = kind;
    bqs_app_buf_set_cstr(&vm->diag_message, msg ? msg : "JavaScript execution failed");
}

static void bqs_app_parse_first_frame(BqsAppVm *vm, const char *stack) {
    if (!stack || !*stack) {
        return;
    }
    const char *line = stack;
    while (*line) {
        while (*line == ' ' || *line == '\t') line++;
        const char *eol = strchr(line, '\n');
        size_t len = eol ? (size_t)(eol - line) : strlen(line);
        if (len > 3 && strncmp(line, "at ", 3) == 0) {
            const char *loc = line + 3;
            size_t loc_len = len - 3;
            while (loc_len > 0 && loc[loc_len - 1] == '\r') loc_len--;
            const char *open_p = NULL;
            for (size_t i = 0; i + 1 < loc_len; i++) {
                if (loc[i] == ' ' && loc[i + 1] == '(') {
                    open_p = loc + i + 2;
                }
            }
            if (open_p && loc[loc_len - 1] == ')') {
                loc_len = (size_t)((loc + loc_len - 1) - open_p);
                loc = open_p;
            }
            const char *last_colon = NULL;
            const char *prev_colon = NULL;
            for (size_t i = loc_len; i > 0; i--) {
                if (loc[i - 1] == ':') {
                    if (!last_colon) {
                        last_colon = loc + i - 1;
                    } else {
                        prev_colon = loc + i - 1;
                        break;
                    }
                }
            }
            if (prev_colon && last_colon && prev_colon > loc) {
                char *endp = NULL;
                unsigned long ln = strtoul(prev_colon + 1, &endp, 10);
                if (endp == last_colon) {
                    unsigned long cl = strtoul(last_colon + 1, &endp, 10);
                    if (endp == loc + loc_len) {
                        bqs_app_buf_clear(&vm->diag_specifier);
                        bqs_app_buf_append_utf8_from_wtf8(&vm->diag_specifier,
                            (const uint8_t *)loc, (size_t)(prev_colon - loc));
                        vm->diag_has_line = true;
                        vm->diag_line = (uint32_t)ln;
                        vm->diag_has_col = true;
                        vm->diag_col = (uint32_t)cl;
                        return;
                    }
                }
            }
        }
        if (!eol) break;
        line = eol + 1;
    }
}

static void bqs_app_capture_exception(BqsAppVm *vm, JSContext *ctx, JSValue exc) {
    bqs_app_diag_clear(vm);
    if (bqs_app_is_oom_internal(vm)) {
        JS_FreeValue(ctx, exc);
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
        return;
    }
    if (bqs_app_is_stopped_internal(vm)) {
        JS_FreeValue(ctx, exc);
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED, "VM execution stopped");
        return;
    }
    if (vm->budget_tripped) {
        JS_FreeValue(ctx, exc);
        if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED, "call CPU budget exceeded");
        return;
    }

    if (JS_IsError(exc)) {
        JSValue name_v = JS_GetPropertyStr(ctx, exc, "name");
        if (JS_IsException(name_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            name_v = JS_UNDEFINED;
        }
        JSValue msg_v = JS_GetPropertyStr(ctx, exc, "message");
        if (JS_IsException(msg_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            msg_v = JS_UNDEFINED;
        }
        JSValue stack_v = JS_GetPropertyStr(ctx, exc, "stack");
        if (JS_IsException(stack_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            stack_v = JS_UNDEFINED;
        }
        size_t nlen = 0, mlen = 0, slen = 0;
        const char *name = JS_IsString(name_v) ? JS_ToCStringLen(ctx, &nlen, name_v) : NULL;
        const char *msg = JS_IsString(msg_v) ? JS_ToCStringLen(ctx, &mlen, msg_v) : NULL;
        const char *stack = JS_IsString(stack_v) ? JS_ToCStringLen(ctx, &slen, stack_v) : NULL;

        const char *eff_name = name ? name : "Error";
        size_t eff_nlen = name ? nlen : 5;
        if (eff_nlen > 0 && msg && mlen > 0) {
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_message, (const uint8_t *)eff_name, eff_nlen);
            bqs_app_buf_append_cstr(&vm->diag_message, ": ");
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_message, (const uint8_t *)msg, mlen);
        } else if (msg && mlen > 0) {
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_message, (const uint8_t *)msg, mlen);
        } else if (eff_nlen > 0) {
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_message, (const uint8_t *)eff_name, eff_nlen);
        } else {
            bqs_app_buf_set_cstr(&vm->diag_message, "Error");
        }
        if (stack && slen > 0) {
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_stack, (const uint8_t *)stack, slen);
            bqs_app_parse_first_frame(vm, (const char *)vm->diag_stack.data);
        }
        if (name && strcmp(name, "RangeError") == 0 && msg &&
            strstr(msg, "Maximum call stack size exceeded") != NULL) {
            vm->diag_kind = BQS_DIAG_STACK_OVERFLOW;
        } else if (name && strcmp(name, "SyntaxError") == 0 && msg &&
                   strstr(msg, "stack overflow") != NULL) {
            vm->diag_kind = BQS_DIAG_STACK_OVERFLOW;
        } else if (name && strcmp(name, "SyntaxError") == 0) {
            vm->diag_kind = BQS_DIAG_SYNTAX;
        } else if (msg && (strstr(msg, "unknown module") != NULL ||
                           strstr(msg, "could not load module") != NULL)) {
            vm->diag_kind = BQS_DIAG_MISSING_MODULE;
        } else {
            vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
        }
        if (name) JS_FreeCString(ctx, name);
        if (msg) JS_FreeCString(ctx, msg);
        if (stack) JS_FreeCString(ctx, stack);
        JS_FreeValue(ctx, name_v);
        JS_FreeValue(ctx, msg_v);
        JS_FreeValue(ctx, stack_v);
    } else if (JS_IsSymbol(exc)) {
        bqs_app_buf_set_cstr(&vm->diag_message, "Symbol");
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    } else {
        size_t slen = 0;
        const char *s = JS_ToCStringLen(ctx, &slen, exc);
        if (s) {
            bqs_app_buf_append_utf8_from_wtf8(&vm->diag_message, (const uint8_t *)s, slen);
            JS_FreeCString(ctx, s);
        } else {
            if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
            bqs_app_buf_set_cstr(&vm->diag_message, "uncaught exception");
        }
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    }
    JS_FreeValue(ctx, exc);
    if (JS_HasException(ctx)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    if (bqs_app_is_oom_internal(vm)) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
    }
}

/* ---------- Value Root Slab ---------- */

static uint64_t bqs_app_val_insert(BqsAppVm *vm, JSValue owned_val) {
    if (JS_IsUndefined(owned_val)) return BQS_APP_VAL_UNDEFINED;
    if (JS_IsNull(owned_val)) return BQS_APP_VAL_NULL;
    if (JS_IsBool(owned_val)) {
        return JS_VALUE_GET_BOOL(owned_val) ? BQS_APP_VAL_TRUE : BQS_APP_VAL_FALSE;
    }
    if (JS_VALUE_GET_TAG(owned_val) == JS_TAG_INT) {
        return BQS_APP_MAKE_I32_VAL(JS_VALUE_GET_INT(owned_val));
    }
    uint32_t idx = UINT32_MAX;
    if (vm->vals_free_head != UINT32_MAX) {
        idx = vm->vals_free_head;
        vm->vals_free_head = vm->vals[idx].next_free;
    } else {
        size_t nc = vm->vals_cap ? vm->vals_cap * 2 : 64;
        if (nc > 0xFFFFF0u) {
            JS_FreeValue(vm->ctx, owned_val);
            bqs_app_trip_oom(vm);
            return BQS_APP_VAL_UNDEFINED;
        }
        BqsAppValSlot *nv = (BqsAppValSlot *)realloc(vm->vals, nc * sizeof(BqsAppValSlot));
        if (!nv) {
            JS_FreeValue(vm->ctx, owned_val);
            bqs_app_trip_oom(vm);
            return BQS_APP_VAL_UNDEFINED;
        }
        for (size_t i = vm->vals_cap; i < nc; i++) {
            nv[i].val = JS_UNDEFINED;
            nv[i].gen = 0;
            nv[i].occupied = false;
            nv[i].next_free = (i + 1 < nc) ? (uint32_t)(i + 1) : UINT32_MAX;
        }
        idx = (uint32_t)vm->vals_cap;
        vm->vals_free_head = nv[idx].next_free;
        vm->vals = nv;
        vm->vals_cap = nc;
    }
    uint64_t gen = vm->vals_next_gen++;
    if (gen == 0 || gen > 0x7FFFFFFFFFULL) {
        vm->vals_next_gen = 1;
        gen = vm->vals_next_gen++;
    }
    vm->vals[idx].val = owned_val;
    vm->vals[idx].gen = gen;
    vm->vals[idx].occupied = true;
    vm->vals[idx].next_free = UINT32_MAX;
    return (gen << 24) | (uint64_t)(idx + 4u);
}

static bool bqs_app_val_get(BqsAppVm *vm, uint64_t raw_id, JSValue *out_val) {
    if (raw_id == BQS_APP_VAL_UNDEFINED) { *out_val = JS_UNDEFINED; return true; }
    if (raw_id == BQS_APP_VAL_NULL) { *out_val = JS_NULL; return true; }
    if (raw_id == BQS_APP_VAL_FALSE) { *out_val = JS_FALSE; return true; }
    if (raw_id == BQS_APP_VAL_TRUE) { *out_val = JS_TRUE; return true; }
    if (BQS_APP_IS_I32_VAL(raw_id)) {
        *out_val = JS_NewInt32(vm->ctx, BQS_APP_GET_I32_VAL(raw_id));
        return true;
    }
    uint32_t slot_p4 = (uint32_t)(raw_id & 0xFFFFFFULL);
    uint64_t gen = raw_id >> 24;
    if (slot_p4 < 4u || gen == 0) {
        return false;
    }
    size_t idx = (size_t)(slot_p4 - 4u);
    if (idx >= vm->vals_cap || !vm->vals[idx].occupied || vm->vals[idx].gen != gen) {
        return false;
    }
    *out_val = vm->vals[idx].val;
    return true;
}

static void bqs_app_val_free(BqsAppVm *vm, uint64_t raw_id) {
    if (raw_id < 4ULL || BQS_APP_IS_I32_VAL(raw_id)) {
        return;
    }
    uint32_t slot_p4 = (uint32_t)(raw_id & 0xFFFFFFULL);
    uint64_t gen = raw_id >> 24;
    if (slot_p4 < 4u || gen == 0) {
        return;
    }
    size_t idx = (size_t)(slot_p4 - 4u);
    if (idx >= vm->vals_cap || !vm->vals[idx].occupied || vm->vals[idx].gen != gen) {
        return;
    }
    JSValue v = vm->vals[idx].val;
    vm->vals[idx].val = JS_UNDEFINED;
    vm->vals[idx].occupied = false;
    vm->vals[idx].gen = 0;
    vm->vals[idx].next_free = vm->vals_free_head;
    vm->vals_free_head = (uint32_t)idx;
    if (vm->ctx) {
        JS_FreeValue(vm->ctx, v);
    }
}

static bool bqs_app_is_frame_temp_val(const BqsAppDispatchFrame *frame, uint64_t raw_id) {
    if (!frame || raw_id < 4ULL || BQS_APP_IS_I32_VAL(raw_id)) {
        return false;
    }
    if (frame->req_receiver == raw_id) {
        return true;
    }
    for (uint32_t i = 0; i < frame->req_argc; i++) {
        if (frame->req_args[i] == raw_id) {
            return true;
        }
    }
    return false;
}

/* Takes ownership of a JsValId returned from dispatch (duping if immortal or frame-temp). */
static JSValue bqs_app_val_take_reply(BqsAppVm *vm, const BqsAppDispatchFrame *frame, uint64_t raw_id) {
    if (raw_id == BQS_APP_VAL_UNDEFINED) return JS_UNDEFINED;
    if (raw_id == BQS_APP_VAL_NULL) return JS_NULL;
    if (raw_id == BQS_APP_VAL_FALSE) return JS_FALSE;
    if (raw_id == BQS_APP_VAL_TRUE) return JS_TRUE;
    if (BQS_APP_IS_I32_VAL(raw_id)) return JS_NewInt32(vm->ctx, BQS_APP_GET_I32_VAL(raw_id));
    uint32_t slot_p4 = (uint32_t)(raw_id & 0xFFFFFFULL);
    uint64_t gen = raw_id >> 24;
    if (slot_p4 < 4u || gen == 0) {
        return JS_UNDEFINED;
    }
    size_t idx = (size_t)(slot_p4 - 4u);
    if (idx >= vm->vals_cap || !vm->vals[idx].occupied || vm->vals[idx].gen != gen) {
        return JS_UNDEFINED;
    }
    if (bqs_app_is_frame_temp_val(frame, raw_id)) {
        return JS_DupValue(vm->ctx, vm->vals[idx].val);
    }
    JSValue v = vm->vals[idx].val;
    vm->vals[idx].val = JS_UNDEFINED;
    vm->vals[idx].occupied = false;
    vm->vals[idx].gen = 0;
    vm->vals[idx].next_free = vm->vals_free_head;
    vm->vals_free_head = (uint32_t)idx;
    return v;
}

/* ---------- Weak Wrapper Identity Hash Table ---------- */

static size_t bqs_app_hash_u64(uint64_t x) {
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (size_t)x;
}

static bool bqs_app_wrappers_rehash(BqsAppVm *vm, size_t new_cap) {
    BqsAppWrapperEntry *nt = (BqsAppWrapperEntry *)calloc(new_cap, sizeof(BqsAppWrapperEntry));
    if (!nt) {
        return false;
    }
    size_t mask = new_cap - 1;
    size_t count = 0;
    for (size_t i = 0; i < vm->wrappers_cap; i++) {
        if (vm->wrappers[i].state == 1) {
            size_t slot = bqs_app_hash_u64(vm->wrappers[i].host_id) & mask;
            while (nt[slot].state == 1) {
                slot = (slot + 1) & mask;
            }
            nt[slot] = vm->wrappers[i];
            count++;
        }
    }
    free(vm->wrappers);
    vm->wrappers = nt;
    vm->wrappers_cap = new_cap;
    vm->wrappers_count = count;
    vm->wrappers_used = count;
    return true;
}

static bool bqs_app_wrappers_insert(BqsAppVm *vm, uint64_t host_id, uint32_t class_id, JSObject *obj, BqsAppNativeData *data) {
    if (vm->wrappers_cap == 0 || (vm->wrappers_used + 1) * 10 >= vm->wrappers_cap * 7) {
        size_t nc = vm->wrappers_cap ? vm->wrappers_cap * 2 : 64;
        if (vm->wrappers_count * 4 < vm->wrappers_cap && vm->wrappers_cap >= 64) {
            nc = vm->wrappers_cap; /* compact tombstones */
        }
        if (!bqs_app_wrappers_rehash(vm, nc)) {
            return false;
        }
    }
    size_t mask = vm->wrappers_cap - 1;
    size_t slot = bqs_app_hash_u64(host_id) & mask;
    size_t first_tomb = SIZE_MAX;
    while (vm->wrappers[slot].state != 0) {
        if (vm->wrappers[slot].state == 2 && first_tomb == SIZE_MAX) {
            first_tomb = slot;
        }
        slot = (slot + 1) & mask;
    }
    size_t target = (first_tomb != SIZE_MAX) ? first_tomb : slot;
    if (vm->wrappers[target].state == 0) {
        vm->wrappers_used++;
    }
    vm->wrappers[target].host_id = host_id;
    vm->wrappers[target].class_id = class_id;
    vm->wrappers[target].obj = obj;
    vm->wrappers[target].data = data;
    vm->wrappers[target].state = 1;
    vm->wrappers_count++;
    return true;
}

static BqsAppWrapperEntry *bqs_app_wrappers_find(BqsAppVm *vm, uint64_t host_id, uint32_t class_id) {
    if (vm->wrappers_cap == 0) {
        return NULL;
    }
    size_t mask = vm->wrappers_cap - 1;
    size_t slot = bqs_app_hash_u64(host_id) & mask;
    for (size_t probed = 0; probed < vm->wrappers_cap; probed++) {
        BqsAppWrapperEntry *e = &vm->wrappers[slot];
        if (e->state == 0) {
            return NULL;
        }
        if (e->state == 1 && e->host_id == host_id && (class_id == 0 || e->class_id == class_id)) {
            return e;
        }
        slot = (slot + 1) & mask;
    }
    return NULL;
}

static void bqs_app_wrappers_remove_obj(BqsAppVm *vm, uint64_t host_id, JSObject *obj) {
    if (vm->wrappers_cap == 0) {
        return;
    }
    size_t mask = vm->wrappers_cap - 1;
    size_t slot = bqs_app_hash_u64(host_id) & mask;
    for (size_t probed = 0; probed < vm->wrappers_cap; probed++) {
        BqsAppWrapperEntry *e = &vm->wrappers[slot];
        if (e->state == 0) {
            return;
        }
        if (e->state == 1 && e->host_id == host_id && e->obj == obj) {
            e->state = 2;
            e->obj = NULL;
            e->data = NULL;
            if (vm->wrappers_count > 0) vm->wrappers_count--;
            return;
        }
        slot = (slot + 1) & mask;
    }
}

/* ---------- Coroutine Ping-Pong ---------- */

#ifdef _WIN32

static void bqs_app_yield_to_caller(BqsAppVm *vm) {
    SwitchToFiber(vm->caller_fiber);
}

static void bqs_app_switch_to_worker(BqsAppVm *vm) {
    if (!vm->caller_fiber) {
        if (!IsThreadAFiber()) {
            vm->caller_fiber = ConvertThreadToFiberEx(NULL, FIBER_FLAG_FLOAT_SWITCH);
            vm->caller_converted = true;
        } else {
            vm->caller_fiber = GetCurrentFiber();
            vm->caller_converted = false;
        }
    }
    SwitchToFiber(vm->js_fiber);
    if (vm->dispatch_depth == 0) {
        bool conv = vm->caller_converted;
        vm->caller_fiber = NULL;
        vm->caller_converted = false;
        if (conv) {
            ConvertFiberToThread();
        }
    }
}

#elif defined(BQS_USE_POSIX_CORO)

extern void bqs_coro_swap(void **from_sp, void *to_sp);
extern void bqs_coro_trampoline(void);
static void bqs_app_worker_loop(BqsAppVm *vm);

__attribute__((used, noinline, visibility("hidden")))
void bqs_app_coro_entry_c(BqsAppVm *vm) {
    bqs_app_worker_loop(vm);
}

#if defined(__APPLE__)
#define BQS_ASM_SYM(name) "_" #name
#define BQS_ASM_VIS(name) ".private_extern _" #name "\n"
#else
#define BQS_ASM_SYM(name) #name
#define BQS_ASM_VIS(name) ".hidden " #name "\n"
#endif

#if defined(__aarch64__)
__asm__(
    ".text\n"
    ".p2align 2\n"
    BQS_ASM_VIS(bqs_coro_swap)
    BQS_ASM_SYM(bqs_coro_swap) ":\n"
    "  sub sp, sp, #160\n"
    "  stp x19, x20, [sp, #0]\n"
    "  stp x21, x22, [sp, #16]\n"
    "  stp x23, x24, [sp, #32]\n"
    "  stp x25, x26, [sp, #48]\n"
    "  stp x27, x28, [sp, #64]\n"
    "  stp x29, x30, [sp, #80]\n"
    "  stp d8,  d9,  [sp, #96]\n"
    "  stp d10, d11, [sp, #112]\n"
    "  stp d12, d13, [sp, #128]\n"
    "  stp d14, d15, [sp, #144]\n"
    "  mov x9, sp\n"
    "  str x9, [x0]\n"
    "  mov sp, x1\n"
    "  ldp x19, x20, [sp, #0]\n"
    "  ldp x21, x22, [sp, #16]\n"
    "  ldp x23, x24, [sp, #32]\n"
    "  ldp x25, x26, [sp, #48]\n"
    "  ldp x27, x28, [sp, #64]\n"
    "  ldp x29, x30, [sp, #80]\n"
    "  ldp d8,  d9,  [sp, #96]\n"
    "  ldp d10, d11, [sp, #112]\n"
    "  ldp d12, d13, [sp, #128]\n"
    "  ldp d14, d15, [sp, #144]\n"
    "  add sp, sp, #160\n"
    "  ret\n"
    ".p2align 2\n"
    BQS_ASM_VIS(bqs_coro_trampoline)
    BQS_ASM_SYM(bqs_coro_trampoline) ":\n"
    "  mov x0, x19\n"
    "  bl " BQS_ASM_SYM(bqs_app_coro_entry_c) "\n"
);
#elif defined(__x86_64__)
__asm__(
    ".text\n"
    ".p2align 4\n"
    BQS_ASM_VIS(bqs_coro_swap)
    BQS_ASM_SYM(bqs_coro_swap) ":\n"
    "  pushq %rbp\n"
    "  pushq %rbx\n"
    "  pushq %r12\n"
    "  pushq %r13\n"
    "  pushq %r14\n"
    "  pushq %r15\n"
    "  movq %rsp, (%rdi)\n"
    "  movq %rsi, %rsp\n"
    "  popq %r15\n"
    "  popq %r14\n"
    "  popq %r13\n"
    "  popq %r12\n"
    "  popq %rbx\n"
    "  popq %rbp\n"
    "  retq\n"
    ".p2align 4\n"
    BQS_ASM_VIS(bqs_coro_trampoline)
    BQS_ASM_SYM(bqs_coro_trampoline) ":\n"
    "  movq %r12, %rdi\n"
    "  callq " BQS_ASM_SYM(bqs_app_coro_entry_c) "\n"
);
#endif

static void bqs_app_yield_to_caller(BqsAppVm *vm) {
    bqs_coro_swap(&vm->js_sp, vm->caller_sp);
}

static void bqs_app_switch_to_worker(BqsAppVm *vm) {
    bqs_coro_swap(&vm->caller_sp, vm->js_sp);
}

#else

static void bqs_app_yield_to_caller(BqsAppVm *vm) {
    pthread_mutex_lock(&vm->mu);
    vm->turn = 0;
    pthread_cond_signal(&vm->cv_caller);
    while (vm->turn != 1) {
        pthread_cond_wait(&vm->cv_worker, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
}

static void bqs_app_switch_to_worker(BqsAppVm *vm) {
    pthread_mutex_lock(&vm->mu);
    vm->turn = 1;
    pthread_cond_signal(&vm->cv_worker);
    while (vm->turn != 0) {
        pthread_cond_wait(&vm->cv_caller, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
}

#endif

/* Forward declaration for nested op servicing during dispatch */
static void bqs_app_execute_op(BqsAppVm *vm, int op);

static void bqs_app_service_nested_loop(BqsAppVm *vm) {
    for (;;) {
        bqs_app_yield_to_caller(vm);
        int op = vm->op;
        vm->op = BQS_APP_OP_NONE;
        if (op == BQS_APP_OP_RESUME || op == BQS_APP_OP_EXIT || vm->abort_flag) {
            return;
        }
        bqs_app_execute_op(vm, op);
    }
}

/* ---------- Native Class Finalizer, GC Mark, & Callbacks ---------- */

static void bqs_app_class_finalizer(JSRuntime *rt, JSValueConst val) {
    BqsAppVm *vm = bqs_app_state_of_runtime(rt);
    if (vm) {
        atomic_fetch_add_explicit(&vm->finalizing_depth, 1, memory_order_acq_rel);
    }
    JSClassID cid = 0;
    BqsAppNativeData *data = (BqsAppNativeData *)JS_GetAnyOpaque(val, &cid);
    JS_SetOpaque(val, NULL);
    if (data) {
        if (vm && !vm->tearing_down) {
            JSObject *obj_ptr = (JSObject *)JS_VALUE_GET_PTR(val);
            bqs_app_wrappers_remove_obj(vm, data->host_id, obj_ptr);
            if (vm->finalized_len == vm->finalized_cap) {
                size_t nc = vm->finalized_cap ? vm->finalized_cap * 2 : 32;
                BqsAppFinalizedItem *nf = (BqsAppFinalizedItem *)realloc(
                    vm->finalized, nc * sizeof(BqsAppFinalizedItem));
                if (nf) {
                    vm->finalized = nf;
                    vm->finalized_cap = nc;
                }
            }
            if (vm->finalized_len < vm->finalized_cap) {
                vm->finalized[vm->finalized_len].class_id = data->class_id;
                vm->finalized[vm->finalized_len].host_id = data->host_id;
                vm->finalized_len++;
            }
        }
        for (size_t i = 0; i < data->gc_children_len; i++) {
            JS_FreeValueRT(rt, data->gc_children[i]);
        }
        free(data->gc_children);
        free(data);
    }
    if (vm) {
        atomic_fetch_sub_explicit(&vm->finalizing_depth, 1, memory_order_acq_rel);
    }
}

static void bqs_app_class_gc_mark(JSRuntime *rt, JSValueConst val, JS_MarkFunc *mark_func) {
    JSClassID cid = 0;
    BqsAppNativeData *data = (BqsAppNativeData *)JS_GetAnyOpaque(val, &cid);
    if (!data) {
        return;
    }
    for (size_t i = 0; i < data->gc_children_len; i++) {
        JS_MarkValue(rt, data->gc_children[i], mark_func);
    }
}

static BqsAppClassInfo *bqs_app_find_class(BqsAppVm *vm, uint32_t ext_id) {
    if (ext_id == 0 || ext_id > vm->classes_len) {
        return NULL;
    }
    return &vm->classes[ext_id - 1];
}

static bool bqs_app_is_native_object(BqsAppVm *vm, JSValueConst val) {
    if (!JS_IsObject(val)) {
        return false;
    }
    JSClassID cid = JS_GetClassID(val);
    for (size_t i = 0; i < vm->classes_len; i++) {
        if (vm->classes[i].qjs_id == cid) {
            return true;
        }
    }
    return false;
}

static JSValue bqs_app_create_native_js_object(
    BqsAppVm *vm,
    JSContext *ctx,
    BqsAppClassInfo *cls,
    JSValueConst proto_override,
    uint64_t host_id) {
    JSValue obj = JS_IsObject(proto_override)
        ? JS_NewObjectProtoClass(ctx, proto_override, cls->qjs_id)
        : JS_NewObjectProtoClass(ctx, cls->proto, cls->qjs_id);
    if (JS_IsException(obj)) {
        return JS_EXCEPTION;
    }
    BqsAppNativeData *data = (BqsAppNativeData *)calloc(1, sizeof(BqsAppNativeData));
    if (!data) {
        JS_FreeValue(ctx, obj);
        bqs_app_trip_oom(vm);
        return JS_ThrowOutOfMemory(ctx);
    }
    data->class_id = cls->ext_id;
    data->host_id = host_id;
    data->qjs_class_id = cls->qjs_id;
    JS_SetOpaque(obj, data);
    if (!bqs_app_wrappers_insert(vm, host_id, cls->ext_id, (JSObject *)JS_VALUE_GET_PTR(obj), data)) {
        JS_FreeValue(ctx, obj);
        bqs_app_trip_oom(vm);
        return JS_ThrowOutOfMemory(ctx);
    }
    return obj;
}

static JSValue bqs_app_throw_reply_diag(JSContext *ctx, int32_t diag_kind, const BqsAppBuf *msg_buf) {
    const char *msg = (msg_buf && msg_buf->data && msg_buf->len > 0)
        ? (const char *)msg_buf->data
        : "host error";
    if (diag_kind == BQS_DIAG_STACK_OVERFLOW) {
        return JS_ThrowRangeError(ctx, "%s", msg);
    }
    if (diag_kind == BQS_DIAG_SYNTAX) {
        return JS_ThrowSyntaxError(ctx, "%s", msg);
    }
    if (diag_kind == BQS_DIAG_MEMORY_LIMIT) {
        return JS_ThrowOutOfMemory(ctx);
    }
    if (strncmp(msg, "TypeError: ", 11) == 0) {
        return JS_ThrowTypeError(ctx, "%s", msg + 11);
    }
    if (strncmp(msg, "RangeError: ", 12) == 0) {
        return JS_ThrowRangeError(ctx, "%s", msg + 12);
    }
    JSValue err = JS_NewError(ctx);
    if (JS_IsException(err)) {
        return JS_EXCEPTION;
    }
    JSValue jmsg = JS_NewStringLen(ctx, msg, msg_buf ? msg_buf->len : strlen(msg));
    if (JS_IsException(jmsg)) {
        JS_FreeValue(ctx, err);
        return JS_EXCEPTION;
    }
    JS_SetPropertyStr(ctx, err, "message", jmsg);
    return JS_Throw(ctx, err);
}

static void bqs_app_frame_free_temps(BqsAppVm *vm, BqsAppDispatchFrame *frame) {
    bqs_app_val_free(vm, frame->req_receiver);
    frame->req_receiver = BQS_APP_VAL_UNDEFINED;
    if (frame->req_args) {
        for (uint32_t i = 0; i < frame->req_argc; i++) {
            bqs_app_val_free(vm, frame->req_args[i]);
        }
        if (frame->req_args != frame->inline_args) {
            free(frame->req_args);
        }
        frame->req_args = NULL;
        frame->req_argc = 0;
    }
    bqs_app_buf_free(&frame->req_name);
    frame->req_name_view = NULL;
    frame->req_name_view_len = 0;
    bqs_app_buf_free(&frame->req_payload);
    frame->req_payload_view = NULL;
    frame->req_payload_view_len = 0;
    bqs_app_buf_free(&frame->reply_payload);
    frame->reply_payload_view = NULL;
    frame->reply_payload_view_len = 0;
}

static JSValue bqs_app_dispatch_trampoline(
    BqsAppVm *vm,
    JSContext *ctx,
    int32_t req_kind,
    uint32_t class_id,
    uint64_t host_id,
    uint32_t member_id,
    JSValueConst receiver,
    int argc,
    JSValueConst *argv,
    const char *name,
    size_t name_len,
    const uint8_t *payload,
    size_t payload_len,
    BqsAppClassInfo *ctor_cls,
    JSValueConst ctor_new_target) {
    if (atomic_load_explicit(&vm->finalizing_depth, memory_order_acquire) > 0) {
        return JS_ThrowTypeError(ctx, "cannot re-enter host dispatch during GC finalization");
    }
    if (bqs_app_is_oom_internal(vm)) {
        return JS_ThrowOutOfMemory(ctx);
    }
    if (bqs_app_is_stopped_internal(vm)) {
        return JS_ThrowInternalError(ctx, "VM stopped");
    }

    BqsAppDispatchFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.prev = vm->active_frame;
    frame.req_kind = req_kind;
    frame.req_class_id = class_id;
    frame.req_host_id = host_id;
    frame.req_member_id = member_id;
    frame.req_receiver = bqs_app_val_insert(vm, JS_DupValue(ctx, receiver));
    if (argc > 0 && argv) {
        if ((size_t)argc <= 8u) {
            frame.req_args = frame.inline_args;
        } else {
            frame.req_args = (uint64_t *)calloc((size_t)argc, sizeof(uint64_t));
            if (!frame.req_args) {
                bqs_app_frame_free_temps(vm, &frame);
                bqs_app_trip_oom(vm);
                return JS_ThrowOutOfMemory(ctx);
            }
        }
        frame.req_argc = (uint32_t)argc;
        for (int i = 0; i < argc; i++) {
            frame.req_args[i] = bqs_app_val_insert(vm, JS_DupValue(ctx, argv[i]));
        }
    }
    if (name && name_len > 0) {
        /* Zero-copy view: name stays alive for the entire suspended dispatch frame. */
        frame.req_name_view = name;
        frame.req_name_view_len = name_len;
    }
    if (payload && payload_len > 0) {
        if (req_kind == BQS_APP_CALL_PACKED_OP) {
            /* Zero-copy view: ArrayBuffer stays rooted on this suspended coroutine stack. */
            frame.req_payload_view = payload;
            frame.req_payload_view_len = payload_len;
        } else if (!bqs_app_buf_set(&frame.req_payload, payload, payload_len)) {
            bqs_app_frame_free_temps(vm, &frame);
            bqs_app_trip_oom(vm);
            return JS_ThrowOutOfMemory(ctx);
        }
    }

    vm->active_frame = &frame;
    vm->dispatch_depth++;
    vm->status = BQS_APP_STATUS_NEED_DISPATCH;
    bqs_app_service_nested_loop(vm);
    vm->dispatch_depth--;
    vm->active_frame = frame.prev;

    if (vm->abort_flag || bqs_app_is_stopped_internal(vm)) {
        bqs_app_frame_free_temps(vm, &frame);
        return JS_ThrowInternalError(ctx, "VM stopped");
    }
    if (bqs_app_is_oom_internal(vm)) {
        bqs_app_frame_free_temps(vm, &frame);
        return JS_ThrowOutOfMemory(ctx);
    }

    JSValue ret = JS_UNDEFINED;
    if (frame.reply_kind == BQS_APP_REPLY_VALUE) {
        ret = bqs_app_val_take_reply(vm, &frame, frame.reply_val_or_host_id);
    } else if (frame.reply_kind == BQS_APP_REPLY_CONSTRUCTED) {
        if (ctor_cls) {
            JSValue proto_override = JS_UNDEFINED;
            if (JS_IsObject(ctor_new_target) && !JS_IsStrictEqual(ctx, ctor_new_target, ctor_cls->ctor)) {
                proto_override = JS_GetPropertyStr(ctx, ctor_new_target, "prototype");
                if (JS_IsException(proto_override)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                    proto_override = JS_UNDEFINED;
                }
            }
            ret = bqs_app_create_native_js_object(vm, ctx, ctor_cls, proto_override, frame.reply_val_or_host_id);
            JS_FreeValue(ctx, proto_override);
        } else {
            ret = JS_ThrowTypeError(ctx, "Constructed reply is only valid in a class constructor");
        }
    } else if (frame.reply_kind == BQS_APP_REPLY_BYTES) {
        const uint8_t *rp = frame.reply_payload_view ? frame.reply_payload_view : frame.reply_payload.data;
        size_t rlen = frame.reply_payload_view ? frame.reply_payload_view_len : frame.reply_payload.len;
        ret = JS_NewUint8ArrayCopy(ctx, rp, rlen);
    } else {
        ret = bqs_app_throw_reply_diag(ctx, frame.reply_diag_kind, &frame.reply_payload);
    }

    bqs_app_frame_free_temps(vm, &frame);
    return ret;
}

static JSValue bqs_app_ctor_trampoline(
    JSContext *ctx,
    JSValueConst new_target,
    int argc,
    JSValueConst *argv,
    int magic) {
    BqsAppVm *vm = (BqsAppVm *)JS_GetContextOpaque(ctx);
    if (!vm) {
        return JS_ThrowInternalError(ctx, "VM unavailable");
    }
    BqsAppClassInfo *cls = bqs_app_find_class(vm, (uint32_t)magic);
    if (!cls) {
        return JS_ThrowTypeError(ctx, "unknown native class");
    }
    if (!cls->constructible) {
        return JS_ThrowTypeError(ctx, "Illegal constructor: %s", cls->name);
    }
    return bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_CONSTRUCT, cls->ext_id, 0, 0,
        new_target, argc, argv,
        cls->name, strlen(cls->name),
        NULL, 0, cls, new_target);
}

static JSValue bqs_app_member_trampoline(
    JSContext *ctx,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int magic,
    void *opaque) {
    (void)magic;
    BqsAppVm *vm = (BqsAppVm *)JS_GetContextOpaque(ctx);
    BqsAppMemberMeta *meta = (BqsAppMemberMeta *)opaque;
    if (!vm || !meta) {
        return JS_ThrowInternalError(ctx, "VM unavailable");
    }
    uint64_t host_id = 0;
    if (!meta->is_static) {
        BqsAppClassInfo *cls = bqs_app_find_class(vm, meta->class_id);
        if (!cls) {
            return JS_ThrowTypeError(ctx, "unknown native class");
        }
        BqsAppNativeData *data = (BqsAppNativeData *)JS_GetOpaque(this_val, cls->qjs_id);
        if (!data) {
            return JS_ThrowTypeError(ctx, "Illegal invocation: receiver is not an instance of %s", cls->name);
        }
        host_id = data->host_id;
    }
    JSValueConst recv = meta->is_static ? JS_UNDEFINED : this_val;
    return bqs_app_dispatch_trampoline(
        vm, ctx, meta->call_kind, meta->class_id, host_id, meta->member_id,
        recv, argc, argv,
        meta->name, meta->name ? strlen(meta->name) : 0,
        NULL, 0, NULL, JS_UNDEFINED);
}

static JSValue bqs_app_class_call(
    JSContext *ctx,
    JSValueConst func_obj,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv,
    int flags) {
    (void)flags;
    BqsAppVm *vm = (BqsAppVm *)JS_GetContextOpaque(ctx);
    if (!vm) {
        return JS_ThrowInternalError(ctx, "VM unavailable");
    }
    JSClassID cid = 0;
    BqsAppNativeData *data = (BqsAppNativeData *)JS_GetAnyOpaque(func_obj, &cid);
    if (!data) {
        return JS_ThrowTypeError(ctx, "Illegal callable native object");
    }
    BqsAppClassInfo *cls = bqs_app_find_class(vm, data->class_id);
    const char *cname = cls ? cls->name : "";
    return bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_CALL, data->class_id, data->host_id, 0,
        this_val, argc, argv,
        cname, strlen(cname),
        NULL, 0, NULL, JS_UNDEFINED);
}

/* JS -> Host binary packed ops hook: globalThis.__bjs_submit_ops(uint8Array) */
static JSValue bqs_app_js_submit_ops(
    JSContext *ctx,
    JSValueConst this_val,
    int argc,
    JSValueConst *argv) {
    BqsAppVm *vm = (BqsAppVm *)JS_GetContextOpaque(ctx);
    if (!vm) {
        return JS_ThrowInternalError(ctx, "VM unavailable");
    }
    const uint8_t *ptr = NULL;
    size_t len = 0;
    JSValue ab_guard = JS_UNDEFINED;
    if (argc > 0) {
        if (JS_IsArrayBuffer(argv[0])) {
            ptr = JS_GetArrayBuffer(ctx, &len, argv[0]);
            if (JS_HasException(ctx)) {
                return JS_EXCEPTION;
            }
        } else if (JS_GetTypedArrayType(argv[0]) >= 0 || JS_IsDataView(argv[0])) {
            size_t off = 0, blen = 0, bpe = 0;
            ab_guard = JS_GetTypedArrayBuffer(ctx, argv[0], &off, &blen, &bpe);
            if (JS_IsException(ab_guard)) {
                return JS_EXCEPTION;
            }
            size_t ab_sz = 0;
            uint8_t *ab_ptr = JS_GetArrayBuffer(ctx, &ab_sz, ab_guard);
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, ab_guard);
                return JS_EXCEPTION;
            }
            if (ab_ptr && off <= ab_sz && blen <= ab_sz - off) {
                ptr = ab_ptr + off;
                len = blen;
            }
        } else {
            return JS_ThrowTypeError(ctx, "__bjs_submit_ops expects a Uint8Array or ArrayBuffer");
        }
    }
    JSValue ret = bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_PACKED_OP, 0, 0, 0,
        this_val, 0, NULL,
        NULL, 0, ptr, len, NULL, JS_UNDEFINED);
    JS_FreeValue(ctx, ab_guard);
    return ret;
}

JSValue bqs_app_dispatch_packed_ops_raw(
    struct BqsAppVm *vm,
    JSContext *ctx,
    const uint8_t *data,
    size_t len) {
    if (!vm || !ctx) {
        return JS_ThrowInternalError(ctx, "VM unavailable");
    }
    return bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_PACKED_OP, 0, 0, 0,
        JS_UNDEFINED, 0, NULL,
        NULL, 0, data, len, NULL, JS_UNDEFINED);
}

/* ---------- Promise Rejection Tracker ---------- */

static void bqs_app_rejection_tracker(
    JSContext *ctx,
    JSValueConst promise,
    JSValueConst reason,
    bool is_handled,
    void *opaque) {
    BqsAppVm *vm = (BqsAppVm *)opaque;
    if (!vm || vm->tearing_down) {
        return;
    }
    uintptr_t key = (uintptr_t)JS_VALUE_GET_PTR(promise);
    if (is_handled) {
        for (size_t i = 0; i < vm->rejections_len; i++) {
            if (vm->rejections[i].key == key) {
                JS_FreeValue(ctx, vm->rejections[i].promise);
                JS_FreeValue(ctx, vm->rejections[i].reason);
                for (size_t j = i + 1; j < vm->rejections_len; j++) {
                    vm->rejections[j - 1] = vm->rejections[j];
                }
                vm->rejections_len--;
                return;
            }
        }
        return;
    }
    if (JS_IsUncatchableError(reason) || bqs_app_is_oom_internal(vm)) {
        return;
    }
    if (vm->rejections_len == vm->rejections_cap) {
        size_t nc = vm->rejections_cap ? vm->rejections_cap * 2 : 16;
        BqsAppRejectionItem *nr = (BqsAppRejectionItem *)realloc(
            vm->rejections, nc * sizeof(BqsAppRejectionItem));
        if (!nr) {
            return;
        }
        vm->rejections = nr;
        vm->rejections_cap = nc;
    }
    vm->rejections[vm->rejections_len].key = key;
    vm->rejections[vm->rejections_len].promise = JS_DupValue(ctx, promise);
    vm->rejections[vm->rejections_len].reason = JS_DupValue(ctx, reason);
    vm->rejections_len++;
}

/* ---------- Bytecode Helpers (Dynamic Import Detection + Version Header) ---------- */

static bool bqs_app_has_dynamic_import(const char *src, size_t len) {
    for (size_t i = 0; i + 6 <= len; i++) {
        if (memcmp(src + i, "import", 6) != 0) {
            continue;
        }
        size_t p = i + 6;
        for (;;) {
            /* Skip ASCII whitespace and UTF-8 BOM (EF BB BF) */
            while (p < len) {
                unsigned char c = (unsigned char)src[p];
                if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v') {
                    p++;
                } else if (c == 0xEF && p + 2 < len &&
                           (unsigned char)src[p + 1] == 0xBB &&
                           (unsigned char)src[p + 2] == 0xBF) {
                    p += 3;
                } else {
                    break;
                }
            }
            if (p + 1 < len && src[p] == '/' && src[p + 1] == '*') {
                p += 2;
                bool closed = false;
                while (p + 1 < len) {
                    if (src[p] == '*' && src[p + 1] == '/') {
                        p += 2;
                        closed = true;
                        break;
                    }
                    p++;
                }
                if (!closed) {
                    break;
                }
            } else if (p + 1 < len && src[p] == '/' && src[p + 1] == '/') {
                p += 2;
                while (p < len) {
                    unsigned char c = (unsigned char)src[p];
                    if (c == '\n' || c == '\r') {
                        p++;
                        break;
                    }
                    /* UTF-8 U+2028 (E2 80 A8) and U+2029 (E2 80 A9) */
                    if (c == 0xE2 && p + 2 < len &&
                        (unsigned char)src[p + 1] == 0x80 &&
                        ((unsigned char)src[p + 2] == 0xA8 || (unsigned char)src[p + 2] == 0xA9)) {
                        p += 3;
                        break;
                    }
                    p++;
                }
            } else {
                if (p < len && src[p] == '(') {
                    return true;
                }
                break;
            }
        }
    }
    return false;
}

static bool bqs_app_parse_bytecode_header(
    const uint8_t *bytes,
    size_t len,
    const uint8_t **out_body,
    size_t *out_body_len,
    bool *out_is_module,
    BqsAppBuf *err_msg) {
    /* Header: 4B magic + 1B strip + 2B ver_len + ver_bytes + 1B is_module */
    if (!bytes || len < 8) {
        if (err_msg) bqs_app_buf_set_cstr(err_msg, "bytecode buffer is too short or missing BQBC header");
        return false;
    }
    if (memcmp(bytes, BQS_APP_BYTECODE_MAGIC, 4) != 0) {
        if (err_msg) bqs_app_buf_set_cstr(err_msg, "invalid bytecode magic header");
        return false;
    }
    uint16_t vlen = bqs_app_read_u16_le(bytes + 5);
    size_t hdr_len = 7u + (size_t)vlen + 1u;
    if (len < hdr_len) {
        if (err_msg) bqs_app_buf_set_cstr(err_msg, "truncated bytecode version header");
        return false;
    }
    size_t exp_len = strlen(BQS_APP_BYTECODE_VERSION);
    if ((size_t)vlen != exp_len || memcmp(bytes + 7, BQS_APP_BYTECODE_VERSION, exp_len) != 0) {
        if (err_msg) {
            bqs_app_buf_set_cstr(err_msg, "bytecode version mismatch: expected " BQS_APP_BYTECODE_VERSION);
        }
        return false;
    }
    *out_is_module = (bytes[7u + vlen] != 0);
    *out_body = bytes + hdr_len;
    *out_body_len = len - hdr_len;
    return true;
}

/* ---------- Chunk Table & Module Loader (with HMR generations) ---------- */

static BqsAppChunk *bqs_app_find_chunk(BqsAppVm *vm, const char *spec) {
    for (size_t i = 0; i < vm->chunks_len; i++) {
        if (strcmp(vm->chunks[i].spec, spec) == 0) {
            return &vm->chunks[i];
        }
    }
    return NULL;
}

static BqsAppChunk *bqs_app_get_or_add_chunk(BqsAppVm *vm, const char *spec) {
    BqsAppChunk *c = bqs_app_find_chunk(vm, spec);
    if (c) {
        return c;
    }
    if (vm->chunks_len == vm->chunks_cap) {
        size_t nc = vm->chunks_cap ? vm->chunks_cap * 2 : 16;
        BqsAppChunk *na = (BqsAppChunk *)realloc(vm->chunks, nc * sizeof(BqsAppChunk));
        if (!na) {
            bqs_app_trip_oom(vm);
            return NULL;
        }
        vm->chunks = na;
        vm->chunks_cap = nc;
    }
    c = &vm->chunks[vm->chunks_len];
    memset(c, 0, sizeof(*c));
    size_t slen = strlen(spec);
    c->spec = (char *)malloc(slen + 1);
    if (!c->spec) {
        bqs_app_trip_oom(vm);
        return NULL;
    }
    memcpy(c->spec, spec, slen + 1);
    vm->chunks_len++;
    return c;
}

static void bqs_app_strip_hmr_suffix(const char *name, BqsAppBuf *out) {
    bqs_app_buf_clear(out);
    if (!name) return;
    const char *marker = strstr(name, "#hmr=");
    size_t len = marker ? (size_t)(marker - name) : strlen(name);
    bqs_app_buf_set(out, name, len);
}

static void bqs_app_format_hmr_name(const char *logical_spec, uint64_t gen, BqsAppBuf *out) {
    bqs_app_buf_set_cstr(out, logical_spec);
    if (gen > 0) {
        char suf[32];
        int n = snprintf(suf, sizeof(suf), "#hmr=%llu", (unsigned long long)gen);
        if (n > 0) {
            bqs_app_buf_append(out, suf, (size_t)n);
        }
    }
}

static bool bqs_app_normalize_rel(const char *base, const char *rel, BqsAppBuf *out) {
    bqs_app_buf_clear(out);
    bool base_dot_slash = (base[0] == '.' && base[1] == '/');
    const char *last_slash = strrchr(base, '/');
    size_t dir_len = last_slash ? (size_t)(last_slash - base) : 0;

    char *combined = NULL;
    size_t rel_len = strlen(rel);
    if (dir_len == 0) {
        combined = (char *)malloc(rel_len + 1);
        if (!combined) return false;
        memcpy(combined, rel, rel_len + 1);
    } else {
        size_t start = base_dot_slash ? 2 : 0;
        size_t sub_len = dir_len > start ? dir_len - start : 0;
        combined = (char *)malloc(sub_len + 1 + rel_len + 1);
        if (!combined) return false;
        if (sub_len > 0) {
            memcpy(combined, base + start, sub_len);
            combined[sub_len] = '/';
            memcpy(combined + sub_len + 1, rel, rel_len + 1);
        } else {
            memcpy(combined, rel, rel_len + 1);
        }
    }

    const char **segs = NULL;
    size_t seg_count = 0, seg_cap = 0;
    char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t slen = (size_t)(p - start);
        if (*p == '/') *p++ = '\0';
        if (slen == 1 && start[0] == '.') continue;
        if (slen == 2 && start[0] == '.' && start[1] == '.') {
            if (seg_count > 0) seg_count--;
            continue;
        }
        if (seg_count == seg_cap) {
            size_t nc = seg_cap ? seg_cap * 2 : 8;
            const char **ns = (const char **)realloc(segs, nc * sizeof(const char *));
            if (!ns) {
                free(segs);
                free(combined);
                return false;
            }
            segs = ns;
            seg_cap = nc;
        }
        segs[seg_count++] = start;
    }

    if (seg_count == 0) {
        free(segs);
        free(combined);
        return false;
    }
    if (base_dot_slash) {
        bqs_app_buf_append(out, "./", 2);
    }
    for (size_t i = 0; i < seg_count; i++) {
        if (i > 0) bqs_app_buf_append(out, "/", 1);
        bqs_app_buf_append_cstr(out, segs[i]);
    }
    free(segs);
    free(combined);
    return true;
}

static char *bqs_app_module_normalize(
    JSContext *ctx,
    const char *base_name,
    const char *name,
    void *opaque) {
    BqsAppVm *vm = (BqsAppVm *)opaque;
    BqsAppBuf logical = { 0 };
    if (name[0] == '.' && (name[1] == '/' || (name[1] == '.' && name[2] == '/'))) {
        BqsAppBuf clean_base = { 0 };
        bqs_app_strip_hmr_suffix(base_name ? base_name : "", &clean_base);
        if (!bqs_app_normalize_rel(clean_base.data ? (const char *)clean_base.data : "", name, &logical)) {
            bqs_app_buf_set_cstr(&logical, name);
        }
        bqs_app_buf_free(&clean_base);
    } else {
        bqs_app_buf_set_cstr(&logical, name);
    }

    const char *cand = logical.data ? (const char *)logical.data : name;
    BqsAppChunk *chunk = bqs_app_find_chunk(vm, cand);
    if (!chunk && cand[0] == '.' && cand[1] == '/') {
        chunk = bqs_app_find_chunk(vm, cand + 2);
        if (chunk) {
            cand = chunk->spec;
        }
    } else if (!chunk) {
        BqsAppBuf alt = { 0 };
        bqs_app_buf_append(&alt, "./", 2);
        bqs_app_buf_append_cstr(&alt, cand);
        chunk = bqs_app_find_chunk(vm, (const char *)alt.data);
        if (chunk) {
            cand = chunk->spec;
        }
        bqs_app_buf_free(&alt);
    }

    BqsAppBuf final_name = { 0 };
    bqs_app_format_hmr_name(cand, chunk ? chunk->generation : 0, &final_name);
    char *res = js_strdup(ctx, final_name.data ? (const char *)final_name.data : name);
    bqs_app_buf_free(&final_name);
    bqs_app_buf_free(&logical);
    return res;
}

static JSModuleDef *bqs_app_compile_or_read_chunk_module(
    BqsAppVm *vm,
    JSContext *ctx,
    const char *effective_name,
    const uint8_t *payload,
    size_t payload_len,
    bool is_bytecode) {
    if (is_bytecode) {
        const uint8_t *bc_body = NULL;
        size_t bc_len = 0;
        bool is_mod = false;
        BqsAppBuf err = { 0 };
        if (!bqs_app_parse_bytecode_header(payload, payload_len, &bc_body, &bc_len, &is_mod, &err)) {
            JS_ThrowSyntaxError(ctx, "%s", err.data ? (const char *)err.data : "invalid bytecode");
            bqs_app_buf_free(&err);
            return NULL;
        }
        bqs_app_buf_free(&err);
        JSValue obj = JS_ReadObject(ctx, bc_body, bc_len, JS_READ_OBJ_BYTECODE);
        if (JS_IsException(obj)) {
            return NULL;
        }
        if (!JS_IsModule(obj)) {
            JS_FreeValue(ctx, obj);
            JS_ThrowTypeError(ctx, "chunk bytecode for `%s` is not an ES module", effective_name);
            return NULL;
        }
        if (JS_ResolveModule(ctx, obj) < 0) {
            /* NEVER JS_FreeValue on JS_TAG_MODULE; JS_ResolveModule cleaned up. */
            return NULL;
        }
        return (JSModuleDef *)JS_VALUE_GET_PTR(obj);
    }

    /* Source module: ensure NUL-terminated copy for JS_Eval. */
    char *src_copy = (char *)malloc(payload_len + 1);
    if (!src_copy) {
        bqs_app_trip_oom(vm);
        JS_ThrowOutOfMemory(ctx);
        return NULL;
    }
    if (payload_len > 0 && payload) {
        memcpy(src_copy, payload, payload_len);
    }
    src_copy[payload_len] = '\0';
    JSValue val = JS_Eval(ctx, src_copy, payload_len, effective_name,
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    free(src_copy);
    if (JS_IsException(val)) {
        return NULL;
    }
    if (!JS_IsModule(val)) {
        JS_FreeValue(ctx, val);
        JS_ThrowInternalError(ctx, "expected module for `%s`", effective_name);
        return NULL;
    }
    /* QuickJS owns JSModuleDef in ctx->loaded_modules; NEVER JS_FreeValue(JS_TAG_MODULE). */
    return (JSModuleDef *)JS_VALUE_GET_PTR(val);
}

static JSModuleDef *bqs_app_module_loader(
    JSContext *ctx,
    const char *module_name,
    void *opaque) {
    BqsAppVm *vm = (BqsAppVm *)opaque;
    BqsAppBuf logical = { 0 };
    bqs_app_strip_hmr_suffix(module_name, &logical);
    const char *logical_spec = logical.data ? (const char *)logical.data : module_name;

    BqsAppChunk *chunk = bqs_app_find_chunk(vm, logical_spec);
    if (chunk && chunk->mod_def) {
        bqs_app_buf_free(&logical);
        return chunk->mod_def;
    }
    if (chunk && chunk->has_payload) {
        JSModuleDef *m = bqs_app_compile_or_read_chunk_module(
            vm, ctx, module_name, chunk->payload, chunk->payload_len, chunk->is_bytecode);
        if (m) {
            chunk->mod_def = m;
        }
        bqs_app_buf_free(&logical);
        return m;
    }

    /* Fall back to synchronous ModuleResolve dispatch into Blood host. */
    JSValue resolved = bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_MODULE_RESOLVE, 0, 0, 0,
        JS_UNDEFINED, 0, NULL,
        logical_spec, strlen(logical_spec),
        NULL, 0, NULL, JS_UNDEFINED);
    bqs_app_buf_free(&logical);
    if (JS_IsException(resolved)) {
        return NULL;
    }
    JSModuleDef *m = NULL;
    if (JS_IsString(resolved)) {
        size_t slen = 0;
        const char *s = JS_ToCStringLen(ctx, &slen, resolved);
        if (s) {
            m = bqs_app_compile_or_read_chunk_module(vm, ctx, module_name, (const uint8_t *)s, slen, false);
            JS_FreeCString(ctx, s);
        }
    } else if (JS_GetTypedArrayType(resolved) >= 0 || JS_IsArrayBuffer(resolved)) {
        size_t blen = 0, off = 0, bpe = 0;
        if (JS_IsArrayBuffer(resolved)) {
            uint8_t *p = JS_GetArrayBuffer(ctx, &blen, resolved);
            if (p) {
                bool is_bc = (blen >= 4 && memcmp(p, BQS_APP_BYTECODE_MAGIC, 4) == 0);
                m = bqs_app_compile_or_read_chunk_module(vm, ctx, module_name, p, blen, is_bc);
            }
        } else {
            JSValue ab = JS_GetTypedArrayBuffer(ctx, resolved, &off, &blen, &bpe);
            if (!JS_IsException(ab)) {
                size_t ab_sz = 0;
                uint8_t *p = JS_GetArrayBuffer(ctx, &ab_sz, ab);
                if (p && off <= ab_sz && blen <= ab_sz - off) {
                    const uint8_t *slice = p + off;
                    bool is_bc = (blen >= 4 && memcmp(slice, BQS_APP_BYTECODE_MAGIC, 4) == 0);
                    m = bqs_app_compile_or_read_chunk_module(vm, ctx, module_name, slice, blen, is_bc);
                }
                JS_FreeValue(ctx, ab);
            }
        }
    } else {
        JS_ThrowReferenceError(ctx, "unknown module `%s`", module_name);
    }
    JS_FreeValue(ctx, resolved);
    return m;
}

/* ---------- Tier 2 Hardening Script (zero legacy identifiers) ---------- */

static const char *BQS_APP_HARDEN_SOURCE =
"(() => {\n"
"  \"use strict\";\n"
"  const deny = (label) => function () {\n"
"    throw new TypeError(label + \" is disabled in hardened mode\");\n"
"  };\n"
"  const replace = (fn, value, tamed = false) => {\n"
"    Object.defineProperty(Object.getPrototypeOf(fn), \"constructor\", {\n"
"      value, writable: tamed, enumerable: false, configurable: tamed,\n"
"    });\n"
"  };\n"
"  const blocked = deny(\"the Function constructor\");\n"
"  blocked.prototype = Function.prototype;\n"
"  replace(function () {}, blocked, true);\n"
"  replace(async function () {}, deny(\"the AsyncFunction constructor\"));\n"
"  replace(function* () {}, deny(\"the GeneratorFunction constructor\"));\n"
"  replace(async function* () {}, deny(\"the AsyncGeneratorFunction constructor\"));\n"
"  Object.defineProperty(globalThis, \"Function\", { value: blocked, writable: false, configurable: false });\n"
"  delete globalThis.eval;\n"
"  const tamed = [\n"
"    \"constructor\", \"toString\", \"toLocaleString\", \"valueOf\", \"hasOwnProperty\", \"isPrototypeOf\",\n"
"    \"propertyIsEnumerable\", \"toJSON\",\n"
"  ];\n"
"  const tame = (proto) => {\n"
"    for (const name of tamed) {\n"
"      const d = Object.getOwnPropertyDescriptor(proto, name);\n"
"      if (!d || !(\"value\" in d) || !d.writable) continue;\n"
"      const value = d.value;\n"
"      Object.defineProperty(proto, name, {\n"
"        get() { return value; },\n"
"        set(v) {\n"
"          if (this === proto) throw new TypeError(`Cannot assign to read only property '${name}'`);\n"
"          Object.defineProperty(this, name, { value: v, writable: true, enumerable: true, configurable: true });\n"
"        },\n"
"        enumerable: d.enumerable,\n"
"        configurable: false,\n"
"      });\n"
"    }\n"
"  };\n"
"  const protos = [\n"
"    Object.prototype, Array.prototype, Function.prototype, String.prototype, Number.prototype,\n"
"    Boolean.prototype, Symbol.prototype, RegExp.prototype, Map.prototype, Set.prototype,\n"
"    WeakMap.prototype, WeakSet.prototype, Object.getPrototypeOf(Uint8Array.prototype),\n"
"  ];\n"
"  if (typeof Promise === \"function\") protos.push(Promise.prototype);\n"
"  if (typeof Date === \"function\") protos.push(Date.prototype);\n"
"  for (const proto of protos) {\n"
"    if (proto) { tame(proto); Object.freeze(proto); }\n"
"  }\n"
"})();\n";

/* ---------- Worker Operations Implementation ---------- */

static bool bqs_app_check_alive(BqsAppVm *vm) {
    if (bqs_app_is_oom_internal(vm)) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return false;
    }
    if (bqs_app_is_stopped_internal(vm)) {
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED, "VM execution stopped");
        vm->status = BQS_APP_STATUS_ERR;
        return false;
    }
    return true;
}

static void bqs_app_do_setup(BqsAppVm *vm) {
    JSRuntime *rt = JS_NewRuntime2(&BQS_APP_MALLOC_FUNCS, vm);
    if (!rt) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "failed to create QuickJS runtime");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->rt = rt;
    if (!bqs_app_states_insert(rt, vm)) {
        JS_FreeRuntime(rt);
        vm->rt = NULL;
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "failed to register VM runtime state");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    size_t max_safe_stack = (vm->fiber_reserve > BQS_APP_STACK_HEADROOM)
        ? (vm->fiber_reserve - BQS_APP_STACK_HEADROOM)
        : BQS_APP_SETUP_STACK_MIN;
    size_t eff_stack = vm->stack_limit;
    if (eff_stack > max_safe_stack) {
        eff_stack = max_safe_stack;
    }
    size_t setup_stack = eff_stack > BQS_APP_SETUP_STACK_MIN ? eff_stack : BQS_APP_SETUP_STACK_MIN;
    JS_SetMaxStackSize(rt, setup_stack);
    JS_UpdateStackTop(rt);
    {
        /* Raise default GC threshold from 256 KiB to 16 MiB (capped to memory_limit / 4
         * for tight memory ceilings, floor 256 KiB) to avoid 10-40ms GC pauses on large bundles. */
        size_t gc_thresh = 16u * 1024u * 1024u;
        if (vm->memory_limit > 0 && gc_thresh > vm->memory_limit / 4u) {
            gc_thresh = vm->memory_limit / 4u;
            if (gc_thresh < 256u * 1024u) {
                gc_thresh = 256u * 1024u;
            }
        }
        JS_SetGCThreshold(rt, gc_thresh);
    }
    JS_SetInterruptHandler(rt, bqs_app_interrupt_handler, vm);
    JS_SetHostPromiseRejectionTracker(rt, bqs_app_rejection_tracker, vm);
    JS_SetModuleLoaderFunc(rt, bqs_app_module_normalize, bqs_app_module_loader, vm);

    JSContext *ctx = JS_NewContextRaw(rt);
    if (!ctx) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "failed to create QuickJS context");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->ctx = ctx;
    JS_SetContextOpaque(ctx, vm);

    int ok = 0;
    ok |= JS_AddIntrinsicBaseObjects(ctx);
    ok |= JS_AddIntrinsicEval(ctx);
    ok |= JS_AddIntrinsicJSON(ctx);
    ok |= JS_AddIntrinsicRegExp(ctx);
    JS_AddIntrinsicRegExpCompiler(ctx);
    ok |= JS_AddIntrinsicMapSet(ctx);
    ok |= JS_AddIntrinsicTypedArrays(ctx);
    ok |= JS_AddIntrinsicPromise(ctx);
    if (vm->flags & BQS_APP_FLAG_DATE) ok |= JS_AddIntrinsicDate(ctx);
    if (vm->flags & BQS_APP_FLAG_PROXY) ok |= JS_AddIntrinsicProxy(ctx);
    if (vm->flags & BQS_APP_FLAG_BIGINT) ok |= JS_AddIntrinsicBigInt(ctx);
    if (vm->flags & BQS_APP_FLAG_WEAKREF) ok |= JS_AddIntrinsicWeakRef(ctx);
    if (vm->flags & BQS_APP_FLAG_DOM_EXCEPTION) ok |= JS_AddIntrinsicDOMException(ctx);
    if (vm->flags & BQS_APP_FLAG_ATOB) ok |= JS_AddIntrinsicAToB(ctx);
    if (ok != 0) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "failed to initialize QuickJS intrinsics");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    JSValue global = JS_GetGlobalObject(ctx);
    if (!(vm->flags & BQS_APP_FLAG_PROMISES)) {
        JSAtom promise_atom = JS_NewAtom(ctx, "Promise");
        JS_DeleteProperty(ctx, global, promise_atom, 0);
        JS_FreeAtom(ctx, promise_atom);
    }
    if (!(vm->flags & BQS_APP_FLAG_BIGINT)) {
        JSAtom bigint_atom = JS_NewAtom(ctx, "BigInt");
        JS_DeleteProperty(ctx, global, bigint_atom, 0);
        JS_FreeAtom(ctx, bigint_atom);
    }
    if (!(vm->flags & BQS_APP_FLAG_DOM_EXCEPTION)) {
        JSAtom dom_atom = JS_NewAtom(ctx, "DOMException");
        JS_DeleteProperty(ctx, global, dom_atom, 0);
        JS_FreeAtom(ctx, dom_atom);
    }

    /* Expose binary packed-op trampoline helper for JS->Host batch submission. */
    JSValue submit_fn = JS_NewCFunction(ctx, bqs_app_js_submit_ops, "__bjs_submit_ops", 1);
    JS_DefinePropertyValueStr(ctx, global, "__bjs_submit_ops", submit_fn,
                              JS_PROP_CONFIGURABLE | JS_PROP_WRITABLE);
    JS_FreeValue(ctx, global);

    /* Install native C23 Solid 1.9 reactive classes & zero-JSON binary op writer. */
    if (!bqs_rx_install(vm, rt, ctx) || !bqs_ops_install(vm, rt, ctx)) {
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "failed to initialize native reactive/op bridges");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    if (vm->flags & BQS_APP_FLAG_HARDEN) {
        JSValue h = JS_Eval(ctx, BQS_APP_HARDEN_SOURCE, strlen(BQS_APP_HARDEN_SOURCE),
                            "<bquickjs-harden>", JS_EVAL_TYPE_GLOBAL);
        if (JS_IsException(h)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        JS_FreeValue(ctx, h);
    }

    JS_SetMaxStackSize(rt, eff_stack);
    vm->alloc_enforcing = true;
    if (vm->memory_limit > 0 && vm->alloc_used > vm->memory_limit) {
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "memory limit exceeded during VM initialization");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_teardown_on_worker(BqsAppVm *vm) {
    /* Exact teardown order:
     * 1. Set stopped/tearing_down
     * 2. Unregister rt from STATES & null JS_SetContextOpaque
     * 3. Disable rejection tracker
     * 4. Free all held JSValue roots, classes, and rejections
     * 5. Free JSContext
     * 6. Free JSRuntime
     */
    vm->tearing_down = true;
    atomic_store_explicit(&vm->stop_requested, 1, memory_order_release);

    if (vm->rt) {
        bqs_app_states_remove(vm->rt);
        JS_SetHostPromiseRejectionTracker(vm->rt, NULL, NULL);
    }
    if (vm->ctx) {
        JS_SetContextOpaque(vm->ctx, NULL);
    }

    if (vm->rx) {
        bqs_rx_free_all(vm->rx, vm->rt);
        vm->rx = NULL;
    }
    if (vm->ops) {
        bqs_ops_free(vm->ops, vm->rt);
        vm->ops = NULL;
    }

    if (vm->rt) {
        for (size_t i = 0; i < vm->vals_cap; i++) {
            if (vm->vals[i].occupied) {
                JS_FreeValueRT(vm->rt, vm->vals[i].val);
                vm->vals[i].val = JS_UNDEFINED;
                vm->vals[i].occupied = false;
            }
        }
        for (size_t i = 0; i < vm->classes_len; i++) {
            JS_FreeValueRT(vm->rt, vm->classes[i].proto);
            JS_FreeValueRT(vm->rt, vm->classes[i].ctor);
            vm->classes[i].proto = JS_UNDEFINED;
            vm->classes[i].ctor = JS_UNDEFINED;
        }
        for (size_t i = 0; i < vm->rejections_len; i++) {
            JS_FreeValueRT(vm->rt, vm->rejections[i].promise);
            JS_FreeValueRT(vm->rt, vm->rejections[i].reason);
        }
        vm->rejections_len = 0;
    }

    if (vm->ctx) {
        JS_FreeContext(vm->ctx);
        vm->ctx = NULL;
    }
    if (vm->rt) {
        JS_FreeRuntime(vm->rt);
        vm->rt = NULL;
    }
}

static void bqs_app_do_drain_microtasks(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    uint32_t max_jobs = vm->arg_u32_0;
    uint32_t executed = 0;
    bqs_app_budget_begin(vm);
    for (;;) {
        if (!JS_IsJobPending(vm->rt)) {
            bqs_app_budget_end(vm);
            if (!bqs_app_check_alive(vm)) return;
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        if (executed >= max_jobs) {
            bqs_app_budget_end(vm);
            if (!bqs_app_check_alive(vm)) return;
            vm->status = BQS_APP_STATUS_BUDGET_HIT;
            return;
        }
        JSContext *job_ctx = NULL;
        int rc = JS_ExecutePendingJob(vm->rt, &job_ctx);
        executed++;
        if (bqs_app_is_oom_internal(vm)) {
            if (job_ctx && JS_HasException(job_ctx)) JS_FreeValue(job_ctx, JS_GetException(job_ctx));
            bqs_app_budget_end(vm);
            bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (bqs_app_is_stopped_internal(vm) || vm->budget_tripped) {
            if (job_ctx && JS_HasException(job_ctx)) JS_FreeValue(job_ctx, JS_GetException(job_ctx));
            bool stopped = bqs_app_is_stopped_internal(vm);
            bqs_app_budget_end(vm);
            bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED,
                             stopped ? "VM execution stopped" : "call CPU budget exceeded");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (rc < 0) {
            JSContext *ectx = job_ctx ? job_ctx : vm->ctx;
            JSValue exc = JS_GetException(ectx);
            bqs_app_capture_exception(vm, ectx, exc);
            bqs_app_budget_end(vm);
            if (bqs_app_is_oom_internal(vm)) {
                vm->status = BQS_APP_STATUS_ERR;
            } else {
                vm->status = BQS_APP_STATUS_UNCAUGHT_JOB;
            }
            return;
        }
    }
}

static void bqs_app_do_drain_rejections(BqsAppVm *vm) {
    bqs_app_buf_clear(&vm->out_buf);
    uint32_t count = (uint32_t)vm->rejections_len;
    if (!bqs_app_buf_push_u32_le(&vm->out_buf, count)) {
        vm->res_u64 = 0;
        return;
    }
    JSContext *ctx = vm->ctx;
    for (size_t i = 0; i < vm->rejections_len; i++) {
        JSValue reason = vm->rejections[i].reason;
        BqsAppBuf msg = { 0 };
        BqsAppBuf stack = { 0 };
        bool has_stack = false;

        if (JS_IsError(reason)) {
            JSValue name_v = JS_GetPropertyStr(ctx, reason, "name");
            if (JS_IsException(name_v)) { JS_FreeValue(ctx, JS_GetException(ctx)); name_v = JS_UNDEFINED; }
            JSValue msg_v = JS_GetPropertyStr(ctx, reason, "message");
            if (JS_IsException(msg_v)) { JS_FreeValue(ctx, JS_GetException(ctx)); msg_v = JS_UNDEFINED; }
            JSValue stack_v = JS_GetPropertyStr(ctx, reason, "stack");
            if (JS_IsException(stack_v)) { JS_FreeValue(ctx, JS_GetException(ctx)); stack_v = JS_UNDEFINED; }
            size_t nlen = 0, mlen = 0, slen = 0;
            const char *ns = JS_IsString(name_v) ? JS_ToCStringLen(ctx, &nlen, name_v) : NULL;
            const char *ms = JS_IsString(msg_v) ? JS_ToCStringLen(ctx, &mlen, msg_v) : NULL;
            const char *ss = JS_IsString(stack_v) ? JS_ToCStringLen(ctx, &slen, stack_v) : NULL;
            if (ns && nlen > 0 && ms && mlen > 0) {
                bqs_app_buf_append_utf8_from_wtf8(&msg, (const uint8_t *)ns, nlen);
                bqs_app_buf_append_cstr(&msg, ": ");
                bqs_app_buf_append_utf8_from_wtf8(&msg, (const uint8_t *)ms, mlen);
            } else if (ms && mlen > 0) {
                bqs_app_buf_append_utf8_from_wtf8(&msg, (const uint8_t *)ms, mlen);
            } else if (ns && nlen > 0) {
                bqs_app_buf_append_utf8_from_wtf8(&msg, (const uint8_t *)ns, nlen);
            } else {
                bqs_app_buf_set_cstr(&msg, "Error");
            }
            if (ss && slen > 0) {
                bqs_app_buf_append_utf8_from_wtf8(&stack, (const uint8_t *)ss, slen);
                has_stack = true;
            }
            if (ns) JS_FreeCString(ctx, ns);
            if (ms) JS_FreeCString(ctx, ms);
            if (ss) JS_FreeCString(ctx, ss);
            JS_FreeValue(ctx, name_v);
            JS_FreeValue(ctx, msg_v);
            JS_FreeValue(ctx, stack_v);
        } else {
            size_t slen = 0;
            const char *s = JS_ToCStringLen(ctx, &slen, reason);
            if (s) {
                bqs_app_buf_append_utf8_from_wtf8(&msg, (const uint8_t *)s, slen);
                JS_FreeCString(ctx, s);
            } else {
                if (JS_HasException(ctx)) JS_FreeValue(ctx, JS_GetException(ctx));
                bqs_app_buf_set_cstr(&msg, "unhandled rejection");
            }
        }

        bqs_app_buf_push_u32_le(&vm->out_buf, (uint32_t)msg.len);
        if (msg.len > 0) bqs_app_buf_append(&vm->out_buf, msg.data, msg.len);
        bqs_app_buf_push_u8(&vm->out_buf, has_stack ? 1 : 0);
        bqs_app_buf_push_u32_le(&vm->out_buf, has_stack ? (uint32_t)stack.len : 0u);
        if (has_stack && stack.len > 0) bqs_app_buf_append(&vm->out_buf, stack.data, stack.len);

        bqs_app_buf_free(&msg);
        bqs_app_buf_free(&stack);
        JS_FreeValue(ctx, vm->rejections[i].promise);
        JS_FreeValue(ctx, vm->rejections[i].reason);
    }
    vm->rejections_len = 0;
    vm->res_u64 = (uint64_t)vm->out_buf.len;
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_register_class(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    const uint8_t *p = vm->arg_ptr_0;
    size_t len = vm->arg_len_0;
    size_t pos = 0;
    if (!p || len < 9) {
        bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "malformed native class descriptor");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    uint8_t cflags = p[pos++];
    bool callable = (cflags & 1u) != 0;
    bool constructible = (cflags & 2u) != 0;
    bool install_global = (cflags & 4u) != 0;
    uint32_t name_len = bqs_app_read_u32_le(p + pos);
    pos += 4;
    if (name_len == 0 || pos + name_len + 4 > len) {
        bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "native class name must not be empty");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    char *cname = (char *)malloc((size_t)name_len + 1);
    if (!cname) {
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    memcpy(cname, p + pos, name_len);
    cname[name_len] = '\0';
    pos += name_len;

    uint32_t member_count = bqs_app_read_u32_le(p + pos);
    pos += 4;

    if (vm->classes_len == vm->classes_cap) {
        size_t nc = vm->classes_cap ? vm->classes_cap * 2 : 16;
        if (nc > 32767) {
            free(cname);
            bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "too many native classes registered");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        BqsAppClassInfo *na = (BqsAppClassInfo *)realloc(vm->classes, nc * sizeof(BqsAppClassInfo));
        if (!na) {
            free(cname);
            bqs_app_trip_oom(vm);
            bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->classes = na;
        vm->classes_cap = nc;
    }

    JSContext *ctx = vm->ctx;
    JSClassID qjs_cid = 0;
    JS_NewClassID(vm->rt, &qjs_cid);

    uint32_t ext_id = (uint32_t)(vm->classes_len + 1);
    BqsAppClassInfo *cls = &vm->classes[vm->classes_len];
    memset(cls, 0, sizeof(*cls));
    cls->ext_id = ext_id;
    cls->qjs_id = qjs_cid;
    cls->name = cname;
    cls->callable = callable;
    cls->constructible = constructible;
    cls->proto = JS_UNDEFINED;
    cls->ctor = JS_UNDEFINED;

    JSClassDef def;
    memset(&def, 0, sizeof(def));
    def.class_name = cls->name;
    def.finalizer = bqs_app_class_finalizer;
    def.gc_mark = bqs_app_class_gc_mark;
    def.call = callable ? bqs_app_class_call : NULL;
    if (JS_NewClass(vm->rt, qjs_cid, &def) < 0) {
        free(cname);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "JS_NewClass failed");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    JSValue proto;
    if (callable) {
        JSValue fn_proto = JS_GetFunctionProto(ctx);
        proto = JS_NewObjectProto(ctx, fn_proto);
        JS_FreeValue(ctx, fn_proto);
    } else {
        proto = JS_NewObject(ctx);
    }
    if (JS_IsException(proto)) {
        free(cname);
        bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    JSCFunctionType ctor_ft;
    ctor_ft.constructor_magic = bqs_app_ctor_trampoline;
    JSValue ctor = JS_NewCFunction2(ctx, ctor_ft.generic, cls->name, 0,
                                    JS_CFUNC_constructor_magic, (int)ext_id);
    if (JS_IsException(ctor)) {
        JS_FreeValue(ctx, proto);
        free(cname);
        bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    JS_SetConstructor(ctx, ctor, proto);
    JS_SetClassProto(ctx, qjs_cid, JS_DupValue(ctx, proto));

    /* Track accessor coalescing (same name can have separate Getter + Setter). */
    typedef struct AccEntry {
        char *name;
        JSValue getter;
        JSValue setter;
    } AccEntry;
    AccEntry *accs = NULL;
    size_t accs_len = 0;

    size_t max_meta = (size_t)member_count * 2u + 1u;
    cls->members = (BqsAppMemberMeta **)calloc(max_meta, sizeof(BqsAppMemberMeta *));
    cls->members_len = 0;

    bool member_ok = true;
    for (uint32_t i = 0; i < member_count; i++) {
        if (pos + 13 > len) {
            member_ok = false;
            break;
        }
        uint8_t mkind = p[pos++];
        uint32_t member_id = bqs_app_read_u32_le(p + pos); pos += 4;
        uint32_t arity = bqs_app_read_u32_le(p + pos); pos += 4;
        uint32_t mname_len = bqs_app_read_u32_le(p + pos); pos += 4;
        if (pos + mname_len > len) {
            member_ok = false;
            break;
        }
        char *mname = (char *)malloc((size_t)mname_len + 1);
        if (!mname) {
            member_ok = false;
            bqs_app_trip_oom(vm);
            break;
        }
        if (mname_len > 0) memcpy(mname, p + pos, mname_len);
        mname[mname_len] = '\0';
        pos += mname_len;

        if (mkind == 0 || mkind == 4) {
            /* Method (0) or StaticMethod (4) */
            BqsAppMemberMeta *meta = (BqsAppMemberMeta *)calloc(1, sizeof(BqsAppMemberMeta));
            if (!meta) { free(mname); member_ok = false; bqs_app_trip_oom(vm); break; }
            meta->class_id = ext_id;
            meta->member_id = member_id;
            meta->call_kind = BQS_APP_CALL_METHOD;
            meta->is_static = (mkind == 4);
            meta->name = mname;
            cls->members[cls->members_len++] = meta;

            JSValue fn = JS_NewCClosure(ctx, bqs_app_member_trampoline, mname, NULL, (int)arity, 0, meta);
            if (JS_IsException(fn)) {
                member_ok = false;
                break;
            }
            JSAtom atom = JS_NewAtomLen(ctx, mname, mname_len);
            JSValue target = (mkind == 4) ? ctor : proto;
            JS_DefinePropertyValue(ctx, target, atom, fn, JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
            JS_FreeAtom(ctx, atom);
        } else {
            /* Getter (1), Setter (2), or GetterSetter (3) */
            bool has_get = (mkind == 1 || mkind == 3);
            bool has_set = (mkind == 2 || mkind == 3);
            size_t found = SIZE_MAX;
            for (size_t a = 0; a < accs_len; a++) {
                if (strcmp(accs[a].name, mname) == 0) {
                    found = a;
                    break;
                }
            }
            if (found == SIZE_MAX) {
                AccEntry *na = (AccEntry *)realloc(accs, (accs_len + 1) * sizeof(AccEntry));
                if (!na) { free(mname); member_ok = false; bqs_app_trip_oom(vm); break; }
                accs = na;
                found = accs_len++;
                accs[found].name = (char *)malloc((size_t)mname_len + 1);
                if (!accs[found].name) { free(mname); member_ok = false; bqs_app_trip_oom(vm); break; }
                memcpy(accs[found].name, mname, mname_len + 1);
                accs[found].getter = JS_UNDEFINED;
                accs[found].setter = JS_UNDEFINED;
            }
            if (has_get) {
                BqsAppMemberMeta *gmeta = (BqsAppMemberMeta *)calloc(1, sizeof(BqsAppMemberMeta));
                char *gname = (char *)malloc((size_t)mname_len + 1);
                if (!gmeta || !gname) {
                    free(gmeta); free(gname); free(mname); member_ok = false; bqs_app_trip_oom(vm); break;
                }
                memcpy(gname, mname, mname_len + 1);
                gmeta->class_id = ext_id;
                gmeta->member_id = member_id;
                gmeta->call_kind = BQS_APP_CALL_GETTER;
                gmeta->is_static = false;
                gmeta->name = gname;
                cls->members[cls->members_len++] = gmeta;

                JSValue gfn = JS_NewCClosure(ctx, bqs_app_member_trampoline, gname, NULL, 0, 0, gmeta);
                if (JS_IsException(gfn)) { free(mname); member_ok = false; break; }
                JS_FreeValue(ctx, accs[found].getter);
                accs[found].getter = gfn;
            }
            if (has_set) {
                BqsAppMemberMeta *smeta = (BqsAppMemberMeta *)calloc(1, sizeof(BqsAppMemberMeta));
                char *sname = (char *)malloc((size_t)mname_len + 1);
                if (!smeta || !sname) {
                    free(smeta); free(sname); free(mname); member_ok = false; bqs_app_trip_oom(vm); break;
                }
                memcpy(sname, mname, mname_len + 1);
                smeta->class_id = ext_id;
                smeta->member_id = member_id;
                smeta->call_kind = BQS_APP_CALL_SETTER;
                smeta->is_static = false;
                smeta->name = sname;
                cls->members[cls->members_len++] = smeta;

                JSValue sfn = JS_NewCClosure(ctx, bqs_app_member_trampoline, sname, NULL, 1, 0, smeta);
                if (JS_IsException(sfn)) { free(mname); member_ok = false; break; }
                JS_FreeValue(ctx, accs[found].setter);
                accs[found].setter = sfn;
            }
            free(mname);
        }
    }

    if (member_ok) {
        for (size_t a = 0; a < accs_len; a++) {
            JSAtom atom = JS_NewAtom(ctx, accs[a].name);
            JS_DefinePropertyGetSet(ctx, proto, atom, accs[a].getter, accs[a].setter,
                                    JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
            JS_FreeAtom(ctx, atom);
            free(accs[a].name);
        }
        free(accs);
        accs = NULL;
    } else {
        for (size_t a = 0; a < accs_len; a++) {
            JS_FreeValue(ctx, accs[a].getter);
            JS_FreeValue(ctx, accs[a].setter);
            free(accs[a].name);
        }
        free(accs);
        JS_FreeValue(ctx, proto);
        JS_FreeValue(ctx, ctor);
        for (size_t m = 0; m < cls->members_len; m++) {
            free(cls->members[m]->name);
            free(cls->members[m]);
        }
        free(cls->members);
        free(cls->name);
        if (JS_HasException(ctx)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        } else {
            bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "failed to register native class members");
        }
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    if (install_global) {
        JSValue global = JS_GetGlobalObject(ctx);
        JSAtom gatom = JS_NewAtom(ctx, cls->name);
        JS_DefinePropertyValue(ctx, global, gatom, JS_DupValue(ctx, ctor),
                               JS_PROP_WRITABLE | JS_PROP_CONFIGURABLE);
        JS_FreeAtom(ctx, gatom);
        JS_FreeValue(ctx, global);
    }

    cls->proto = proto;
    cls->ctor = ctor;
    vm->classes_len++;

    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->res_u32 = ext_id;
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_new_native_obj(BqsAppVm *vm, bool reuse_wrapper) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    uint32_t class_id = vm->arg_u32_0;
    uint64_t host_id = vm->arg_u64_0;
    BqsAppClassInfo *cls = bqs_app_find_class(vm, class_id);
    if (!cls) {
        bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "invalid native class id");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (reuse_wrapper) {
        BqsAppWrapperEntry *existing = bqs_app_wrappers_find(vm, host_id, class_id);
        if (existing && existing->obj) {
            JSValue duped = JS_DupValue(vm->ctx, JS_MKPTR(JS_TAG_OBJECT, existing->obj));
            vm->res_u64 = bqs_app_val_insert(vm, duped);
            vm->status = bqs_app_is_oom_internal(vm) ? BQS_APP_STATUS_ERR : BQS_APP_STATUS_OK;
            if (vm->status == BQS_APP_STATUS_ERR) {
                bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
            }
            return;
        }
    }
    JSValue obj = bqs_app_create_native_js_object(vm, vm->ctx, cls, JS_UNDEFINED, host_id);
    if (JS_IsException(obj)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->res_u64 = bqs_app_val_insert(vm, obj);
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_get_native_host_id(BqsAppVm *vm) {
    uint64_t val_id = vm->arg_u64_0;
    uint32_t class_id = vm->arg_u32_0;
    JSValue v = JS_UNDEFINED;
    BqsAppClassInfo *cls = bqs_app_find_class(vm, class_id);
    if (!cls || !bqs_app_val_get(vm, val_id, &v) || !JS_IsObject(v)) {
        vm->res_flag = 0;
        vm->res_u64 = 0;
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    BqsAppNativeData *data = (BqsAppNativeData *)JS_GetOpaque(v, cls->qjs_id);
    if (!data) {
        vm->res_flag = 0;
        vm->res_u64 = 0;
    } else {
        vm->res_flag = 1;
        vm->res_u64 = data->host_id;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_set_gc_refs(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    uint64_t host_id = vm->arg_u64_0;
    const uint8_t *bytes = vm->arg_ptr_0;
    size_t n_children = vm->arg_len_0 / 8u;

    BqsAppWrapperEntry *entry = bqs_app_wrappers_find(vm, host_id, 0);
    if (!entry || !entry->data) {
        if (n_children == 0) {
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        bqs_app_set_diag(vm, BQS_DIAG_SEMANTIC, "no live native object for host_id");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }

    BqsAppNativeData *data = entry->data;
    JSValue *new_children = NULL;
    if (n_children > 0) {
        new_children = (JSValue *)malloc(n_children * sizeof(JSValue));
        if (!new_children) {
            bqs_app_trip_oom(vm);
            bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        for (size_t i = 0; i < n_children; i++) {
            uint64_t child_id = bqs_app_read_u64_le(bytes + i * 8u);
            JSValue cv = JS_UNDEFINED;
            if (!bqs_app_val_get(vm, child_id, &cv)) {
                cv = JS_UNDEFINED;
            }
            new_children[i] = JS_DupValue(vm->ctx, cv);
        }
    }
    for (size_t i = 0; i < data->gc_children_len; i++) {
        JS_FreeValue(vm->ctx, data->gc_children[i]);
    }
    free(data->gc_children);
    data->gc_children = new_children;
    data->gc_children_len = n_children;
    data->gc_children_cap = n_children;
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_drain_finalized(BqsAppVm *vm) {
    bqs_app_buf_clear(&vm->out_buf);
    for (size_t i = 0; i < vm->finalized_len; i++) {
        bqs_app_buf_push_u32_le(&vm->out_buf, vm->finalized[i].class_id);
        bqs_app_buf_push_u64_le(&vm->out_buf, vm->finalized[i].host_id);
    }
    vm->finalized_len = 0;
    vm->res_u64 = (uint64_t)vm->out_buf.len;
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_eval_module_result(BqsAppVm *vm, JSContext *ctx, JSValue mod_val, JSModuleDef *mod_def) {
    JSValue promise = JS_EvalFunction(ctx, mod_val);
    if (JS_IsException(promise)) {
        bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (!bqs_app_check_alive(vm)) {
        JS_FreeValue(ctx, promise);
        return;
    }
    if (JS_IsPromise(promise)) {
        JSPromiseStateEnum st = JS_PromiseState(ctx, promise);
        if (st == JS_PROMISE_REJECTED) {
            JS_PromiseMarkAsHandled(ctx, promise);
            JSValue reason = JS_PromiseResult(ctx, promise);
            JS_FreeValue(ctx, promise);
            bqs_app_capture_exception(vm, ctx, reason);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (st == JS_PROMISE_PENDING) {
            vm->res_u64 = bqs_app_val_insert(vm, promise);
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        JS_PromiseMarkAsHandled(ctx, promise);
    }
    JS_FreeValue(ctx, promise);
    JSValue ns = JS_GetModuleNamespace(ctx, mod_def);
    if (JS_IsException(ns)) {
        bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->res_u64 = bqs_app_val_insert(vm, ns);
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_eval_script(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    char *fname = (char *)malloc(vm->arg_len_0 + 1);
    char *src = (char *)malloc(vm->arg_len_1 + 1);
    if (!fname || !src) {
        free(fname);
        free(src);
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (vm->arg_len_0 > 0 && vm->arg_ptr_0) memcpy(fname, vm->arg_ptr_0, vm->arg_len_0);
    fname[vm->arg_len_0] = '\0';
    if (vm->arg_len_1 > 0 && vm->arg_ptr_1) memcpy(src, vm->arg_ptr_1, vm->arg_len_1);
    src[vm->arg_len_1] = '\0';

    bqs_app_budget_begin(vm);
    JSValue ret = JS_Eval(vm->ctx, src, vm->arg_len_1, fname[0] ? fname : "<script>", JS_EVAL_TYPE_GLOBAL);
    free(fname);
    free(src);
    if (JS_IsException(ret)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    bool tripped = vm->budget_tripped;
    bqs_app_budget_end(vm);
    if (bqs_app_is_oom_internal(vm)) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (bqs_app_is_stopped_internal(vm) || tripped) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED,
                         bqs_app_is_stopped_internal(vm) ? "VM execution stopped" : "call CPU budget exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->res_u64 = bqs_app_val_insert(vm, ret);
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_eval_module(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    if (vm->arg_len_0 == 0) {
        bqs_app_set_diag(vm, BQS_DIAG_MISSING_MODULE, "module specifier must not be empty");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    char *spec = (char *)malloc(vm->arg_len_0 + 1);
    char *src = (char *)malloc(vm->arg_len_1 + 1);
    if (!spec || !src) {
        free(spec);
        free(src);
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    memcpy(spec, vm->arg_ptr_0, vm->arg_len_0);
    spec[vm->arg_len_0] = '\0';
    if (vm->arg_len_1 > 0 && vm->arg_ptr_1) memcpy(src, vm->arg_ptr_1, vm->arg_len_1);
    src[vm->arg_len_1] = '\0';

    BqsAppChunk *chunk = bqs_app_get_or_add_chunk(vm, spec);
    BqsAppBuf eff_name = { 0 };
    bqs_app_format_hmr_name(spec, chunk ? chunk->generation : 0, &eff_name);

    bqs_app_budget_begin(vm);
    JSValue mod_val = JS_Eval(vm->ctx, src, vm->arg_len_1,
                              eff_name.data ? (const char *)eff_name.data : spec,
                              JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    free(spec);
    free(src);
    bqs_app_buf_free(&eff_name);

    if (JS_IsException(mod_val)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    JSModuleDef *mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(mod_val);
    if (chunk) {
        chunk->mod_def = mod_def;
    }
    bqs_app_do_eval_module_result(vm, vm->ctx, mod_val, mod_def);
    bqs_app_budget_end(vm);
}

static void bqs_app_do_call_fn(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    JSValue callee = JS_UNDEFINED;
    JSValue receiver = JS_UNDEFINED;
    if (!bqs_app_val_get(vm, vm->arg_u64_0, &callee) || !JS_IsFunction(vm->ctx, callee)) {
        bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "callee is not a function");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (!bqs_app_val_get(vm, vm->arg_u64_1, &receiver)) {
        receiver = JS_UNDEFINED;
    }
    size_t argc = vm->arg_len_0 / 8u;
    JSValue *argv = NULL;
    if (argc > 0) {
        argv = (JSValue *)malloc(argc * sizeof(JSValue));
        if (!argv) {
            bqs_app_trip_oom(vm);
            bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        for (size_t i = 0; i < argc; i++) {
            uint64_t aid = bqs_app_read_u64_le(vm->arg_ptr_0 + i * 8u);
            if (!bqs_app_val_get(vm, aid, &argv[i])) {
                argv[i] = JS_UNDEFINED;
            }
        }
    }
    bqs_app_budget_begin(vm);
    JSValue ret = JS_Call(vm->ctx, callee, receiver, (int)argc, argv);
    free(argv);
    if (JS_IsException(ret)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    bool tripped = vm->budget_tripped;
    bqs_app_budget_end(vm);
    if (bqs_app_is_oom_internal(vm)) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (bqs_app_is_stopped_internal(vm) || tripped) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED,
                         bqs_app_is_stopped_internal(vm) ? "VM execution stopped" : "call CPU budget exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->res_u64 = bqs_app_val_insert(vm, ret);
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_submit_packed_ops(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    bqs_app_buf_clear(&vm->out_buf);
    JSContext *ctx = vm->ctx;

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue hook = JS_GetPropertyStr(ctx, global, "__bjs_on_packed_ops");
    JS_FreeValue(ctx, global);
    if (JS_IsException(hook)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        hook = JS_UNDEFINED;
    }

    if (JS_IsFunction(ctx, hook)) {
        bqs_app_budget_begin(vm);
        JSValue arg = JS_NewUint8ArrayCopy(ctx, vm->arg_ptr_0, vm->arg_len_0);
        if (JS_IsException(arg)) {
            JS_FreeValue(ctx, hook);
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        JSValue ret = JS_Call(ctx, hook, JS_UNDEFINED, 1, &arg);
        JS_FreeValue(ctx, arg);
        JS_FreeValue(ctx, hook);
        if (JS_IsException(ret)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_end(vm);
        if (!bqs_app_check_alive(vm)) {
            JS_FreeValue(ctx, ret);
            return;
        }
        if (JS_IsArrayBuffer(ret)) {
            size_t sz = 0;
            uint8_t *p = JS_GetArrayBuffer(ctx, &sz, ret);
            if (p && sz > 0) bqs_app_buf_set(&vm->out_buf, p, sz);
        } else if (JS_GetTypedArrayType(ret) >= 0 || JS_IsDataView(ret)) {
            size_t off = 0, blen = 0, bpe = 0;
            JSValue ab = JS_GetTypedArrayBuffer(ctx, ret, &off, &blen, &bpe);
            if (!JS_IsException(ab)) {
                size_t ab_sz = 0;
                uint8_t *p = JS_GetArrayBuffer(ctx, &ab_sz, ab);
                if (p && off <= ab_sz && blen <= ab_sz - off && blen > 0) {
                    bqs_app_buf_set(&vm->out_buf, p + off, blen);
                }
                JS_FreeValue(ctx, ab);
            } else {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
        }
        JS_FreeValue(ctx, ret);
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    JS_FreeValue(ctx, hook);

    /* No JS hook installed: route packed ops directly over the trampoline to Blood dispatch. */
    JSValue res = bqs_app_dispatch_trampoline(
        vm, ctx, BQS_APP_CALL_PACKED_OP, 0, 0, 0,
        JS_UNDEFINED, 0, NULL,
        NULL, 0, vm->arg_ptr_0, vm->arg_len_0, NULL, JS_UNDEFINED);
    if (JS_IsException(res)) {
        bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (JS_GetTypedArrayType(res) >= 0 || JS_IsDataView(res)) {
        size_t off = 0, blen = 0, bpe = 0;
        JSValue ab = JS_GetTypedArrayBuffer(ctx, res, &off, &blen, &bpe);
        if (!JS_IsException(ab)) {
            size_t ab_sz = 0;
            uint8_t *p = JS_GetArrayBuffer(ctx, &ab_sz, ab);
            if (p && off <= ab_sz && blen <= ab_sz - off && blen > 0) {
                bqs_app_buf_set(&vm->out_buf, p + off, blen);
            }
            JS_FreeValue(ctx, ab);
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    } else if (JS_IsArrayBuffer(res)) {
        size_t sz = 0;
        uint8_t *p = JS_GetArrayBuffer(ctx, &sz, res);
        if (p && sz > 0) bqs_app_buf_set(&vm->out_buf, p, sz);
    }
    JS_FreeValue(ctx, res);
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_eval_bytecode(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    const uint8_t *bc_body = NULL;
    size_t bc_len = 0;
    bool is_mod = false;
    BqsAppBuf err = { 0 };
    if (!bqs_app_parse_bytecode_header(vm->arg_ptr_0, vm->arg_len_0, &bc_body, &bc_len, &is_mod, &err)) {
        bqs_app_set_diag(vm, BQS_DIAG_SYNTAX, err.data ? (const char *)err.data : "invalid bytecode");
        bqs_app_buf_free(&err);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    bqs_app_buf_free(&err);

    bqs_app_budget_begin(vm);
    JSValue obj = JS_ReadObject(vm->ctx, bc_body, bc_len, JS_READ_OBJ_BYTECODE);
    if (JS_IsException(obj)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (JS_IsModule(obj)) {
        if (JS_ResolveModule(vm->ctx, obj) < 0) {
            /* NEVER JS_FreeValue on JS_TAG_MODULE. */
            bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        JSModuleDef *mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(obj);
        bqs_app_do_eval_module_result(vm, vm->ctx, obj, mod_def);
        bqs_app_budget_end(vm);
        return;
    }
    JSValue ret = JS_EvalFunction(vm->ctx, obj);
    if (JS_IsException(ret)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    bool tripped = vm->budget_tripped;
    bqs_app_budget_end(vm);
    if (bqs_app_is_oom_internal(vm)) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory: JS VM heap limit exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (bqs_app_is_stopped_internal(vm) || tripped) {
        JS_FreeValue(vm->ctx, ret);
        bqs_app_set_diag(vm, BQS_DIAG_FUEL_EXHAUSTED,
                         bqs_app_is_stopped_internal(vm) ? "VM execution stopped" : "call CPU budget exceeded");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    vm->res_u64 = bqs_app_val_insert(vm, ret);
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_do_load_chunk(BqsAppVm *vm) {
    if (!bqs_app_check_alive(vm)) {
        return;
    }
    if (vm->arg_len_0 == 0) {
        bqs_app_set_diag(vm, BQS_DIAG_MISSING_MODULE, "chunk specifier must not be empty");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    if (vm->arg_len_1 == 0) {
        bqs_app_set_diag(vm, BQS_DIAG_SYNTAX, "chunk payload must not be empty");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    char *spec = (char *)malloc(vm->arg_len_0 + 1);
    if (!spec) {
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    memcpy(spec, vm->arg_ptr_0, vm->arg_len_0);
    spec[vm->arg_len_0] = '\0';

    BqsAppChunk *chunk = bqs_app_get_or_add_chunk(vm, spec);
    if (!chunk) {
        free(spec);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    bool is_bc = (vm->arg_i32_0 == BQS_APP_CHUNK_BYTECODE);
    uint8_t *copy = (uint8_t *)malloc(vm->arg_len_1 + 1);
    if (!copy) {
        free(spec);
        bqs_app_trip_oom(vm);
        bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    memcpy(copy, vm->arg_ptr_1, vm->arg_len_1);
    copy[vm->arg_len_1] = '\0';
    free(chunk->payload);
    chunk->payload = copy;
    chunk->payload_len = vm->arg_len_1;
    chunk->is_bytecode = is_bc;
    chunk->has_payload = true;

    BqsAppBuf eff_name = { 0 };
    bqs_app_format_hmr_name(spec, chunk->generation, &eff_name);
    free(spec);

    bqs_app_budget_begin(vm);
    if (is_bc) {
        const uint8_t *bc_body = NULL;
        size_t bc_len = 0;
        bool is_mod = false;
        BqsAppBuf err = { 0 };
        if (!bqs_app_parse_bytecode_header(chunk->payload, chunk->payload_len, &bc_body, &bc_len, &is_mod, &err)) {
            bqs_app_set_diag(vm, BQS_DIAG_SYNTAX, err.data ? (const char *)err.data : "invalid bytecode");
            bqs_app_buf_free(&err);
            bqs_app_buf_free(&eff_name);
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_buf_free(&err);
        JSValue obj = JS_ReadObject(vm->ctx, bc_body, bc_len, JS_READ_OBJ_BYTECODE);
        bqs_app_buf_free(&eff_name);
        if (JS_IsException(obj)) {
            bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (JS_IsModule(obj)) {
            if (JS_ResolveModule(vm->ctx, obj) < 0) {
                bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
                bqs_app_budget_end(vm);
                vm->status = BQS_APP_STATUS_ERR;
                return;
            }
            JSModuleDef *mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(obj);
            chunk->mod_def = mod_def;
            bqs_app_do_eval_module_result(vm, vm->ctx, obj, mod_def);
            bqs_app_budget_end(vm);
            return;
        }
        JSValue ret = JS_EvalFunction(vm->ctx, obj);
        if (JS_IsException(ret)) {
            bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_end(vm);
        vm->res_u64 = bqs_app_val_insert(vm, ret);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }

    JSValue mod_val = JS_Eval(vm->ctx, (const char *)chunk->payload, chunk->payload_len,
                              eff_name.data ? (const char *)eff_name.data : chunk->spec,
                              JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    bqs_app_buf_free(&eff_name);
    if (JS_IsException(mod_val)) {
        bqs_app_capture_exception(vm, vm->ctx, JS_GetException(vm->ctx));
        bqs_app_budget_end(vm);
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    JSModuleDef *mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(mod_val);
    chunk->mod_def = mod_def;
    bqs_app_do_eval_module_result(vm, vm->ctx, mod_val, mod_def);
    bqs_app_budget_end(vm);
}

static void bqs_app_do_invalidate_cache(BqsAppVm *vm) {
    if (vm->arg_len_0 == 0 || !vm->arg_ptr_0) {
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    char *spec = (char *)malloc(vm->arg_len_0 + 1);
    if (!spec) {
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    memcpy(spec, vm->arg_ptr_0, vm->arg_len_0);
    spec[vm->arg_len_0] = '\0';
    BqsAppChunk *chunk = bqs_app_get_or_add_chunk(vm, spec);
    free(spec);
    if (chunk) {
        chunk->mod_def = NULL;
        chunk->has_payload = false;
        free(chunk->payload);
        chunk->payload = NULL;
        chunk->payload_len = 0;
        chunk->generation++;
    }
    vm->status = BQS_APP_STATUS_OK;
}

static void bqs_app_execute_op(BqsAppVm *vm, int op) {
    JSContext *ctx = vm->ctx;
    switch (op) {
    case BQS_APP_OP_SETUP:
        bqs_app_do_setup(vm);
        return;
    case BQS_APP_OP_RUN_GC:
        if (vm->rt) {
            JS_RunGC(vm->rt);
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    case BQS_APP_OP_DRAIN_MICROTASKS:
        bqs_app_do_drain_microtasks(vm);
        return;
    case BQS_APP_OP_DRAIN_REJECTIONS:
        bqs_app_do_drain_rejections(vm);
        return;
    case BQS_APP_OP_REGISTER_CLASS:
        bqs_app_do_register_class(vm);
        return;
    case BQS_APP_OP_NEW_NATIVE_OBJ:
        bqs_app_do_new_native_obj(vm, false);
        return;
    case BQS_APP_OP_WRAP_NATIVE_OBJ:
        bqs_app_do_new_native_obj(vm, true);
        return;
    case BQS_APP_OP_GET_NATIVE_HOST_ID:
        bqs_app_do_get_native_host_id(vm);
        return;
    case BQS_APP_OP_SET_GC_REFS:
        bqs_app_do_set_gc_refs(vm);
        return;
    case BQS_APP_OP_DRAIN_FINALIZED:
        bqs_app_do_drain_finalized(vm);
        return;
    case BQS_APP_OP_DUP_VAL: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue v = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &v)) {
            bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "invalid JsValId");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->res_u64 = bqs_app_val_insert(vm, JS_DupValue(ctx, v));
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_FREE_VAL:
        bqs_app_val_free(vm, vm->arg_u64_0);
        vm->status = BQS_APP_STATUS_OK;
        return;
    case BQS_APP_OP_VAL_TAG: {
        JSValue v = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &v)) {
            vm->res_i32 = BQS_APP_TAG_OTHER;
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        if (JS_IsUndefined(v)) vm->res_i32 = BQS_APP_TAG_UNDEFINED;
        else if (JS_IsNull(v)) vm->res_i32 = BQS_APP_TAG_NULL;
        else if (JS_IsBool(v)) vm->res_i32 = BQS_APP_TAG_BOOL;
        else if (JS_VALUE_GET_TAG(v) == JS_TAG_INT) vm->res_i32 = BQS_APP_TAG_INT32;
        else if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(v))) vm->res_i32 = BQS_APP_TAG_FLOAT64;
        else if (JS_IsString(v)) vm->res_i32 = BQS_APP_TAG_STRING;
        else if (JS_IsSymbol(v)) vm->res_i32 = BQS_APP_TAG_SYMBOL;
        else if (JS_IsBigInt(v)) vm->res_i32 = BQS_APP_TAG_BIGINT;
        else if (JS_IsObject(v)) {
            if (JS_IsArrayBuffer(v)) vm->res_i32 = BQS_APP_TAG_ARRAY_BUFFER;
            else if (JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) vm->res_i32 = BQS_APP_TAG_TYPED_ARRAY;
            else if (bqs_app_is_native_object(vm, v)) vm->res_i32 = BQS_APP_TAG_NATIVE_OBJECT;
            else if (JS_IsFunction(ctx, v)) vm->res_i32 = BQS_APP_TAG_FUNCTION;
            else vm->res_i32 = BQS_APP_TAG_OBJECT;
        } else {
            vm->res_i32 = BQS_APP_TAG_OTHER;
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_SAME_VALUE: {
        JSValue a = JS_UNDEFINED, b = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &a) || !bqs_app_val_get(vm, vm->arg_u64_1, &b)) {
            vm->res_i32 = 0;
        } else {
            vm->res_i32 = JS_IsSameValue(ctx, a, b) ? 1 : 0;
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_NEW_I32:
        vm->res_u64 = bqs_app_val_insert(vm, JS_NewInt32(ctx, vm->arg_i32_0));
        vm->status = BQS_APP_STATUS_OK;
        return;
    case BQS_APP_OP_NEW_F64:
        vm->res_u64 = bqs_app_val_insert(vm, JS_NewFloat64(ctx, vm->arg_f64_0));
        vm->status = BQS_APP_STATUS_OK;
        return;
    case BQS_APP_OP_NEW_STR: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue s = JS_NewStringLen(ctx, (const char *)(vm->arg_ptr_0 ? vm->arg_ptr_0 : (const uint8_t *)""), vm->arg_len_0);
        if (JS_IsException(s)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->res_u64 = bqs_app_val_insert(vm, s);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_AS_BOOL: {
        JSValue v = JS_UNDEFINED;
        if (bqs_app_val_get(vm, vm->arg_u64_0, &v) && JS_IsBool(v)) {
            vm->res_flag = 1;
            vm->res_i32 = JS_VALUE_GET_BOOL(v) ? 1 : 0;
        } else {
            vm->res_flag = 0;
            vm->res_i32 = 0;
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_AS_I32: {
        JSValue v = JS_UNDEFINED;
        vm->res_flag = 0;
        vm->res_i32 = 0;
        if (bqs_app_val_get(vm, vm->arg_u64_0, &v)) {
            int tag = JS_VALUE_GET_TAG(v);
            if (tag == JS_TAG_INT) {
                vm->res_flag = 1;
                vm->res_i32 = JS_VALUE_GET_INT(v);
            } else if (JS_TAG_IS_FLOAT64(tag)) {
                double d = JS_VALUE_GET_FLOAT64(v);
                if (isfinite(d) && trunc(d) == d && d >= -2147483648.0 && d <= 2147483647.0) {
                    vm->res_flag = 1;
                    vm->res_i32 = (int32_t)d;
                }
            }
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_AS_F64: {
        JSValue v = JS_UNDEFINED;
        vm->res_flag = 0;
        vm->res_f64 = 0.0;
        if (bqs_app_val_get(vm, vm->arg_u64_0, &v)) {
            int tag = JS_VALUE_GET_TAG(v);
            if (tag == JS_TAG_INT) {
                vm->res_flag = 1;
                vm->res_f64 = (double)JS_VALUE_GET_INT(v);
            } else if (JS_TAG_IS_FLOAT64(tag)) {
                vm->res_flag = 1;
                vm->res_f64 = JS_VALUE_GET_FLOAT64(v);
            }
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_AS_STR: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue v = JS_UNDEFINED;
        bqs_app_buf_clear(&vm->out_buf);
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &v) || !JS_IsString(v)) {
            vm->res_flag = 0;
            vm->res_u64 = 0;
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        size_t slen = 0;
        const char *cs = JS_ToCStringLen(ctx, &slen, v);
        if (!cs) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bool ok = bqs_app_buf_append_utf8_from_wtf8(&vm->out_buf, (const uint8_t *)cs, slen);
        JS_FreeCString(ctx, cs);
        if (!ok) {
            bqs_app_trip_oom(vm);
            bqs_app_set_diag(vm, BQS_DIAG_MEMORY_LIMIT, "out of memory");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->res_flag = 1;
        vm->res_u64 = (uint64_t)vm->out_buf.len;
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_GET_PROP: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue obj = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &obj)) {
            bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "invalid target object");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        JSAtom atom = JS_NewAtomLen(ctx, (const char *)(vm->arg_ptr_0 ? vm->arg_ptr_0 : (const uint8_t *)""), vm->arg_len_0);
        if (atom == JS_ATOM_NULL) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_begin(vm);
        JSValue res = JS_GetProperty(ctx, obj, atom);
        JS_FreeAtom(ctx, atom);
        if (JS_IsException(res)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_end(vm);
        if (!bqs_app_check_alive(vm)) {
            JS_FreeValue(ctx, res);
            return;
        }
        vm->res_u64 = bqs_app_val_insert(vm, res);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_SET_PROP: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue obj = JS_UNDEFINED, val = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &obj)) {
            bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "invalid target object");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (!bqs_app_val_get(vm, vm->arg_u64_1, &val)) {
            val = JS_UNDEFINED;
        }
        JSAtom atom = JS_NewAtomLen(ctx, (const char *)(vm->arg_ptr_0 ? vm->arg_ptr_0 : (const uint8_t *)""), vm->arg_len_0);
        if (atom == JS_ATOM_NULL) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_begin(vm);
        int rc = JS_SetProperty(ctx, obj, atom, JS_DupValue(ctx, val));
        JS_FreeAtom(ctx, atom);
        if (rc < 0) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            bqs_app_budget_end(vm);
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        bqs_app_budget_end(vm);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_EVAL_SCRIPT:
        bqs_app_do_eval_script(vm);
        return;
    case BQS_APP_OP_EVAL_MODULE:
        bqs_app_do_eval_module(vm);
        return;
    case BQS_APP_OP_CALL_FN:
        bqs_app_do_call_fn(vm);
        return;
    case BQS_APP_OP_BYTE_LENGTH: {
        JSValue v = JS_UNDEFINED;
        vm->res_flag = 0;
        vm->res_u64 = 0;
        if (bqs_app_val_get(vm, vm->arg_u64_0, &v) && JS_IsObject(v)) {
            if (JS_IsArrayBuffer(v)) {
                size_t sz = 0;
                (void)JS_GetArrayBuffer(ctx, &sz, v);
                if (JS_HasException(ctx)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                } else {
                    vm->res_flag = 1;
                    vm->res_u64 = (uint64_t)sz;
                }
            } else if (JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) {
                size_t off = 0, blen = 0, bpe = 0;
                JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off, &blen, &bpe);
                if (JS_IsException(ab)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                } else {
                    JS_FreeValue(ctx, ab);
                    vm->res_flag = 1;
                    vm->res_u64 = (uint64_t)blen;
                }
            }
        }
        vm->status = BQS_APP_STATUS_OK;
        return;
    }
    case BQS_APP_OP_COPY_BYTES: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue v = JS_UNDEFINED;
        if (!bqs_app_val_get(vm, vm->arg_u64_0, &v) || !JS_IsObject(v)) {
            bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "value is not a binary buffer");
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        if (JS_IsArrayBuffer(v)) {
            size_t sz = 0;
            uint8_t *p = JS_GetArrayBuffer(ctx, &sz, v);
            if (JS_HasException(ctx)) {
                bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
                vm->status = BQS_APP_STATUS_ERR;
                return;
            }
            size_t n = sz < vm->arg_mut_cap ? sz : vm->arg_mut_cap;
            if (n > 0 && p && vm->arg_mut_ptr) {
                memcpy(vm->arg_mut_ptr, p, n);
            }
            vm->res_u64 = (uint64_t)n;
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        if (JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) {
            size_t off = 0, blen = 0, bpe = 0;
            JSValue ab = JS_GetTypedArrayBuffer(ctx, v, &off, &blen, &bpe);
            if (JS_IsException(ab)) {
                bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
                vm->status = BQS_APP_STATUS_ERR;
                return;
            }
            size_t ab_sz = 0;
            uint8_t *ab_ptr = JS_GetArrayBuffer(ctx, &ab_sz, ab);
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, ab);
                bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
                vm->status = BQS_APP_STATUS_ERR;
                return;
            }
            size_t n = blen < vm->arg_mut_cap ? blen : vm->arg_mut_cap;
            if (n > 0 && ab_ptr && vm->arg_mut_ptr && off <= ab_sz && n <= ab_sz - off) {
                memcpy(vm->arg_mut_ptr, ab_ptr + off, n);
            }
            JS_FreeValue(ctx, ab);
            vm->res_u64 = (uint64_t)n;
            vm->status = BQS_APP_STATUS_OK;
            return;
        }
        bqs_app_set_diag(vm, BQS_DIAG_RUNTIME_THROW, "value is not an ArrayBuffer, TypedArray, or DataView");
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_NEW_UINT8_ARRAY: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue arr = JS_NewUint8ArrayCopy(ctx, vm->arg_ptr_0, vm->arg_len_0);
        if (JS_IsException(arr)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->res_u64 = bqs_app_val_insert(vm, arr);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_NEW_ARRAY_BUFFER: {
        if (!bqs_app_check_alive(vm)) return;
        JSValue ab = JS_NewArrayBufferCopy(ctx, vm->arg_ptr_0, vm->arg_len_0);
        if (JS_IsException(ab)) {
            bqs_app_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_APP_STATUS_ERR;
            return;
        }
        vm->res_u64 = bqs_app_val_insert(vm, ab);
        vm->status = bqs_app_check_alive(vm) ? BQS_APP_STATUS_OK : BQS_APP_STATUS_ERR;
        return;
    }
    case BQS_APP_OP_SUBMIT_PACKED_OPS:
        bqs_app_do_submit_packed_ops(vm);
        return;
    case BQS_APP_OP_EVAL_BYTECODE:
        bqs_app_do_eval_bytecode(vm);
        return;
    case BQS_APP_OP_LOAD_CHUNK:
        bqs_app_do_load_chunk(vm);
        return;
    case BQS_APP_OP_INVALIDATE_CACHE:
        bqs_app_do_invalidate_cache(vm);
        return;
    default:
        vm->status = BQS_APP_STATUS_ERR;
        return;
    }
}

static void bqs_app_worker_loop(BqsAppVm *vm) {
    for (;;) {
        int op = vm->op;
        vm->op = BQS_APP_OP_NONE;
        if (op == BQS_APP_OP_EXIT) {
            bqs_app_do_teardown_on_worker(vm);
            vm->status = BQS_APP_STATUS_OK;
#if defined(_WIN32) || defined(BQS_USE_POSIX_CORO)
            bqs_app_yield_to_caller(vm);
#else
            /* POSIX pthread fallback: signal caller and return immediately. */
            pthread_mutex_lock(&vm->mu);
            vm->turn = 0;
            pthread_cond_signal(&vm->cv_caller);
            pthread_mutex_unlock(&vm->mu);
#endif
            return;
        }
        bqs_app_execute_op(vm, op);
        bqs_app_yield_to_caller(vm);
    }
}

#ifdef _WIN32
static VOID WINAPI bqs_app_fiber_entry(LPVOID param) {
    bqs_app_worker_loop((BqsAppVm *)param);
}
#elif !defined(BQS_USE_POSIX_CORO)
static void *bqs_app_pthread_entry(void *param) {
    BqsAppVm *vm = (BqsAppVm *)param;
    pthread_mutex_lock(&vm->mu);
    while (vm->turn != 1) {
        pthread_cond_wait(&vm->cv_worker, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
    bqs_app_worker_loop(vm);
    return NULL;
}
#endif

static void bqs_app_free_vm(BqsAppVm *vm) {
    if (!vm) return;
    atomic_store_explicit(&vm->stop_requested, 1, memory_order_release);

#ifdef _WIN32
    if (vm->js_fiber) {
        while (vm->dispatch_depth > 0) {
            vm->abort_flag = true;
            vm->op = BQS_APP_OP_RESUME;
            bqs_app_switch_to_worker(vm);
        }
        vm->op = BQS_APP_OP_EXIT;
        bqs_app_switch_to_worker(vm);
        DeleteFiber(vm->js_fiber);
        vm->js_fiber = NULL;
    }
#elif defined(BQS_USE_POSIX_CORO)
    if (vm->coro_started) {
        while (vm->dispatch_depth > 0) {
            vm->abort_flag = true;
            vm->op = BQS_APP_OP_RESUME;
            bqs_app_switch_to_worker(vm);
        }
        vm->op = BQS_APP_OP_EXIT;
        bqs_app_switch_to_worker(vm);
        vm->coro_started = false;
    }
    if (vm->coro_stack) {
        munmap(vm->coro_stack, vm->coro_stack_size);
        vm->coro_stack = NULL;
        vm->coro_stack_size = 0;
    }
#else
    if (vm->thread_started) {
        while (vm->dispatch_depth > 0) {
            vm->abort_flag = true;
            vm->op = BQS_APP_OP_RESUME;
            bqs_app_switch_to_worker(vm);
        }
        vm->op = BQS_APP_OP_EXIT;
        bqs_app_switch_to_worker(vm);
        pthread_join(vm->thread, NULL);
        vm->thread_started = false;
        pthread_mutex_destroy(&vm->mu);
        pthread_cond_destroy(&vm->cv_worker);
        pthread_cond_destroy(&vm->cv_caller);
    }
#endif

    free(vm->vals);
    for (size_t i = 0; i < vm->classes_len; i++) {
        for (size_t m = 0; m < vm->classes[i].members_len; m++) {
            free(vm->classes[i].members[m]->name);
            free(vm->classes[i].members[m]);
        }
        free(vm->classes[i].members);
        free(vm->classes[i].name);
    }
    free(vm->classes);
    free(vm->wrappers);
    free(vm->finalized);
    free(vm->rejections);
    for (size_t i = 0; i < vm->chunks_len; i++) {
        free(vm->chunks[i].spec);
        free(vm->chunks[i].payload);
    }
    free(vm->chunks);
    bqs_app_buf_free(&vm->out_buf);
    bqs_app_buf_free(&vm->diag_message);
    bqs_app_buf_free(&vm->diag_specifier);
    bqs_app_buf_free(&vm->diag_stack);
    free(vm);
}

static void bqs_app_write_err(
    const char *msg,
    int32_t kind,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    size_t len = msg ? strlen(msg) : 0;
    if (err_buf && err_cap > 0 && len > 0) {
        size_t n = len < err_cap ? len : err_cap;
        memcpy(err_buf, msg, n);
    }
    if (out_err_len) *out_err_len = len;
    if (out_err_kind) *out_err_kind = kind;
}

/* ---------- Public C-ABI Exports (bqs_app_*) ---------- */

BQS_EXPORT uint64_t bqs_app_create(
    uint64_t memory_limit,
    uint64_t stack_limit,
    uint64_t call_budget_ms,
    uint32_t flags,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    if (memory_limit == 0) {
        bqs_app_write_err("memory_limit must be positive", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    if (stack_limit == 0) {
        bqs_app_write_err("stack_limit must be positive", BQS_DIAG_STACK_OVERFLOW,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    BqsAppVm *vm = (BqsAppVm *)calloc(1, sizeof(BqsAppVm));
    if (!vm) {
        bqs_app_write_err("out of memory", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    vm->memory_limit = (size_t)memory_limit;
    vm->stack_limit = (size_t)stack_limit;
    vm->call_budget_ms = call_budget_ms;
    vm->flags = flags;
    vm->vals_free_head = UINT32_MAX;
    vm->vals_next_gen = 1;
    atomic_init(&vm->oom_latch, 0);
    atomic_init(&vm->stop_requested, 0);
    atomic_init(&vm->finalizing_depth, 0);

    size_t want_reserve = (vm->stack_limit > SIZE_MAX - BQS_APP_FIBER_STACK_PAD)
        ? BQS_APP_FIBER_RESERVE_MIN
        : (vm->stack_limit + BQS_APP_FIBER_STACK_PAD);
    if (want_reserve < BQS_APP_FIBER_RESERVE_MIN) {
        want_reserve = BQS_APP_FIBER_RESERVE_MIN;
    }
    vm->fiber_reserve = want_reserve;

#ifdef _WIN32
    vm->js_fiber = CreateFiberEx(BQS_APP_FIBER_COMMIT, vm->fiber_reserve,
                                 FIBER_FLAG_FLOAT_SWITCH, bqs_app_fiber_entry, vm);
    if (!vm->js_fiber) {
        bqs_app_free_vm(vm);
        bqs_app_write_err("failed to create Windows JS fiber", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
#elif defined(BQS_USE_POSIX_CORO)
    {
        long ps = sysconf(_SC_PAGESIZE);
        size_t page_sz = (ps > 0) ? (size_t)ps : 4096u;
        size_t total_sz = ((vm->fiber_reserve + page_sz + page_sz - 1u) / page_sz) * page_sz;
        void *mem = mmap(NULL, total_sz, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANON, -1, 0);
        if (mem == MAP_FAILED) {
            free(vm);
            bqs_app_write_err("failed to allocate POSIX coroutine stack", BQS_DIAG_HOST_ERROR,
                              err_buf, err_cap, out_err_len, out_err_kind);
            return 0;
        }
        (void)mprotect(mem, page_sz, PROT_NONE);
        vm->coro_stack = mem;
        vm->coro_stack_size = total_sz;
        uintptr_t top = ((uintptr_t)mem + total_sz) & ~(uintptr_t)15u;
#if defined(__aarch64__)
        uint64_t *frame = (uint64_t *)(top - 160u);
        memset(frame, 0, 160u);
        frame[0] = (uint64_t)(uintptr_t)vm;                   /* x19 = vm */
        frame[10] = 0;                                        /* x29 = fp */
        frame[11] = (uint64_t)(uintptr_t)bqs_coro_trampoline; /* x30 = lr */
        vm->js_sp = (void *)frame;
#elif defined(__x86_64__)
        uint64_t *frame = (uint64_t *)(top - 56u);
        memset(frame, 0, 56u);
        frame[3] = (uint64_t)(uintptr_t)vm;                   /* r12 = vm */
        frame[6] = (uint64_t)(uintptr_t)bqs_coro_trampoline;  /* ret addr */
        vm->js_sp = (void *)frame;
#endif
        vm->coro_started = true;
    }
#else
    pthread_mutex_init(&vm->mu, NULL);
    pthread_cond_init(&vm->cv_worker, NULL);
    pthread_cond_init(&vm->cv_caller, NULL);
    vm->turn = 0;
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, vm->fiber_reserve);
    int rc = pthread_create(&vm->thread, &attr, bqs_app_pthread_entry, vm);
    pthread_attr_destroy(&attr);
    if (rc != 0) {
        pthread_mutex_destroy(&vm->mu);
        pthread_cond_destroy(&vm->cv_worker);
        pthread_cond_destroy(&vm->cv_caller);
        free(vm);
        bqs_app_write_err("failed to create POSIX JS thread", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    vm->thread_started = true;
#endif

    vm->op = BQS_APP_OP_SETUP;
    bqs_app_switch_to_worker(vm);
    if (vm->status != BQS_APP_STATUS_OK) {
        bqs_app_write_err(
            vm->diag_message.data ? (const char *)vm->diag_message.data : "VM setup failed",
            vm->diag_kind, err_buf, err_cap, out_err_len, out_err_kind);
        bqs_app_free_vm(vm);
        return 0;
    }

    uint64_t handle = bqs_app_slot_insert(vm);
    if (handle == 0) {
        bqs_app_free_vm(vm);
        bqs_app_write_err("VM handle table full", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    return handle;
}

BQS_EXPORT void bqs_app_destroy(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_remove(handle);
    if (vm) {
        bqs_app_free_vm(vm);
    }
}

BQS_EXPORT void bqs_app_stop(uint64_t handle) {
    if (handle == 0) {
        return;
    }
    size_t slot_1 = (size_t)(handle & 0xFFFFFFULL);
    uint64_t gen = handle >> 24;
    if (slot_1 == 0) {
        return;
    }
    size_t idx = slot_1 - 1;
    bqs_app_lock();
    if (idx < g_app_slots_cap && g_app_slots[idx].vm && g_app_slots[idx].gen == gen) {
        atomic_store_explicit(&g_app_slots[idx].vm->stop_requested, 1, memory_order_release);
    }
    bqs_app_unlock();
}

BQS_EXPORT int32_t bqs_app_is_oom(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    return (vm && bqs_app_is_oom_internal(vm)) ? 1 : 0;
}

BQS_EXPORT int32_t bqs_app_is_finalizing(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    return (vm && atomic_load_explicit(&vm->finalizing_depth, memory_order_acquire) > 0) ? 1 : 0;
}

BQS_EXPORT void bqs_app_set_call_budget_ms(uint64_t handle, uint64_t budget_ms) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (vm) {
        vm->call_budget_ms = budget_ms;
    }
}

BQS_EXPORT void bqs_app_run_gc(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return;
    vm->op = BQS_APP_OP_RUN_GC;
    bqs_app_switch_to_worker(vm);
}

BQS_EXPORT int32_t bqs_app_drain_microtasks_begin(uint64_t handle, uint32_t max_jobs) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u32_0 = max_jobs;
    vm->op = BQS_APP_OP_DRAIN_MICROTASKS;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT size_t bqs_app_drain_rejections_begin(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    vm->op = BQS_APP_OP_DRAIN_REJECTIONS;
    bqs_app_switch_to_worker(vm);
    return (size_t)vm->res_u64;
}

BQS_EXPORT int32_t bqs_app_register_class(
    uint64_t handle,
    const uint8_t *desc_bytes,
    size_t desc_len,
    uint32_t *out_class_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = desc_bytes;
    vm->arg_len_0 = desc_len;
    vm->op = BQS_APP_OP_REGISTER_CLASS;
    bqs_app_switch_to_worker(vm);
    if (out_class_id) *out_class_id = vm->res_u32;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_new_native_object(
    uint64_t handle,
    uint32_t class_id,
    uint64_t host_id,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u32_0 = class_id;
    vm->arg_u64_0 = host_id;
    vm->op = BQS_APP_OP_NEW_NATIVE_OBJ;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_wrap_or_get_native_object(
    uint64_t handle,
    uint32_t class_id,
    uint64_t host_id,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u32_0 = class_id;
    vm->arg_u64_0 = host_id;
    vm->op = BQS_APP_OP_WRAP_NATIVE_OBJ;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_get_native_host_id(
    uint64_t handle,
    uint64_t val_id,
    uint32_t class_id,
    uint64_t *out_host_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    vm->arg_u64_0 = val_id;
    vm->arg_u32_0 = class_id;
    vm->op = BQS_APP_OP_GET_NATIVE_HOST_ID;
    bqs_app_switch_to_worker(vm);
    if (out_host_id) *out_host_id = vm->res_u64;
    return vm->res_flag;
}

BQS_EXPORT int32_t bqs_app_set_gc_refs(
    uint64_t handle,
    uint64_t host_id,
    const uint8_t *children_le,
    size_t children_bytes_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = host_id;
    vm->arg_ptr_0 = children_le;
    vm->arg_len_0 = children_bytes_len;
    vm->op = BQS_APP_OP_SET_GC_REFS;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT size_t bqs_app_drain_finalized_begin(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    vm->op = BQS_APP_OP_DRAIN_FINALIZED;
    bqs_app_switch_to_worker(vm);
    return (size_t)vm->res_u64;
}

BQS_EXPORT int32_t bqs_app_dup_val(uint64_t handle, uint64_t val_id, uint64_t *out_val_id) {
    if (val_id < 4ULL || BQS_APP_IS_I32_VAL(val_id)) {
        if (out_val_id) *out_val_id = val_id;
        return BQS_APP_STATUS_OK;
    }
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = val_id;
    vm->op = BQS_APP_OP_DUP_VAL;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT void bqs_app_free_val(uint64_t handle, uint64_t val_id) {
    if (val_id < 4ULL || BQS_APP_IS_I32_VAL(val_id)) return;
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return;
    vm->arg_u64_0 = val_id;
    vm->op = BQS_APP_OP_FREE_VAL;
    bqs_app_switch_to_worker(vm);
}

BQS_EXPORT int32_t bqs_app_val_tag(uint64_t handle, uint64_t val_id) {
    if (val_id == BQS_APP_VAL_UNDEFINED) return BQS_APP_TAG_UNDEFINED;
    if (val_id == BQS_APP_VAL_NULL) return BQS_APP_TAG_NULL;
    if (val_id == BQS_APP_VAL_FALSE || val_id == BQS_APP_VAL_TRUE) return BQS_APP_TAG_BOOL;
    if (BQS_APP_IS_I32_VAL(val_id)) return BQS_APP_TAG_INT32;
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_TAG_OTHER;
    /* Direct inline read: worker is suspended while caller holds control. */
    JSValue v = JS_UNDEFINED;
    if (!bqs_app_val_get(vm, val_id, &v)) return BQS_APP_TAG_OTHER;
    if (JS_IsUndefined(v)) return BQS_APP_TAG_UNDEFINED;
    if (JS_IsNull(v)) return BQS_APP_TAG_NULL;
    if (JS_IsBool(v)) return BQS_APP_TAG_BOOL;
    if (JS_VALUE_GET_TAG(v) == JS_TAG_INT) return BQS_APP_TAG_INT32;
    if (JS_TAG_IS_FLOAT64(JS_VALUE_GET_TAG(v))) return BQS_APP_TAG_FLOAT64;
    if (JS_IsString(v)) return BQS_APP_TAG_STRING;
    if (JS_IsSymbol(v)) return BQS_APP_TAG_SYMBOL;
    if (JS_IsBigInt(v)) return BQS_APP_TAG_BIGINT;
    if (JS_IsObject(v)) {
        if (JS_IsArrayBuffer(v)) return BQS_APP_TAG_ARRAY_BUFFER;
        if (JS_GetTypedArrayType(v) >= 0 || JS_IsDataView(v)) return BQS_APP_TAG_TYPED_ARRAY;
        if (bqs_app_is_native_object(vm, v)) return BQS_APP_TAG_NATIVE_OBJECT;
        if (JS_IsFunction(vm->ctx, v)) return BQS_APP_TAG_FUNCTION;
        return BQS_APP_TAG_OBJECT;
    }
    return BQS_APP_TAG_OTHER;
}

BQS_EXPORT int32_t bqs_app_same_value(uint64_t handle, uint64_t a_id, uint64_t b_id) {
    if (a_id < 4ULL && b_id < 4ULL) {
        return (a_id == b_id) ? 1 : 0;
    }
    if (BQS_APP_IS_I32_VAL(a_id) && BQS_APP_IS_I32_VAL(b_id)) {
        return (a_id == b_id) ? 1 : 0;
    }
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    JSValue a = JS_UNDEFINED, b = JS_UNDEFINED;
    if (!bqs_app_val_get(vm, a_id, &a) || !bqs_app_val_get(vm, b_id, &b)) return 0;
    return JS_IsSameValue(vm->ctx, a, b) ? 1 : 0;
}

BQS_EXPORT uint64_t bqs_app_new_i32(uint64_t handle, int32_t value) {
    (void)handle;
    return BQS_APP_MAKE_I32_VAL(value);
}

BQS_EXPORT uint64_t bqs_app_new_f64(uint64_t handle, double value) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_VAL_UNDEFINED;
    return bqs_app_val_insert(vm, JS_NewFloat64(vm->ctx, value));
}

BQS_EXPORT int32_t bqs_app_new_str(
    uint64_t handle,
    const uint8_t *utf8,
    size_t utf8_len,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = utf8;
    vm->arg_len_0 = utf8_len;
    vm->op = BQS_APP_OP_NEW_STR;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_as_bool(uint64_t handle, uint64_t val_id, int32_t *out_val) {
    if (val_id == BQS_APP_VAL_FALSE) {
        if (out_val) *out_val = 0;
        return 1;
    }
    if (val_id == BQS_APP_VAL_TRUE) {
        if (out_val) *out_val = 1;
        return 1;
    }
    if (val_id < 4ULL || BQS_APP_IS_I32_VAL(val_id)) {
        return 0;
    }
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    JSValue v = JS_UNDEFINED;
    if (bqs_app_val_get(vm, val_id, &v) && JS_IsBool(v)) {
        if (out_val) *out_val = JS_VALUE_GET_BOOL(v) ? 1 : 0;
        return 1;
    }
    return 0;
}

BQS_EXPORT int32_t bqs_app_as_i32(uint64_t handle, uint64_t val_id, int32_t *out_val) {
    if (BQS_APP_IS_I32_VAL(val_id)) {
        if (out_val) *out_val = BQS_APP_GET_I32_VAL(val_id);
        return 1;
    }
    if (val_id < 4ULL) return 0;
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    JSValue v = JS_UNDEFINED;
    if (bqs_app_val_get(vm, val_id, &v)) {
        int tag = JS_VALUE_GET_TAG(v);
        if (tag == JS_TAG_INT) {
            if (out_val) *out_val = JS_VALUE_GET_INT(v);
            return 1;
        }
        if (JS_TAG_IS_FLOAT64(tag)) {
            double d = JS_VALUE_GET_FLOAT64(v);
            if (isfinite(d) && trunc(d) == d && d >= -2147483648.0 && d <= 2147483647.0) {
                if (out_val) *out_val = (int32_t)d;
                return 1;
            }
        }
    }
    return 0;
}

BQS_EXPORT int32_t bqs_app_as_f64(uint64_t handle, uint64_t val_id, double *out_val) {
    if (BQS_APP_IS_I32_VAL(val_id)) {
        if (out_val) *out_val = (double)BQS_APP_GET_I32_VAL(val_id);
        return 1;
    }
    if (val_id < 4ULL) return 0;
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    JSValue v = JS_UNDEFINED;
    if (bqs_app_val_get(vm, val_id, &v)) {
        int tag = JS_VALUE_GET_TAG(v);
        if (tag == JS_TAG_INT) {
            if (out_val) *out_val = (double)JS_VALUE_GET_INT(v);
            return 1;
        }
        if (JS_TAG_IS_FLOAT64(tag)) {
            if (out_val) *out_val = JS_VALUE_GET_FLOAT64(v);
            return 1;
        }
    }
    return 0;
}

BQS_EXPORT int32_t bqs_app_as_str_begin(
    uint64_t handle,
    uint64_t val_id,
    int32_t *out_is_str,
    size_t *out_len) {
    if (val_id < 4ULL || BQS_APP_IS_I32_VAL(val_id)) {
        if (out_is_str) *out_is_str = 0;
        if (out_len) *out_len = 0;
        return BQS_APP_STATUS_OK;
    }
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = val_id;
    vm->op = BQS_APP_OP_AS_STR;
    bqs_app_switch_to_worker(vm);
    if (out_is_str) *out_is_str = vm->res_flag;
    if (out_len) *out_len = (size_t)vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_get_prop(
    uint64_t handle,
    uint64_t obj_id,
    const uint8_t *key,
    size_t key_len,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = obj_id;
    vm->arg_ptr_0 = key;
    vm->arg_len_0 = key_len;
    vm->op = BQS_APP_OP_GET_PROP;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_set_prop(
    uint64_t handle,
    uint64_t obj_id,
    const uint8_t *key,
    size_t key_len,
    uint64_t val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = obj_id;
    vm->arg_u64_1 = val_id;
    vm->arg_ptr_0 = key;
    vm->arg_len_0 = key_len;
    vm->op = BQS_APP_OP_SET_PROP;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_eval_script_begin(
    uint64_t handle,
    const uint8_t *filename,
    size_t filename_len,
    const uint8_t *source,
    size_t source_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = filename;
    vm->arg_len_0 = filename_len;
    vm->arg_ptr_1 = source;
    vm->arg_len_1 = source_len;
    vm->op = BQS_APP_OP_EVAL_SCRIPT;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_eval_module_begin(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len,
    const uint8_t *source,
    size_t source_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = specifier;
    vm->arg_len_0 = specifier_len;
    vm->arg_ptr_1 = source;
    vm->arg_len_1 = source_len;
    vm->op = BQS_APP_OP_EVAL_MODULE;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_call_fn_begin(
    uint64_t handle,
    uint64_t callee_id,
    uint64_t receiver_id,
    const uint8_t *args_le,
    size_t args_bytes_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = callee_id;
    vm->arg_u64_1 = receiver_id;
    vm->arg_ptr_0 = args_le;
    vm->arg_len_0 = args_bytes_len;
    vm->op = BQS_APP_OP_CALL_FN;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_byte_length(uint64_t handle, uint64_t val_id, uint64_t *out_len) {
    if (val_id < 4ULL || BQS_APP_IS_I32_VAL(val_id)) return 0;
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    vm->arg_u64_0 = val_id;
    vm->op = BQS_APP_OP_BYTE_LENGTH;
    bqs_app_switch_to_worker(vm);
    if (out_len) *out_len = vm->res_u64;
    return vm->res_flag;
}

BQS_EXPORT int32_t bqs_app_copy_bytes(
    uint64_t handle,
    uint64_t val_id,
    uint8_t *dst,
    size_t dst_cap,
    uint64_t *out_copied) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_u64_0 = val_id;
    vm->arg_mut_ptr = dst;
    vm->arg_mut_cap = dst_cap;
    vm->op = BQS_APP_OP_COPY_BYTES;
    bqs_app_switch_to_worker(vm);
    if (out_copied) *out_copied = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_new_uint8_array(
    uint64_t handle,
    const uint8_t *data,
    size_t data_len,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = data;
    vm->arg_len_0 = data_len;
    vm->op = BQS_APP_OP_NEW_UINT8_ARRAY;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_new_array_buffer(
    uint64_t handle,
    const uint8_t *data,
    size_t data_len,
    uint64_t *out_val_id) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = data;
    vm->arg_len_0 = data_len;
    vm->op = BQS_APP_OP_NEW_ARRAY_BUFFER;
    bqs_app_switch_to_worker(vm);
    if (out_val_id) *out_val_id = vm->res_u64;
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_submit_packed_ops_begin(
    uint64_t handle,
    const uint8_t *ops,
    size_t ops_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = ops;
    vm->arg_len_0 = ops_len;
    vm->op = BQS_APP_OP_SUBMIT_PACKED_OPS;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT size_t bqs_app_bytecode_version(uint8_t *dst, size_t cap) {
    size_t len = strlen(BQS_APP_BYTECODE_VERSION);
    if (dst && cap > 0) {
        size_t n = len < cap ? len : cap;
        memcpy(dst, BQS_APP_BYTECODE_VERSION, n);
    }
    return len;
}

static bool bqs_app_is_ident_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '$';
}

/* Heuristic module detector: true when source has ES module `export` or static `import` syntax. */
static bool bqs_app_looks_like_module(const char *src, size_t len) {
    for (size_t i = 0; i < len; i++) {
        if (i + 6 <= len && memcmp(src + i, "export", 6) == 0) {
            bool left_ok = (i == 0 || !bqs_app_is_ident_char((unsigned char)src[i - 1]));
            bool right_ok = (i + 6 == len || !bqs_app_is_ident_char((unsigned char)src[i + 6]));
            if (left_ok && right_ok) {
                return true;
            }
        }
        if (i + 6 <= len && memcmp(src + i, "import", 6) == 0) {
            bool left_ok = (i == 0 || !bqs_app_is_ident_char((unsigned char)src[i - 1]));
            bool right_ok = (i + 6 == len || !bqs_app_is_ident_char((unsigned char)src[i + 6]));
            if (left_ok && right_ok) {
                size_t p = i + 6;
                while (p < len && (src[p] == ' ' || src[p] == '\t' || src[p] == '\n' || src[p] == '\r')) {
                    p++;
                }
                /* Exclude dynamic import(...) and import.meta */
                if (p < len && src[p] != '(' && src[p] != '.') {
                    return true;
                }
            }
        }
    }
    return false;
}

static int bqs_app_compile_stub_init(JSContext *ctx, JSModuleDef *m) {
    (void)ctx;
    (void)m;
    return 0;
}

static JSModuleDef *bqs_app_compile_stub_loader(
    JSContext *ctx,
    const char *module_name,
    void *opaque) {
    (void)opaque;
    return JS_NewCModule(ctx, module_name, bqs_app_compile_stub_init);
}

static int32_t bqs_app_compile_exception_kind(JSContext *ctx, JSValueConst exc) {
    if (!JS_IsError(exc)) {
        return BQS_DIAG_RUNTIME_THROW;
    }
    JSValue name_v = JS_GetPropertyStr(ctx, exc, "name");
    if (JS_IsException(name_v)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
        return BQS_DIAG_RUNTIME_THROW;
    }
    const char *name = JS_IsString(name_v) ? JS_ToCString(ctx, name_v) : NULL;
    int32_t kind = BQS_DIAG_RUNTIME_THROW;
    if (name && strcmp(name, "SyntaxError") == 0) {
        JSValue msg_v = JS_GetPropertyStr(ctx, exc, "message");
        if (JS_IsException(msg_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            msg_v = JS_UNDEFINED;
        }
        const char *msg = JS_IsString(msg_v) ? JS_ToCString(ctx, msg_v) : NULL;
        if (msg && strstr(msg, "stack overflow") != NULL) {
            kind = BQS_DIAG_STACK_OVERFLOW;
        } else {
            kind = BQS_DIAG_SYNTAX;
        }
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, msg_v);
    }
    if (name) JS_FreeCString(ctx, name);
    JS_FreeValue(ctx, name_v);
    return kind;
}

BQS_EXPORT int32_t bqs_app_compile_bytecode(
    const uint8_t *source,
    size_t source_len,
    const uint8_t *filename,
    size_t filename_len,
    int32_t strip,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    if (!source || source_len == 0) {
        bqs_app_write_err("bytecode source must not be empty", BQS_DIAG_SYNTAX,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_APP_STATUS_ERR;
    }

    char *src_copy = (char *)malloc(source_len + 1);
    char *fn_copy = (char *)malloc(filename_len + 1);
    if (!src_copy || !fn_copy) {
        free(src_copy);
        free(fn_copy);
        bqs_app_write_err("out of memory", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_APP_STATUS_ERR;
    }
    memcpy(src_copy, source, source_len);
    src_copy[source_len] = '\0';
    if (filename_len > 0 && filename) memcpy(fn_copy, filename, filename_len);
    fn_copy[filename_len] = '\0';

    JSRuntime *rt = JS_NewRuntime();
    if (!rt) {
        free(src_copy);
        free(fn_copy);
        bqs_app_write_err("failed to create bytecode compiler runtime", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_APP_STATUS_ERR;
    }
    /* Resolve static ES imports to empty placeholders while compiling bytecode;
       JS_WriteModule serializes only module names and import/export metadata,
       and runtime JS_ResolveModule links real modules via bqs_app_module_loader. */
    JS_SetModuleLoaderFunc(rt, NULL, bqs_app_compile_stub_loader, NULL);
    JSContext *ctx = JS_NewContext(rt);
    if (!ctx) {
        JS_FreeRuntime(rt);
        free(src_copy);
        free(fn_copy);
        bqs_app_write_err("failed to create bytecode compiler context", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_APP_STATUS_ERR;
    }

    bool is_mod = bqs_app_looks_like_module(src_copy, source_len);
    int eval_flags = (is_mod ? JS_EVAL_TYPE_MODULE : JS_EVAL_TYPE_GLOBAL) | JS_EVAL_FLAG_COMPILE_ONLY;
    JSValue val = JS_Eval(ctx, src_copy, source_len, fn_copy[0] ? fn_copy : "<bytecode>", eval_flags);
    if (JS_IsException(val)) {
        JSValue exc = JS_GetException(ctx);
        int32_t err_kind = bqs_app_compile_exception_kind(ctx, exc);
        const char *emsg = JS_ToCString(ctx, exc);
        bqs_app_write_err(emsg ? emsg : "bytecode compilation failed", err_kind,
                          err_buf, err_cap, out_err_len, out_err_kind);
        if (emsg) JS_FreeCString(ctx, emsg);
        JS_FreeValue(ctx, exc);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        free(src_copy);
        free(fn_copy);
        return BQS_APP_STATUS_ERR;
    }

    int wflags = JS_WRITE_OBJ_BYTECODE;
    if (strip == BQS_APP_STRIP_SOURCE) {
        wflags |= JS_WRITE_OBJ_STRIP_SOURCE;
    } else if (strip == BQS_APP_STRIP_ALL) {
        wflags |= JS_WRITE_OBJ_STRIP_SOURCE;
        if (!bqs_app_has_dynamic_import(src_copy, source_len)) {
            wflags |= JS_WRITE_OBJ_STRIP_DEBUG;
        }
    }

    size_t bc_len = 0;
    uint8_t *bc = JS_WriteObject(ctx, &bc_len, val, wflags);
    /* NEVER call JS_FreeValue on JS_TAG_MODULE! */
    if (!JS_IsModule(val)) {
        JS_FreeValue(ctx, val);
    }
    if (!bc) {
        JSValue exc = JS_GetException(ctx);
        const char *emsg = JS_ToCString(ctx, exc);
        bqs_app_write_err(emsg ? emsg : "JS_WriteObject failed", BQS_DIAG_RUNTIME_THROW,
                          err_buf, err_cap, out_err_len, out_err_kind);
        if (emsg) JS_FreeCString(ctx, emsg);
        JS_FreeValue(ctx, exc);
        JS_FreeContext(ctx);
        JS_FreeRuntime(rt);
        free(src_copy);
        free(fn_copy);
        return BQS_APP_STATUS_ERR;
    }

    size_t vlen = strlen(BQS_APP_BYTECODE_VERSION);
    size_t hdr_len = 4u + 1u + 2u + vlen + 1u;
    size_t total_len = hdr_len + bc_len;
    if (out_len) *out_len = total_len;

    int32_t rc = BQS_APP_STATUS_OK;
    if (!out_buf || out_cap < total_len) {
        rc = BQS_APP_STATUS_NEED_GROW;
    } else {
        memcpy(out_buf, BQS_APP_BYTECODE_MAGIC, 4);
        out_buf[4] = (uint8_t)(strip & 0xFF);
        out_buf[5] = (uint8_t)(vlen & 0xFFu);
        out_buf[6] = (uint8_t)((vlen >> 8) & 0xFFu);
        memcpy(out_buf + 7, BQS_APP_BYTECODE_VERSION, vlen);
        out_buf[7 + vlen] = is_mod ? 1u : 0u;
        memcpy(out_buf + hdr_len, bc, bc_len);
    }

    js_free(ctx, bc);
    JS_FreeContext(ctx);
    JS_FreeRuntime(rt);
    free(src_copy);
    free(fn_copy);
    return rc;
}

BQS_EXPORT int32_t bqs_app_eval_bytecode_begin(
    uint64_t handle,
    const uint8_t *bytes,
    size_t bytes_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = bytes;
    vm->arg_len_0 = bytes_len;
    vm->op = BQS_APP_OP_EVAL_BYTECODE;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT int32_t bqs_app_load_chunk_begin(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len,
    const uint8_t *payload,
    size_t payload_len,
    int32_t kind) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return BQS_APP_STATUS_ERR;
    vm->arg_ptr_0 = specifier;
    vm->arg_len_0 = specifier_len;
    vm->arg_ptr_1 = payload;
    vm->arg_len_1 = payload_len;
    vm->arg_i32_0 = kind;
    vm->op = BQS_APP_OP_LOAD_CHUNK;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT void bqs_app_invalidate_module_cache(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return;
    vm->arg_ptr_0 = specifier;
    vm->arg_len_0 = specifier_len;
    vm->op = BQS_APP_OP_INVALIDATE_CACHE;
    bqs_app_switch_to_worker(vm);
}

BQS_EXPORT int32_t bqs_app_resume(
    uint64_t handle,
    int32_t reply_kind,
    uint64_t val_or_host_id,
    int32_t diag_kind,
    const uint8_t *payload,
    size_t payload_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm || !vm->active_frame) return BQS_APP_STATUS_ERR;
    BqsAppDispatchFrame *f = vm->active_frame;
    f->reply_kind = reply_kind;
    f->reply_val_or_host_id = val_or_host_id;
    f->reply_diag_kind = diag_kind;
    bqs_app_buf_clear(&f->reply_payload);
    f->reply_payload_view = NULL;
    f->reply_payload_view_len = 0;
    if (payload && payload_len > 0) {
        if (reply_kind == BQS_APP_REPLY_BYTES) {
            /* Zero-copy view: caller's slice stays live during synchronous coroutine resume. */
            f->reply_payload_view = payload;
            f->reply_payload_view_len = payload_len;
        } else {
            bqs_app_buf_set(&f->reply_payload, payload, payload_len);
        }
    }
    vm->op = BQS_APP_OP_RESUME;
    bqs_app_switch_to_worker(vm);
    return vm->status;
}

BQS_EXPORT uint64_t bqs_app_result_val(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    return vm ? vm->res_u64 : BQS_APP_VAL_UNDEFINED;
}

BQS_EXPORT size_t bqs_app_out_len(uint64_t handle) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    return vm ? vm->out_buf.len : 0;
}

BQS_EXPORT size_t bqs_app_out_copy(uint64_t handle, uint8_t *dst, size_t cap) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    return bqs_app_copy_buf(&vm->out_buf, dst, cap);
}

BQS_EXPORT int32_t bqs_app_req_meta(
    uint64_t handle,
    int32_t *out_kind,
    uint32_t *out_class_id,
    uint64_t *out_host_id,
    uint32_t *out_member_id,
    uint64_t *out_receiver,
    uint32_t *out_argc,
    size_t *out_name_len,
    size_t *out_payload_len) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm || !vm->active_frame) return 0;
    BqsAppDispatchFrame *f = vm->active_frame;
    if (out_kind) *out_kind = f->req_kind;
    if (out_class_id) *out_class_id = f->req_class_id;
    if (out_host_id) *out_host_id = f->req_host_id;
    if (out_member_id) *out_member_id = f->req_member_id;
    if (out_receiver) *out_receiver = f->req_receiver;
    if (out_argc) *out_argc = f->req_argc;
    if (out_name_len) {
        *out_name_len = f->req_name_view ? f->req_name_view_len : f->req_name.len;
    }
    if (out_payload_len) {
        *out_payload_len = f->req_payload_view ? f->req_payload_view_len : f->req_payload.len;
    }
    return 1;
}

BQS_EXPORT uint64_t bqs_app_req_arg(uint64_t handle, uint32_t idx) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm || !vm->active_frame || idx >= vm->active_frame->req_argc) {
        return BQS_APP_VAL_UNDEFINED;
    }
    return vm->active_frame->req_args[idx];
}

BQS_EXPORT size_t bqs_app_req_copy_name(uint64_t handle, uint8_t *dst, size_t cap) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm || !vm->active_frame) return 0;
    BqsAppDispatchFrame *f = vm->active_frame;
    if (f->req_name_view) {
        size_t n = f->req_name_view_len < cap ? f->req_name_view_len : cap;
        if (n > 0 && dst) {
            memcpy(dst, f->req_name_view, n);
        }
        return n;
    }
    return bqs_app_copy_buf(&f->req_name, dst, cap);
}

BQS_EXPORT size_t bqs_app_req_copy_payload(uint64_t handle, uint8_t *dst, size_t cap) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm || !vm->active_frame) return 0;
    BqsAppDispatchFrame *f = vm->active_frame;
    if (f->req_payload_view) {
        size_t n = f->req_payload_view_len < cap ? f->req_payload_view_len : cap;
        if (n > 0 && dst) {
            memcpy(dst, f->req_payload_view, n);
        }
        return n;
    }
    return bqs_app_copy_buf(&f->req_payload, dst, cap);
}

BQS_EXPORT int32_t bqs_app_diag_meta(
    uint64_t handle,
    int32_t *out_kind,
    int32_t *out_has_line,
    uint32_t *out_line,
    int32_t *out_has_col,
    uint32_t *out_col) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    if (out_kind) *out_kind = vm->diag_kind;
    if (out_has_line) *out_has_line = vm->diag_has_line ? 1 : 0;
    if (out_line) *out_line = vm->diag_line;
    if (out_has_col) *out_has_col = vm->diag_has_col ? 1 : 0;
    if (out_col) *out_col = vm->diag_col;
    return 1;
}

BQS_EXPORT size_t bqs_app_diag_len(uint64_t handle, int32_t field) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return vm->diag_message.len;
    if (field == 1) return vm->diag_specifier.len;
    if (field == 2) return vm->diag_stack.len;
    return 0;
}

BQS_EXPORT size_t bqs_app_diag_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap) {
    BqsAppVm *vm = bqs_app_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return bqs_app_copy_buf(&vm->diag_message, dst, cap);
    if (field == 1) return bqs_app_copy_buf(&vm->diag_specifier, dst, cap);
    if (field == 2) return bqs_app_copy_buf(&vm->diag_stack, dst, cap);
    return 0;
}
