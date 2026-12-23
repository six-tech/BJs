/*
 * Coarse C shim embedding QuickJS-NG v0.18.0 for Blood's bquickjs package.
 * Enforces counting-allocator memory limits, stack limits with CHECK_STACK_ROOM,
 * interrupt-based step budgets with counter draining, HARDEN bootstrap,
 * static + cyclic ES modules, and sync native dispatch via a single-threaded
 * coroutine trampoline (Windows Fiber / POSIX ping-pong pthread).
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
#if defined(__APPLE__)
#include <malloc/malloc.h>
#else
#include <malloc.h>
#endif
#endif

#include <limits.h>
#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "bquickjs_shim.h"
#include "vendor/quickjs.h"

#define BQS_SETUP_STACK_LIMIT (256u * 1024u)
#define BQS_MIN_STACK_LIMIT   (16u * 1024u)
#define BQS_CHECK_STACK_ROOM  (64u * 1024u)
#define BQS_MAX_VALUE_DEPTH   128
#define BQS_FIBER_RESERVE_MIN (4u * 1024u * 1024u)
#define BQS_FIBER_COMMIT      (256u * 1024u)

#define BQS_NATIVE_BRIDGE     "dxn.dtcg/native"
#define BQS_FREEZE_MODULE     "dxn.dtcg/freeze"
#define BQS_TRIP_GLOBAL       "__dxn_dtcg_trip"
#define BQS_BRIDGE_GLOBAL     "__dxn_dtcg_native_call"

#define BQS_TRIP_NONE   0
#define BQS_TRIP_MEMORY 1
#define BQS_TRIP_STACK  2
#define BQS_TRIP_STEPS  3

#define BQS_OP_NONE        0
#define BQS_OP_SETUP       1
#define BQS_OP_EVAL_MODULE 2
#define BQS_OP_EVAL_EXPR   3
#define BQS_OP_EXIT        4

#define BQS_STATE_IDLE     0
#define BQS_STATE_RUNNING  1
#define BQS_STATE_DISPATCH 2

static size_t bqs_platform_usable_size(const void *ptr) {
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

typedef struct BqsBuf {
    char *data;
    size_t len;
    size_t cap;
} BqsBuf;

static void bqs_buf_free(BqsBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static void bqs_buf_clear(BqsBuf *b) {
    b->len = 0;
    if (b->data) {
        b->data[0] = '\0';
    }
}

static bool bqs_buf_reserve(BqsBuf *b, size_t extra) {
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
    char *p = (char *)realloc(b->data, new_cap);
    if (!p) {
        return false;
    }
    b->data = p;
    b->cap = new_cap;
    return true;
}

static bool bqs_buf_append_bytes(BqsBuf *b, const char *src, size_t len) {
    if (!bqs_buf_reserve(b, len)) {
        return false;
    }
    if (len > 0) {
        memcpy(b->data + b->len, src, len);
    }
    b->len += len;
    b->data[b->len] = '\0';
    return true;
}

static bool bqs_buf_append_cstr(BqsBuf *b, const char *s) {
    return s ? bqs_buf_append_bytes(b, s, strlen(s)) : true;
}

static bool bqs_buf_set_bytes(BqsBuf *b, const char *src, size_t len) {
    bqs_buf_clear(b);
    return bqs_buf_append_bytes(b, src, len);
}

static bool bqs_buf_set_cstr(BqsBuf *b, const char *s) {
    return bqs_buf_set_bytes(b, s ? s : "", s ? strlen(s) : 0);
}

static bool bqs_buf_append_json_str(BqsBuf *b, const char *s, size_t len) {
    static const char hex[] = "0123456789abcdef";
    if (!bqs_buf_append_bytes(b, "\"", 1)) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        switch (c) {
        case '"':
            if (!bqs_buf_append_bytes(b, "\\\"", 2)) return false;
            break;
        case '\\':
            if (!bqs_buf_append_bytes(b, "\\\\", 2)) return false;
            break;
        case '\b':
            if (!bqs_buf_append_bytes(b, "\\b", 2)) return false;
            break;
        case '\f':
            if (!bqs_buf_append_bytes(b, "\\f", 2)) return false;
            break;
        case '\n':
            if (!bqs_buf_append_bytes(b, "\\n", 2)) return false;
            break;
        case '\r':
            if (!bqs_buf_append_bytes(b, "\\r", 2)) return false;
            break;
        case '\t':
            if (!bqs_buf_append_bytes(b, "\\t", 2)) return false;
            break;
        default:
            if (c < 0x20) {
                char esc[6] = { '\\', 'u', '0', '0', hex[(c >> 4) & 0xf], hex[c & 0xf] };
                if (!bqs_buf_append_bytes(b, esc, 6)) return false;
            } else {
                char ch = (char)c;
                if (!bqs_buf_append_bytes(b, &ch, 1)) return false;
            }
            break;
        }
    }
    return bqs_buf_append_bytes(b, "\"", 1);
}

static size_t bqs_copy_out(const BqsBuf *src, uint8_t *dst, size_t cap) {
    if (dst && cap > 0 && src->len > 0) {
        size_t n = src->len < cap ? src->len : cap;
        memcpy(dst, src->data, n);
    }
    return src->len;
}

typedef struct BqsModule {
    char *spec;
    char *code;
    size_t code_len;
    bool is_native;
    bool compiled;
    bool evaluated;
    JSModuleDef *mod_def;
} BqsModule;

typedef struct BqsExprEntry {
    char *spec;
    char *src;
    size_t src_len;
    JSValue fn;
} BqsExprEntry;

typedef struct BqsGuard {
    size_t memory_limit;
    size_t stack_limit;
    size_t stack_threshold;
    size_t step_budget;
    size_t used;
    uintptr_t stack_base;
    size_t ticks;
    int tripped;       /* BQS_TRIP_MEMORY or BQS_TRIP_STACK (terminal) */
    bool steps_tripped;
    bool draining;
    bool enforcing;
    bool abort_flag;
} BqsGuard;

typedef struct BqsEngine {
    BqsGuard guard;
    bool harden;
    size_t max_result_nodes;

    JSRuntime *rt;
    JSContext *ctx;
    JSValue object_prototype;
    JSValue deep_freeze_fn;
    JSValue drain_fn;
    JSValue is_overflow_fn;
    bool has_object_prototype;
    bool has_deep_freeze;
    bool has_drain;
    bool has_is_overflow;

    BqsModule *modules;
    size_t modules_len;
    size_t modules_cap;

    BqsExprEntry *exprs;
    size_t exprs_len;
    size_t exprs_cap;

    /* Operation arguments & coroutine state */
    int op;
    int state;
    bool abort_flag;
    int status;

    BqsBuf op_spec;
    BqsBuf op_src;
    BqsBuf op_args;

    BqsBuf out_buf;

    BqsBuf req_module;
    BqsBuf req_export;
    BqsBuf req_args;

    bool reply_ok;
    BqsBuf reply_buf;

    int32_t diag_kind;
    bool diag_has_line;
    uint32_t diag_line;
    bool diag_has_col;
    uint32_t diag_col;
    BqsBuf diag_message;
    BqsBuf diag_specifier;
    BqsBuf diag_stack;

#ifdef _WIN32
    LPVOID js_fiber;
    LPVOID caller_fiber;
    bool caller_converted;
#else
    pthread_t thread;
    bool thread_started;
    pthread_mutex_t mu;
    pthread_cond_t cv_worker;
    pthread_cond_t cv_caller;
    int turn; /* 0 = caller, 1 = worker */
#endif
} BqsEngine;

/* ---------- Hardening, Freeze & Bridge Sources (exact parity with dXn.Dtcg) ---------- */

static const char *BQS_HARDEN_SOURCE =
"(() => {\n"
"  \"use strict\";\n"
"  const deny = (label) => function () {\n"
"    throw new TypeError(label + \" is not available in expressions\");\n"
"  };\n"
"  const replace = (fn, value) => {\n"
"    Object.defineProperty(Object.getPrototypeOf(fn), \"constructor\", {\n"
"      value, writable: false, enumerable: false, configurable: false,\n"
"    });\n"
"  };\n"
"  const blocked = deny(\"the Function constructor\");\n"
"  blocked.prototype = Function.prototype;\n"
"  replace(function () {}, blocked);\n"
"  replace(async function () {}, deny(\"the AsyncFunction constructor\"));\n"
"  replace(function* () {}, deny(\"the GeneratorFunction constructor\"));\n"
"  replace(async function* () {}, deny(\"the AsyncGeneratorFunction constructor\"));\n"
"  const promise = (async () => {})();\n"
"  replace(promise, deny(\"Promise\"));\n"
"  Object.defineProperty(globalThis, \"Function\", { value: blocked, writable: false, configurable: false });\n"
"  delete globalThis.eval;\n"
"  delete globalThis.queueMicrotask;\n"
"  {\n"
"    const OriginalRegExp = RegExp;\n"
"    const sourceOf = Object.getOwnPropertyDescriptor(RegExp.prototype, \"source\").get;\n"
"    const matchSymbol = Symbol.match;\n"
"    const isRegExp = (value) => {\n"
"      try { sourceOf.call(value); return value !== OriginalRegExp.prototype; } catch (e) { return false; }\n"
"    };\n"
"    const checkPattern = (pattern, flags) => {\n"
"      const nests = typeof flags === \"string\" && flags.includes(\"v\");\n"
"      let groups = 0;\n"
"      let classes = 0;\n"
"      for (let index = 0; index < pattern.length; index++) {\n"
"        const next = pattern[index];\n"
"        if (next === \"\\\\\") index++;\n"
"        else if (next === \"[\") classes = nests ? classes + 1 : 1;\n"
"        else if (next === \"]\") classes = classes > 0 ? classes - 1 : 0;\n"
"        else if (next === \"(\" && classes === 0) groups++;\n"
"        else if (next === \")\" && classes === 0) groups = groups > 0 ? groups - 1 : 0;\n"
"        if (groups + classes > 20) {\n"
"          throw new SyntaxError(\"Invalid regular expression: the pattern nests too deeply\");\n"
"        }\n"
"      }\n"
"    };\n"
"    const prepare = (pattern, flags) => {\n"
"      if (isRegExp(pattern)) return [pattern, flags];\n"
"      if (pattern !== null && typeof pattern === \"object\" && pattern[matchSymbol]) {\n"
"        const source = pattern.source;\n"
"        return [source === undefined ? \"\" : String(source), flags === undefined ? pattern.flags : flags];\n"
"      }\n"
"      const source = pattern === undefined ? \"\" : String(pattern);\n"
"      return [source, flags];\n"
"    };\n"
"    const WrappedRegExp = function RegExp(pattern, flags) {\n"
"      if (new.target === undefined && isRegExp(pattern) && flags === undefined\n"
"          && pattern.constructor === WrappedRegExp) {\n"
"        return pattern;\n"
"      }\n"
"      const [source, sourceFlags] = prepare(pattern, flags);\n"
"      const flagText = sourceFlags === undefined ? undefined : String(sourceFlags);\n"
"      if (typeof source === \"string\") checkPattern(source, flagText === undefined ? \"\" : flagText);\n"
"      return new.target === undefined\n"
"        ? OriginalRegExp(source, flagText)\n"
"        : Reflect.construct(OriginalRegExp, [source, flagText], new.target);\n"
"    };\n"
"    for (const key of Reflect.ownKeys(OriginalRegExp)) {\n"
"      if (key === \"length\" || key === \"name\" || key === \"prototype\") continue;\n"
"      Object.defineProperty(WrappedRegExp, key, Object.getOwnPropertyDescriptor(OriginalRegExp, key));\n"
"    }\n"
"    Object.defineProperty(WrappedRegExp, \"prototype\", { value: OriginalRegExp.prototype, writable: false, enumerable: false, configurable: false });\n"
"    Object.defineProperty(OriginalRegExp.prototype, \"constructor\", { value: WrappedRegExp, writable: true, enumerable: false, configurable: true });\n"
"    Object.defineProperty(globalThis, \"RegExp\", { value: WrappedRegExp, writable: true, enumerable: false, configurable: true });\n"
"    delete OriginalRegExp.prototype.compile;\n"
"    for (const [name, symbol] of [[\"match\", Symbol.match], [\"matchAll\", Symbol.matchAll], [\"search\", Symbol.search]]) {\n"
"      const original = String.prototype[name];\n"
"      const wrapped = {\n"
"        [name](regexp) {\n"
"          if (regexp !== undefined && regexp !== null && (typeof regexp === \"object\" || typeof regexp === \"function\")\n"
"              && typeof regexp[symbol] === \"function\") {\n"
"            return Reflect.apply(original, this, [regexp]);\n"
"          }\n"
"          const source = regexp === undefined ? undefined : String(regexp);\n"
"          if (source !== undefined) checkPattern(source, \"\");\n"
"          return Reflect.apply(original, this, [source]);\n"
"        },\n"
"      }[name];\n"
"      Object.defineProperty(String.prototype, name, { value: wrapped, writable: true, enumerable: false, configurable: true });\n"
"    }\n"
"  }\n"
"  delete Array.fromAsync;\n"
"  delete globalThis.AsyncDisposableStack;\n"
"  Object.defineProperty(Math, \"random\", { value: deny(\"Math.random\"), writable: false, configurable: false });\n"
"  for (const name of [\"prepareStackTrace\", \"stackTraceLimit\"]) {\n"
"    Object.defineProperty(Error, name, { value: undefined, writable: false, configurable: false });\n"
"  }\n"
"  const tamed = [\n"
"    \"constructor\", \"toString\", \"toLocaleString\", \"valueOf\", \"hasOwnProperty\", \"isPrototypeOf\",\n"
"    \"propertyIsEnumerable\", \"toJSON\", \"name\", \"message\",\n"
"  ];\n"
"  const pending = [];\n"
"  const visit = (value) => {\n"
"    if ((typeof value === \"object\" && value !== null) || typeof value === \"function\") pending.push(value);\n"
"  };\n"
"  const tame = (proto) => {\n"
"    for (const name of tamed) {\n"
"      const d = Object.getOwnPropertyDescriptor(proto, name);\n"
"      if (!d || !(\"value\" in d) || !d.writable) continue;\n"
"      const value = d.value;\n"
"      visit(value);\n"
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
"  const iteratorOf = (value) => Object.getPrototypeOf(value[Symbol.iterator]());\n"
"  const roots = [\n"
"    globalThis,\n"
"    promise,\n"
"    Object.getPrototypeOf(function* () {}),\n"
"    Object.getPrototypeOf(async function () {}),\n"
"    Object.getPrototypeOf(async function* () {}),\n"
"    Object.getPrototypeOf((function* () {})()),\n"
"    Object.getPrototypeOf((async function* () {})()),\n"
"    iteratorOf([]),\n"
"    iteratorOf(\"\"),\n"
"    iteratorOf(new Map()),\n"
"    iteratorOf(new Set()),\n"
"    Object.getPrototypeOf(iteratorOf([])),\n"
"    Object.getPrototypeOf(\"a\".matchAll(/a/g)),\n"
"    Object.getPrototypeOf([].values().map((x) => x)),\n"
"    Object.getPrototypeOf(Iterator.from({ next() { return { done: true }; } })),\n"
"  ];\n"
"  roots.forEach(visit);\n"
"  const seen = new Set();\n"
"  while (pending.length > 0) {\n"
"    const value = pending.pop();\n"
"    if (seen.has(value)) continue;\n"
"    seen.add(value);\n"
"    if (value !== globalThis && Object.prototype.hasOwnProperty.call(value, \"constructor\")) tame(value);\n"
"    for (const key of Reflect.ownKeys(value)) {\n"
"      const d = Object.getOwnPropertyDescriptor(value, key);\n"
"      if (\"value\" in d) visit(d.value);\n"
"      else { visit(d.get); visit(d.set); }\n"
"    }\n"
"    visit(Object.getPrototypeOf(value));\n"
"  }\n"
"  for (const value of seen) Object.freeze(value);\n"
"  const freeze = Object.freeze;\n"
"  const isFrozen = Object.isFrozen;\n"
"  const values = Object.values;\n"
"  const deepFreeze = (value) => {\n"
"    if (typeof value === \"object\" && value !== null && !isFrozen(value)) {\n"
"      freeze(value);\n"
"      for (const item of values(value)) deepFreeze(item);\n"
"    }\n"
"    return value;\n"
"  };\n"
"  const drain = () => { for (;;) {} };\n"
"  return [deepFreeze, drain];\n"
"})()\n";

static const char *BQS_UNHARDENED_HELPERS =
"(() => {\n"
"  \"use strict\";\n"
"  const freeze = Object.freeze;\n"
"  const isFrozen = Object.isFrozen;\n"
"  const values = Object.values;\n"
"  const deepFreeze = (value) => {\n"
"    if (typeof value === \"object\" && value !== null && !isFrozen(value)) {\n"
"      freeze(value);\n"
"      for (const item of values(value)) deepFreeze(item);\n"
"    }\n"
"    return value;\n"
"  };\n"
"  const drain = () => { for (;;) {} };\n"
"  return [deepFreeze, drain];\n"
"})()\n";

static const char *BQS_FREEZE_SOURCE =
"const trip = globalThis.__dxn_dtcg_trip;\n"
"const { freeze, getOwnPropertyDescriptor, getPrototypeOf, defineProperty } = Object;\n"
"const { ownKeys } = Reflect;\n"
"const rangeError = RangeError.prototype;\n"
"const syntaxError = SyntaxError.prototype;\n"
"const suppressedError = typeof SuppressedError === \"function\" ? SuppressedError.prototype : null;\n"
"const aggregateError = AggregateError.prototype;\n"
"const isArray = Array.isArray;\n"
"const own = (object, key) => {\n"
"  const descriptor = getOwnPropertyDescriptor(object, key);\n"
"  return descriptor !== undefined && \"value\" in descriptor ? descriptor.value : undefined;\n"
"};\n"
"const isOverflow = (caught) => {\n"
"  const pending = [caught];\n"
"  const seen = new WeakSet();\n"
"  while (pending.length > 0) {\n"
"    const value = pending.pop();\n"
"    if (typeof value !== \"object\" || value === null || seen.has(value)) continue;\n"
"    seen.add(value);\n"
"    const prototype = getPrototypeOf(value);\n"
"    if (prototype === rangeError || prototype === syntaxError) {\n"
"      const message = own(value, \"message\");\n"
"      if ((prototype === rangeError && message === \"Maximum call stack size exceeded\")\n"
"          || (prototype === syntaxError && message === \"stack overflow\")) {\n"
"        return true;\n"
"      }\n"
"    } else if (prototype === suppressedError) {\n"
"      pending.push(own(value, \"error\"), own(value, \"suppressed\"));\n"
"    } else if (prototype === aggregateError) {\n"
"      const errors = own(value, \"errors\");\n"
"      if (isArray(errors)) for (let index = 0; index < errors.length; index++) pending.push(own(errors, index));\n"
"    }\n"
"  }\n"
"  return false;\n"
"};\n"
"const check = (caught) => {\n"
"  if (isOverflow(caught)) trip();\n"
"};\n"
"const TypeErrorConstructor = TypeError;\n"
"const objectPrototype = Object.prototype;\n"
"const arrayPrototype = Array.prototype;\n"
"const functionPrototype = Function.prototype;\n"
"const done = new WeakSet();\n"
"const isObject = (value) => (typeof value === \"object\" && value !== null) || typeof value === \"function\";\n"
"const tame = (object) => {\n"
"  for (const key of ownKeys(object)) {\n"
"    const descriptor = getOwnPropertyDescriptor(object, key);\n"
"    if (!(\"value\" in descriptor) || !descriptor.configurable) continue;\n"
"    const value = descriptor.value;\n"
"    const accessors = {\n"
"      get() { return value; },\n"
"      set(next) {\n"
"        if (this === object) throw new TypeErrorConstructor(\"'\" + String(key) + \"' is read-only\");\n"
"        defineProperty(this, key, { value: next, writable: true, enumerable: true, configurable: true });\n"
"      },\n"
"    };\n"
"    freeze(accessors.get);\n"
"    freeze(accessors.set);\n"
"    defineProperty(object, key, { get: accessors.get, set: accessors.set, enumerable: descriptor.enumerable, configurable: false });\n"
"  }\n"
"};\n"
"const freezeAll = (...roots) => {\n"
"  const found = [];\n"
"  const prototypes = new Set();\n"
"  const add = (value) => {\n"
"    if (!done.has(value)) { done.add(value); found.push(value); }\n"
"  };\n"
"  for (const root of roots) {\n"
"    if (isObject(root)) add(root);\n"
"  }\n"
"  for (let index = 0; index < found.length; index++) {\n"
"    const value = found[index];\n"
"    let keys;\n"
"    try { keys = ownKeys(value); } catch (caught) { check(caught); continue; }\n"
"    for (const key of keys) {\n"
"      let descriptor;\n"
"      try { descriptor = getOwnPropertyDescriptor(value, key); } catch (caught) { check(caught); continue; }\n"
"      if (descriptor === undefined) continue;\n"
"      if (\"value\" in descriptor) {\n"
"        const child = descriptor.value;\n"
"        if (isObject(child)) {\n"
"          if (key === \"prototype\" && typeof value === \"function\") prototypes.add(child);\n"
"          add(child);\n"
"        }\n"
"      } else {\n"
"        if (descriptor.get !== undefined) add(descriptor.get);\n"
"        if (descriptor.set !== undefined) add(descriptor.set);\n"
"      }\n"
"    }\n"
"    let prototype;\n"
"    try { prototype = getPrototypeOf(value); } catch (caught) { check(caught); continue; }\n"
"    if (prototype !== null && prototype !== objectPrototype && prototype !== arrayPrototype\n"
"        && prototype !== functionPrototype) {\n"
"      prototypes.add(prototype);\n"
"      add(prototype);\n"
"    }\n"
"  }\n"
"  for (const value of found) {\n"
"    try {\n"
"      if (prototypes.has(value)) tame(value);\n"
"      freeze(value);\n"
"    } catch (caught) {\n"
"      check(caught);\n"
"    }\n"
"  }\n"
"};\n"
"const checked = (body, ...parameters) => {\n"
"  try { return body(...parameters); } catch (caught) { check(caught); throw caught; }\n"
"};\n"
"freeze(isOverflow);\n"
"freeze(check);\n"
"freeze(checked);\n"
"freeze(freezeAll);\n"
"export { check, checked, freezeAll, isOverflow };\n";

static const char *BQS_BRIDGE_SOURCE =
"const native = globalThis.__dxn_dtcg_native_call;\n"
"const { parse, stringify } = JSON;\n"
"const freeze = (value) => {\n"
"  if (((typeof value === \"object\" && value !== null) || typeof value === \"function\") && !Object.isFrozen(value)) {\n"
"    Object.freeze(value);\n"
"    for (const item of Object.values(value)) freeze(item);\n"
"  }\n"
"  return value;\n"
"};\n"
"const { isFinite } = Number;\n"
"const TypeErrorConstructor = TypeError;\n"
"const call = (specifier, name, args) => parse(native(specifier, name, stringify(args, function (key, value) {\n"
"  if (typeof value === \"number\" && !isFinite(value)) {\n"
"    throw new TypeErrorConstructor(this === args\n"
"      ? specifier + \".\" + name + \": argument \" + (Number(key) + 1) + \" must be a finite number\"\n"
"      : specifier + \".\" + name + \": arguments must not contain NaN or Infinity\");\n"
"  }\n"
"  return value;\n"
"})));\n"
"Object.freeze(native);\n"
"export { call, freeze };\n";

/* ---------- Guard & Counting Allocator ---------- */

static void bqs_guard_trip(BqsGuard *g, int trip) {
    if (g->tripped == BQS_TRIP_NONE) {
        g->tripped = trip;
    }
}

static bool bqs_guard_admit(BqsGuard *g, size_t size) {
    if (g->stack_base != 0) {
        volatile uint8_t marker = 0;
        uintptr_t here = (uintptr_t)&marker;
        uintptr_t depth = g->stack_base > here ? (g->stack_base - here) : 0;
        if (depth > g->stack_threshold) {
            bqs_guard_trip(g, BQS_TRIP_STACK);
        }
    }
    if (g->enforcing) {
        if (size > g->memory_limit || g->used > g->memory_limit - size) {
            bqs_guard_trip(g, BQS_TRIP_MEMORY);
            return false;
        }
    }
    return true;
}

static void *bqs_alloc_malloc(void *opaque, size_t size) {
    BqsGuard *g = (BqsGuard *)opaque;
    if (!bqs_guard_admit(g, size)) {
        return NULL;
    }
    void *p = malloc(size > 0 ? size : 1);
    if (p) {
        g->used += bqs_platform_usable_size(p);
    }
    return p;
}

static void *bqs_alloc_calloc(void *opaque, size_t count, size_t size) {
    BqsGuard *g = (BqsGuard *)opaque;
    if (count > 0 && size > SIZE_MAX / count) {
        return NULL;
    }
    size_t total = count * size;
    if (!bqs_guard_admit(g, total)) {
        return NULL;
    }
    void *p = calloc(count > 0 ? count : 1, size > 0 ? size : 1);
    if (p) {
        g->used += bqs_platform_usable_size(p);
    }
    return p;
}

static void bqs_alloc_free(void *opaque, void *ptr) {
    if (!ptr) {
        return;
    }
    BqsGuard *g = (BqsGuard *)opaque;
    size_t sz = bqs_platform_usable_size(ptr);
    if (g->used >= sz) {
        g->used -= sz;
    } else {
        g->used = 0;
    }
    free(ptr);
}

static void *bqs_alloc_realloc(void *opaque, void *ptr, size_t new_size) {
    if (!ptr) {
        return bqs_alloc_malloc(opaque, new_size);
    }
    if (new_size == 0) {
        bqs_alloc_free(opaque, ptr);
        return NULL;
    }
    BqsGuard *g = (BqsGuard *)opaque;
    size_t old_sz = bqs_platform_usable_size(ptr);
    size_t grow = new_size > old_sz ? (new_size - old_sz) : 0;
    if (!bqs_guard_admit(g, grow)) {
        return NULL;
    }
    void *np = realloc(ptr, new_size);
    if (np) {
        if (g->used >= old_sz) {
            g->used -= old_sz;
        } else {
            g->used = 0;
        }
        g->used += bqs_platform_usable_size(np);
    }
    return np;
}

static size_t bqs_alloc_usable_size(const void *ptr) {
    return bqs_platform_usable_size(ptr);
}

static const JSMallocFunctions BQS_MALLOC_FUNCS = {
    bqs_alloc_calloc,
    bqs_alloc_malloc,
    bqs_alloc_free,
    bqs_alloc_realloc,
    bqs_alloc_usable_size,
};

static int bqs_interrupt_handler(JSContext *ctx, void *opaque) {
    (void)ctx;
    BqsGuard *g = (BqsGuard *)opaque;
    if (g->abort_flag) {
        return 1;
    }
    if (g->draining) {
        g->draining = false;
        return 1;
    }
    if (g->tripped != BQS_TRIP_NONE) {
        return 1;
    }
    if (g->stack_base == 0) {
        return 0;
    }
    g->ticks += 1;
    if (g->ticks > g->step_budget) {
        g->steps_tripped = true;
        return 1;
    }
    return 0;
}

static void bqs_guard_begin(BqsEngine *vm) {
    volatile uint8_t marker = 0;
    vm->guard.stack_base = (uintptr_t)&marker;
    vm->guard.ticks = 0;
    vm->guard.steps_tripped = false;
    JS_UpdateStackTop(vm->rt);
}

static int bqs_guard_end(BqsEngine *vm) {
    vm->guard.stack_base = 0;
    if (vm->guard.tripped != BQS_TRIP_NONE) {
        return vm->guard.tripped;
    }
    if (vm->guard.steps_tripped) {
        return BQS_TRIP_STEPS;
    }
    return BQS_TRIP_NONE;
}

static void bqs_drain_counter(BqsEngine *vm) {
    if (!vm->has_drain || vm->guard.tripped != BQS_TRIP_NONE) {
        return;
    }
    vm->guard.draining = true;
    JSValue res = JS_Call(vm->ctx, vm->drain_fn, JS_UNDEFINED, 0, NULL);
    JS_FreeValue(vm->ctx, res);
    JSValue exc = JS_GetException(vm->ctx);
    JS_FreeValue(vm->ctx, exc);
    vm->guard.draining = false;
}

/* ---------- Handle Slot Table (thread-safe generation IDs) ---------- */

typedef struct BqsSlot {
    BqsEngine *engine;
    uint64_t gen;
} BqsSlot;

static BqsSlot *g_slots = NULL;
static size_t g_slots_cap = 0;
static uint64_t g_next_gen = 1;

#ifdef _WIN32
static SRWLOCK g_slots_lock = SRWLOCK_INIT;
static void bqs_lock(void) { AcquireSRWLockExclusive(&g_slots_lock); }
static void bqs_unlock(void) { ReleaseSRWLockExclusive(&g_slots_lock); }
#else
static pthread_mutex_t g_slots_lock = PTHREAD_MUTEX_INITIALIZER;
static void bqs_lock(void) { pthread_mutex_lock(&g_slots_lock); }
static void bqs_unlock(void) { pthread_mutex_unlock(&g_slots_lock); }
#endif

static uint64_t bqs_slot_insert(BqsEngine *vm) {
    bqs_lock();
    size_t idx = SIZE_MAX;
    for (size_t i = 0; i < g_slots_cap; i++) {
        if (!g_slots[i].engine) {
            idx = i;
            break;
        }
    }
    if (idx == SIZE_MAX) {
        size_t new_cap = g_slots_cap ? g_slots_cap * 2 : 16;
        if (new_cap > 0xFFFFFFu) {
            bqs_unlock();
            return 0;
        }
        BqsSlot *ns = (BqsSlot *)realloc(g_slots, new_cap * sizeof(BqsSlot));
        if (!ns) {
            bqs_unlock();
            return 0;
        }
        for (size_t i = g_slots_cap; i < new_cap; i++) {
            ns[i].engine = NULL;
            ns[i].gen = 0;
        }
        idx = g_slots_cap;
        g_slots = ns;
        g_slots_cap = new_cap;
    }
    uint64_t gen = g_next_gen++;
    if (gen > 0xFFFFFFFFFFULL) {
        g_next_gen = 1;
        gen = g_next_gen++;
    }
    g_slots[idx].engine = vm;
    g_slots[idx].gen = gen;
    uint64_t handle = (gen << 24) | (uint64_t)(idx + 1);
    bqs_unlock();
    return handle;
}

static BqsEngine *bqs_slot_get(uint64_t handle) {
    if (handle == 0) {
        return NULL;
    }
    size_t slot_1 = (size_t)(handle & 0xFFFFFFULL);
    uint64_t gen = handle >> 24;
    if (slot_1 == 0) {
        return NULL;
    }
    size_t idx = slot_1 - 1;
    bqs_lock();
    BqsEngine *vm = NULL;
    if (idx < g_slots_cap && g_slots[idx].engine && g_slots[idx].gen == gen) {
        vm = g_slots[idx].engine;
    }
    bqs_unlock();
    return vm;
}

static BqsEngine *bqs_slot_remove(uint64_t handle) {
    if (handle == 0) {
        return NULL;
    }
    size_t slot_1 = (size_t)(handle & 0xFFFFFFULL);
    uint64_t gen = handle >> 24;
    if (slot_1 == 0) {
        return NULL;
    }
    size_t idx = slot_1 - 1;
    bqs_lock();
    BqsEngine *vm = NULL;
    if (idx < g_slots_cap && g_slots[idx].engine && g_slots[idx].gen == gen) {
        vm = g_slots[idx].engine;
        g_slots[idx].engine = NULL;
        g_slots[idx].gen = 0;
    }
    bqs_unlock();
    return vm;
}

/* ---------- Module Table ---------- */

static BqsModule *bqs_find_module(BqsEngine *vm, const char *spec) {
    for (size_t i = 0; i < vm->modules_len; i++) {
        if (strcmp(vm->modules[i].spec, spec) == 0) {
            return &vm->modules[i];
        }
    }
    return NULL;
}

static bool bqs_is_relative(const char *s) {
    return (s[0] == '.' && s[1] == '/') ||
           (s[0] == '.' && s[1] == '.' && s[2] == '/') ||
           (s[0] == '/');
}

static bool bqs_normalize_relative(const char *base, const char *rel, BqsBuf *out) {
    bqs_buf_clear(out);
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
    size_t seg_count = 0;
    size_t seg_cap = 0;
    char *p = combined;
    while (*p) {
        while (*p == '/') p++;
        if (!*p) break;
        char *start = p;
        while (*p && *p != '/') p++;
        size_t slen = (size_t)(p - start);
        if (*p == '/') *p++ = '\0';
        if (slen == 1 && start[0] == '.') {
            continue;
        }
        if (slen == 2 && start[0] == '.' && start[1] == '.') {
            if (seg_count == 0) {
                free(segs);
                free(combined);
                return false;
            }
            seg_count--;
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
        bqs_buf_append_bytes(out, "./", 2);
    }
    for (size_t i = 0; i < seg_count; i++) {
        if (i > 0) bqs_buf_append_bytes(out, "/", 1);
        bqs_buf_append_cstr(out, segs[i]);
    }
    free(segs);
    free(combined);
    return true;
}

static char *bqs_module_normalize(JSContext *ctx, const char *base_name, const char *name, void *opaque) {
    BqsEngine *vm = (BqsEngine *)opaque;
    if (strcmp(name, BQS_FREEZE_MODULE) == 0) {
        return js_strdup(ctx, name);
    }
    if (strcmp(name, BQS_NATIVE_BRIDGE) == 0) {
        BqsModule *base = base_name ? bqs_find_module(vm, base_name) : NULL;
        if (base && base->is_native) {
            return js_strdup(ctx, name);
        }
        JS_ThrowReferenceError(ctx, "unknown module `%s`", name);
        return NULL;
    }
    if (!bqs_is_relative(name)) {
        if (bqs_find_module(vm, name)) {
            return js_strdup(ctx, name);
        }
        JS_ThrowReferenceError(ctx, "unknown module `%s`", name);
        return NULL;
    }
    if (name[0] == '/') {
        if (bqs_find_module(vm, name)) {
            return js_strdup(ctx, name);
        }
        JS_ThrowReferenceError(ctx, "unknown module `%s`", name);
        return NULL;
    }
    BqsBuf norm = { 0 };
    if (base_name && bqs_normalize_relative(base_name, name, &norm)) {
        if (norm.len > 2 && norm.data[0] == '.' && norm.data[1] == '/') {
            if (bqs_find_module(vm, norm.data)) {
                char *res = js_strdup(ctx, norm.data);
                bqs_buf_free(&norm);
                return res;
            }
            if (bqs_find_module(vm, norm.data + 2)) {
                char *res = js_strdup(ctx, norm.data + 2);
                bqs_buf_free(&norm);
                return res;
            }
        } else {
            BqsBuf alt = { 0 };
            bqs_buf_append_bytes(&alt, "./", 2);
            bqs_buf_append_bytes(&alt, norm.data, norm.len);
            if (bqs_find_module(vm, alt.data)) {
                char *res = js_strdup(ctx, alt.data);
                bqs_buf_free(&alt);
                bqs_buf_free(&norm);
                return res;
            }
            bqs_buf_free(&alt);
            if (bqs_find_module(vm, norm.data)) {
                char *res = js_strdup(ctx, norm.data);
                bqs_buf_free(&norm);
                return res;
            }
        }
    }
    bqs_buf_free(&norm);
    JS_ThrowReferenceError(ctx, "unknown module `%s`", name);
    return NULL;
}

static JSModuleDef *bqs_module_loader(JSContext *ctx, const char *module_name, void *opaque) {
    BqsEngine *vm = (BqsEngine *)opaque;
    BqsModule *entry = bqs_find_module(vm, module_name);
    if (!entry) {
        JS_ThrowReferenceError(ctx, "unknown module `%s`", module_name);
        return NULL;
    }
    if (entry->mod_def) {
        return entry->mod_def;
    }
    JSValue val = JS_Eval(ctx, entry->code, entry->code_len, entry->spec,
                          JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(val)) {
        return NULL;
    }
    if (!JS_IsModule(val)) {
        JS_FreeValue(ctx, val);
        JS_ThrowInternalError(ctx, "expected module for `%s`", module_name);
        return NULL;
    }
    /* QuickJS owns JSModuleDef in ctx->loaded_modules; do NOT JS_FreeValue(JS_TAG_MODULE). */
    JSModuleDef *m = (JSModuleDef *)JS_VALUE_GET_PTR(val);
    entry->mod_def = m;
    entry->compiled = true;
    return m;
}

/* ---------- Diagnostic Extraction ---------- */

static void bqs_diag_clear(BqsEngine *vm) {
    vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    vm->diag_has_line = false;
    vm->diag_line = 0;
    vm->diag_has_col = false;
    vm->diag_col = 0;
    bqs_buf_clear(&vm->diag_message);
    bqs_buf_clear(&vm->diag_specifier);
    bqs_buf_clear(&vm->diag_stack);
}

static bool bqs_is_stack_overflow_value(BqsEngine *vm, JSContext *ctx, JSValueConst val) {
    if (vm->has_is_overflow) {
        JS_SetMaxStackSize(vm->rt, vm->guard.stack_limit + BQS_CHECK_STACK_ROOM);
        JSValue argv[1] = { (JSValue)val };
        JSValue r = JS_Call(ctx, vm->is_overflow_fn, JS_UNDEFINED, 1, argv);
        JS_SetMaxStackSize(vm->rt, vm->guard.stack_limit);
        if (!JS_IsException(r)) {
            int b = JS_ToBool(ctx, r);
            JS_FreeValue(ctx, r);
            if (b > 0) {
                return true;
            }
            if (b == 0) {
                return false;
            }
        } else {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
    }
    if (JS_IsObject(val)) {
        JSValue name_v = JS_GetPropertyStr(ctx, val, "name");
        if (JS_IsException(name_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            name_v = JS_UNDEFINED;
        }
        JSValue msg_v = JS_GetPropertyStr(ctx, val, "message");
        if (JS_IsException(msg_v)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
            msg_v = JS_UNDEFINED;
        }
        const char *name = JS_IsString(name_v) ? JS_ToCString(ctx, name_v) : NULL;
        const char *msg = JS_IsString(msg_v) ? JS_ToCString(ctx, msg_v) : NULL;
        bool match = false;
        if (name && msg) {
            if (strcmp(name, "RangeError") == 0 &&
                strcmp(msg, "Maximum call stack size exceeded") == 0) {
                match = true;
            } else if (strcmp(name, "SyntaxError") == 0 &&
                       strcmp(msg, "stack overflow") == 0) {
                match = true;
            }
        }
        if (name) JS_FreeCString(ctx, name);
        if (msg) JS_FreeCString(ctx, msg);
        JS_FreeValue(ctx, name_v);
        JS_FreeValue(ctx, msg_v);
        return match;
    }
    return false;
}

static void bqs_promise_rejection_tracker(
    JSContext *ctx,
    JSValueConst promise,
    JSValueConst reason,
    bool is_handled,
    void *opaque) {
    (void)promise;
    BqsEngine *vm = (BqsEngine *)opaque;
    if (!is_handled && bqs_is_stack_overflow_value(vm, ctx, reason)) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_STACK);
    }
}

static void bqs_parse_first_frame(BqsEngine *vm, const char *stack) {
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
            /* Strip optional "fn (" prefix and trailing ")" */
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
            /* Parse <spec>:<line>:<col> from the right. */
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
                        bqs_buf_set_bytes(&vm->diag_specifier, loc, (size_t)(prev_colon - loc));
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

static void bqs_set_trip_diag(BqsEngine *vm, int trip) {
    bqs_diag_clear(vm);
    if (trip == BQS_TRIP_MEMORY) {
        vm->diag_kind = BQS_DIAG_MEMORY_LIMIT;
        bqs_buf_set_cstr(&vm->diag_message, "memory limit exceeded");
    } else if (trip == BQS_TRIP_STACK) {
        vm->diag_kind = BQS_DIAG_STACK_OVERFLOW;
        bqs_buf_set_cstr(&vm->diag_message, "stack overflow");
    } else {
        vm->diag_kind = BQS_DIAG_FUEL_EXHAUSTED;
        bqs_buf_set_cstr(&vm->diag_message, "step budget exceeded");
    }
}

static void bqs_capture_exception(BqsEngine *vm, JSContext *ctx, JSValue exc) {
    bqs_diag_clear(vm);
    if (bqs_is_stack_overflow_value(vm, ctx, exc)) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_STACK);
    }
    if (vm->guard.tripped != BQS_TRIP_NONE || vm->guard.steps_tripped) {
        int trip = bqs_guard_end(vm);
        JS_FreeValue(ctx, exc);
        if (JS_HasException(ctx)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        }
        bqs_set_trip_diag(vm, trip);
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
        const char *name = JS_IsString(name_v) ? JS_ToCString(ctx, name_v) : NULL;
        const char *msg = JS_IsString(msg_v) ? JS_ToCString(ctx, msg_v) : NULL;
        const char *stack = JS_IsString(stack_v) ? JS_ToCString(ctx, stack_v) : NULL;
        const char *eff_name = name ? name : "Error";
        if (eff_name[0] != '\0' && msg && msg[0] != '\0') {
            bqs_buf_append_cstr(&vm->diag_message, eff_name);
            bqs_buf_append_cstr(&vm->diag_message, ": ");
            bqs_buf_append_cstr(&vm->diag_message, msg);
        } else if (msg && msg[0] != '\0') {
            bqs_buf_set_cstr(&vm->diag_message, msg);
        } else if (eff_name[0] != '\0') {
            bqs_buf_set_cstr(&vm->diag_message, eff_name);
        } else {
            bqs_buf_set_cstr(&vm->diag_message, "Error");
        }
        if (stack && stack[0] != '\0') {
            bqs_buf_set_cstr(&vm->diag_stack, stack);
            bqs_parse_first_frame(vm, stack);
        }
        if (!vm->diag_has_line) {
            JSValue ln_v = JS_GetPropertyStr(ctx, exc, "lineNumber");
            if (JS_IsException(ln_v)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                ln_v = JS_UNDEFINED;
            }
            JSValue col_v = JS_GetPropertyStr(ctx, exc, "columnNumber");
            if (JS_IsException(col_v)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                col_v = JS_UNDEFINED;
            }
            JSValue fn_v = JS_GetPropertyStr(ctx, exc, "fileName");
            if (JS_IsException(fn_v)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
                fn_v = JS_UNDEFINED;
            }
            int64_t ln = 0, cl = 0;
            if (JS_IsNumber(ln_v) && JS_ToInt64(ctx, &ln, ln_v) == 0 && ln > 0) {
                vm->diag_has_line = true;
                vm->diag_line = (uint32_t)ln;
            }
            if (JS_IsNumber(col_v) && JS_ToInt64(ctx, &cl, col_v) == 0 && cl > 0) {
                vm->diag_has_col = true;
                vm->diag_col = (uint32_t)cl;
            }
            if (JS_IsString(fn_v)) {
                const char *fn = JS_ToCString(ctx, fn_v);
                if (fn && fn[0] != '\0') {
                    bqs_buf_set_cstr(&vm->diag_specifier, fn);
                }
                if (fn) JS_FreeCString(ctx, fn);
            }
            JS_FreeValue(ctx, ln_v);
            JS_FreeValue(ctx, col_v);
            JS_FreeValue(ctx, fn_v);
        }
        const char *full = vm->diag_message.data ? vm->diag_message.data : "";
        if (strstr(full, "is not available in expressions") != NULL) {
            vm->diag_kind = BQS_DIAG_CAP_DENIED;
        } else if (strstr(full, "unknown module `") != NULL ||
                   strstr(full, "could not load module") != NULL) {
            vm->diag_kind = BQS_DIAG_MISSING_MODULE;
        } else if (name && strcmp(name, "SyntaxError") == 0) {
            vm->diag_kind = BQS_DIAG_SYNTAX;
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
        bqs_buf_set_cstr(&vm->diag_message, "uncaught exception: Symbol");
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    } else if (JS_IsString(exc)) {
        const char *s = JS_ToCString(ctx, exc);
        bqs_buf_append_cstr(&vm->diag_message, "uncaught exception: ");
        if (s) {
            bqs_buf_append_cstr(&vm->diag_message, s);
            JS_FreeCString(ctx, s);
        } else {
            if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            bqs_buf_append_cstr(&vm->diag_message, "String");
        }
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    } else {
        bqs_buf_append_cstr(&vm->diag_message, "uncaught exception: ");
        bool formatted = false;
        JSValue json = JS_JSONStringify(ctx, exc, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(json)) {
            JS_FreeValue(ctx, JS_GetException(ctx));
        } else if (JS_IsString(json)) {
            const char *js = JS_ToCString(ctx, json);
            if (js) {
                bqs_buf_append_cstr(&vm->diag_message, js);
                JS_FreeCString(ctx, js);
                formatted = true;
            } else if (JS_HasException(ctx)) {
                JS_FreeValue(ctx, JS_GetException(ctx));
            }
            JS_FreeValue(ctx, json);
        } else {
            JS_FreeValue(ctx, json);
        }
        if (!formatted) {
            const char *s = JS_ToCString(ctx, exc);
            if (s) {
                bqs_buf_append_cstr(&vm->diag_message, s);
                JS_FreeCString(ctx, s);
            } else {
                if (JS_HasException(ctx)) {
                    JS_FreeValue(ctx, JS_GetException(ctx));
                }
                bqs_buf_append_cstr(&vm->diag_message, JS_IsObject(exc) ? "Object" : "unknown");
            }
        }
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    }
    JS_FreeValue(ctx, exc);
    if (JS_HasException(ctx)) {
        JS_FreeValue(ctx, JS_GetException(ctx));
    }
    int trip = bqs_guard_end(vm);
    if (trip != BQS_TRIP_NONE) {
        bqs_set_trip_diag(vm, trip);
    }
}

/* ---------- Coroutine Ping-Pong ---------- */

#ifdef _WIN32

static void bqs_yield_to_caller(BqsEngine *vm) {
    SwitchToFiber(vm->caller_fiber);
}

static void bqs_switch_to_worker(BqsEngine *vm) {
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
    if (vm->state == BQS_STATE_IDLE) {
        bool conv = vm->caller_converted;
        vm->caller_fiber = NULL;
        vm->caller_converted = false;
        if (conv) {
            ConvertFiberToThread();
        }
    }
}

#else

static void bqs_yield_to_caller(BqsEngine *vm) {
    pthread_mutex_lock(&vm->mu);
    vm->turn = 0;
    pthread_cond_signal(&vm->cv_caller);
    while (vm->turn != 1) {
        pthread_cond_wait(&vm->cv_worker, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
}

static void bqs_switch_to_worker(BqsEngine *vm) {
    pthread_mutex_lock(&vm->mu);
    vm->turn = 1;
    pthread_cond_signal(&vm->cv_worker);
    while (vm->turn != 0) {
        pthread_cond_wait(&vm->cv_caller, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
}

#endif

/* ---------- Native Bridge Trampoline ---------- */

static JSValue bqs_trip_stack_fn(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    (void)argc;
    (void)argv;
    BqsEngine *vm = (BqsEngine *)JS_GetContextOpaque(ctx);
    bqs_guard_trip(&vm->guard, BQS_TRIP_STACK);
    return JS_UNDEFINED;
}

static JSValue bqs_native_call_trampoline(JSContext *ctx, JSValueConst this_val, int argc, JSValueConst *argv) {
    (void)this_val;
    BqsEngine *vm = (BqsEngine *)JS_GetContextOpaque(ctx);
    if (argc < 3) {
        return JS_ThrowTypeError(ctx, "native bridge expects (specifier, name, args_json)");
    }
    size_t slen = 0, nlen = 0, alen = 0;
    const char *spec = JS_ToCStringLen(ctx, &slen, argv[0]);
    const char *name = JS_ToCStringLen(ctx, &nlen, argv[1]);
    const char *args = JS_ToCStringLen(ctx, &alen, argv[2]);
    if (!spec || !name || !args) {
        if (spec) JS_FreeCString(ctx, spec);
        if (name) JS_FreeCString(ctx, name);
        if (args) JS_FreeCString(ctx, args);
        return JS_EXCEPTION;
    }
    bqs_buf_set_bytes(&vm->req_module, spec, slen);
    bqs_buf_set_bytes(&vm->req_export, name, nlen);
    bqs_buf_set_bytes(&vm->req_args, args, alen);
    JS_FreeCString(ctx, spec);
    JS_FreeCString(ctx, name);
    JS_FreeCString(ctx, args);

    vm->state = BQS_STATE_DISPATCH;
    vm->status = BQS_STATUS_NEED_DISPATCH;
    bqs_yield_to_caller(vm);
    vm->state = BQS_STATE_RUNNING;

    if (vm->abort_flag) {
        vm->guard.abort_flag = true;
        return JS_ThrowInternalError(ctx, "engine destroyed");
    }
    if (vm->reply_ok) {
        return JS_NewStringLen(ctx, vm->reply_buf.data ? vm->reply_buf.data : "", vm->reply_buf.len);
    }
    const char *msg = vm->reply_buf.data ? vm->reply_buf.data : "host error";
    const char *mod_s = vm->req_module.data ? vm->req_module.data : "";
    const char *exp_s = vm->req_export.data ? vm->req_export.data : "";
    if (strncmp(msg, "TypeError: ", 11) == 0) {
        return JS_ThrowTypeError(ctx, "%s.%s: %s", mod_s, exp_s, msg + 11);
    }
    BqsBuf full = { 0 };
    bqs_buf_append_cstr(&full, mod_s);
    bqs_buf_append_cstr(&full, ".");
    bqs_buf_append_cstr(&full, exp_s);
    bqs_buf_append_cstr(&full, ": ");
    bqs_buf_append_cstr(&full, msg);
    JSValue err = JS_NewError(ctx);
    JSValue jmsg = JS_NewStringLen(ctx, full.data ? full.data : "", full.len);
    bqs_buf_free(&full);
    JS_SetPropertyStr(ctx, err, "message", jmsg);
    return JS_Throw(ctx, err);
}

/* ---------- Value -> JSON Converter (exact dXn.Dtcg parity) ---------- */

static bool bqs_convert_invalid(BqsEngine *vm, const char *what, const BqsBuf *loc) {
    bqs_diag_clear(vm);
    vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
    if (loc->len == 0) {
        bqs_buf_append_cstr(&vm->diag_message, "the result is ");
    } else {
        bqs_buf_append_cstr(&vm->diag_message, "the result at `");
        bqs_buf_append_bytes(&vm->diag_message, loc->data, loc->len);
        bqs_buf_append_cstr(&vm->diag_message, "` is ");
    }
    bqs_buf_append_cstr(&vm->diag_message, what);
    bqs_buf_append_cstr(&vm->diag_message, ", not a JSON value");
    return false;
}

static bool bqs_convert_append(BqsEngine *vm, BqsBuf *out, const char *src, size_t len) {
    if (vm->guard.enforcing) {
        if (len > vm->guard.memory_limit || out->len > vm->guard.memory_limit - len) {
            bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
            bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
            return false;
        }
    }
    if (!bqs_buf_append_bytes(out, src, len)) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        return false;
    }
    return true;
}

static bool bqs_convert_append_json_str(BqsEngine *vm, BqsBuf *out, const char *s, size_t len) {
    if (!bqs_buf_append_json_str(out, s, len)) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        return false;
    }
    if (vm->guard.enforcing && out->len > vm->guard.memory_limit) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        return false;
    }
    return true;
}

static bool bqs_convert_value(
    BqsEngine *vm,
    JSContext *ctx,
    JSValueConst val,
    int depth,
    size_t *nodes,
    BqsBuf *loc,
    BqsBuf *out) {
    if (depth > BQS_MAX_VALUE_DEPTH) {
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
        bqs_buf_set_cstr(&vm->diag_message, "result exceeds maximum value depth");
        return false;
    }
    (*nodes)++;
    if (*nodes > vm->max_result_nodes) {
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
        bqs_buf_set_cstr(&vm->diag_message, "result exceeds maximum value nodes");
        return false;
    }
    if (vm->guard.enforcing && out->len > vm->guard.memory_limit) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        return false;
    }
    if (JS_IsNull(val)) {
        return bqs_convert_append(vm, out, "null", 4);
    }
    if (JS_IsUndefined(val)) {
        return bqs_convert_invalid(vm, "undefined", loc);
    }
    if (JS_IsBool(val)) {
        int b = JS_ToBool(ctx, val);
        return b ? bqs_convert_append(vm, out, "true", 4) : bqs_convert_append(vm, out, "false", 5);
    }
    int tag = JS_VALUE_GET_TAG(val);
    if (tag == JS_TAG_INT) {
        char num[32];
        int n = snprintf(num, sizeof(num), "%d", JS_VALUE_GET_INT(val));
        return bqs_convert_append(vm, out, num, (size_t)n);
    }
    if (JS_TAG_IS_FLOAT64(tag)) {
        double d = JS_VALUE_GET_FLOAT64(val);
        if (isnan(d)) {
            return bqs_convert_invalid(vm, "NaN", loc);
        }
        if (isinf(d)) {
            return bqs_convert_invalid(vm, "an infinity", loc);
        }
        if (trunc(d) == d && fabs(d) <= 9007199254740992.0) {
            int64_t iv = (int64_t)d;
            char num[32];
            int n = snprintf(num, sizeof(num), "%lld", (long long)iv);
            return bqs_convert_append(vm, out, num, (size_t)n);
        }
        JSValue s = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(s)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        size_t slen = 0;
        const char *cs = JS_ToCStringLen(ctx, &slen, s);
        if (!cs) {
            JS_FreeValue(ctx, s);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        bool ok = bqs_convert_append(vm, out, cs, slen);
        JS_FreeCString(ctx, cs);
        JS_FreeValue(ctx, s);
        return ok;
    }
    if (JS_IsString(val)) {
        JSValue s = JS_JSONStringify(ctx, val, JS_UNDEFINED, JS_UNDEFINED);
        if (JS_IsException(s)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        size_t slen = 0;
        const char *cs = JS_ToCStringLen(ctx, &slen, s);
        if (!cs) {
            JS_FreeValue(ctx, s);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        bool ok = bqs_convert_append(vm, out, cs, slen);
        JS_FreeCString(ctx, cs);
        JS_FreeValue(ctx, s);
        return ok;
    }
    if (JS_IsSymbol(val)) {
        return bqs_convert_invalid(vm, "a symbol", loc);
    }
    if (JS_IsBigInt(val)) {
        return bqs_convert_invalid(vm, "a bigint", loc);
    }
    if (JS_IsFunction(ctx, val)) {
        return bqs_convert_invalid(vm, "a function", loc);
    }
    size_t saved_loc = loc->len;
    if (JS_IsArray(val)) {
        JSValue len_v = JS_GetPropertyStr(ctx, val, "length");
        int64_t len = 0;
        if (JS_IsException(len_v) || JS_ToInt64(ctx, &len, len_v) != 0) {
            JS_FreeValue(ctx, len_v);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        JS_FreeValue(ctx, len_v);
        if (!bqs_convert_append(vm, out, "[", 1)) return false;
        for (int64_t i = 0; i < len; i++) {
            if (i > 0 && !bqs_convert_append(vm, out, ",", 1)) return false;
            JSValue item = JS_GetPropertyUint32(ctx, val, (uint32_t)i);
            if (JS_IsException(item)) {
                bqs_capture_exception(vm, ctx, JS_GetException(ctx));
                return false;
            }
            char idxbuf[32];
            int n = snprintf(idxbuf, sizeof(idxbuf), "[%lld]", (long long)i);
            bqs_buf_append_bytes(loc, idxbuf, (size_t)n);
            bool ok = bqs_convert_value(vm, ctx, item, depth + 1, nodes, loc, out);
            loc->len = saved_loc;
            if (loc->data) loc->data[saved_loc] = '\0';
            JS_FreeValue(ctx, item);
            if (!ok) return false;
        }
        return bqs_convert_append(vm, out, "]", 1);
    }
    if (!JS_IsObject(val)) {
        return bqs_convert_invalid(vm, "a non-JSON value", loc);
    }
    JSValue proto = JS_GetPrototype(ctx, val);
    if (JS_IsException(proto)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        return false;
    }
    bool plain = JS_IsNull(proto) || JS_IsStrictEqual(ctx, proto, vm->object_prototype);
    JS_FreeValue(ctx, proto);
    if (!plain) {
        return bqs_convert_invalid(vm, "an object with a prototype", loc);
    }
    JSPropertyEnum *tab = NULL;
    uint32_t count = 0;
    if (JS_GetOwnPropertyNames(ctx, &tab, &count, val, JS_GPN_STRING_MASK | JS_GPN_ENUM_ONLY) != 0) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        return false;
    }
    if (!bqs_convert_append(vm, out, "{", 1)) {
        JS_FreePropertyEnum(ctx, tab, count);
        return false;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (i > 0 && !bqs_convert_append(vm, out, ",", 1)) {
            JS_FreePropertyEnum(ctx, tab, count);
            return false;
        }
        size_t klen = 0;
        const char *key = JS_AtomToCStringLen(ctx, &klen, tab[i].atom);
        if (!key) {
            JS_FreePropertyEnum(ctx, tab, count);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        if (!bqs_convert_append_json_str(vm, out, key, klen) ||
            !bqs_convert_append(vm, out, ":", 1)) {
            JS_FreeCString(ctx, key);
            JS_FreePropertyEnum(ctx, tab, count);
            return false;
        }
        if (loc->len > 0) bqs_buf_append_bytes(loc, ".", 1);
        bqs_buf_append_bytes(loc, key, klen);
        JS_FreeCString(ctx, key);
        JSValue item = JS_GetProperty(ctx, val, tab[i].atom);
        if (JS_IsException(item)) {
            JS_FreePropertyEnum(ctx, tab, count);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            return false;
        }
        bool ok = bqs_convert_value(vm, ctx, item, depth + 1, nodes, loc, out);
        loc->len = saved_loc;
        if (loc->data) loc->data[saved_loc] = '\0';
        JS_FreeValue(ctx, item);
        if (!ok) {
            JS_FreePropertyEnum(ctx, tab, count);
            return false;
        }
    }
    JS_FreePropertyEnum(ctx, tab, count);
    return bqs_convert_append(vm, out, "}", 1);
}

/* ---------- Worker Operations (always run on JS fiber/thread) ---------- */

static void bqs_do_setup(BqsEngine *vm) {
    JSRuntime *rt = JS_NewRuntime2(&BQS_MALLOC_FUNCS, &vm->guard);
    if (!rt) {
        vm->diag_kind = BQS_DIAG_MEMORY_LIMIT;
        bqs_buf_set_cstr(&vm->diag_message, "failed to create QuickJS runtime");
        vm->status = BQS_STATUS_ERR;
        return;
    }
    vm->rt = rt;
    size_t setup_stack = vm->guard.stack_limit > BQS_SETUP_STACK_LIMIT
        ? vm->guard.stack_limit
        : BQS_SETUP_STACK_LIMIT;
    JS_SetMaxStackSize(rt, setup_stack);
    JS_UpdateStackTop(rt);
    JS_SetInterruptHandler(rt, bqs_interrupt_handler, &vm->guard);
    JS_SetHostPromiseRejectionTracker(rt, bqs_promise_rejection_tracker, vm);
    JS_SetModuleLoaderFunc(rt, bqs_module_normalize, bqs_module_loader, vm);

    JSContext *ctx = JS_NewContextRaw(rt);
    if (!ctx) {
        vm->diag_kind = BQS_DIAG_MEMORY_LIMIT;
        bqs_buf_set_cstr(&vm->diag_message, "failed to create QuickJS context");
        vm->status = BQS_STATUS_ERR;
        return;
    }
    vm->ctx = ctx;
    JS_SetContextOpaque(ctx, vm);
    if (JS_AddIntrinsicBaseObjects(ctx) != 0 ||
        JS_AddIntrinsicEval(ctx) != 0 ||
        JS_AddIntrinsicJSON(ctx) != 0 ||
        JS_AddIntrinsicRegExp(ctx) != 0 ||
        JS_AddIntrinsicMapSet(ctx) != 0 ||
        JS_AddIntrinsicTypedArrays(ctx) != 0 ||
        JS_AddIntrinsicPromise(ctx) != 0) {
        vm->diag_kind = BQS_DIAG_MEMORY_LIMIT;
        bqs_buf_set_cstr(&vm->diag_message, "failed to initialize QuickJS intrinsics");
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JS_AddIntrinsicRegExpCompiler(ctx);

    JSValue global = JS_GetGlobalObject(ctx);
    JSValue obj_ctor = JS_GetPropertyStr(ctx, global, "Object");
    vm->object_prototype = JS_GetPropertyStr(ctx, obj_ctor, "prototype");
    vm->has_object_prototype = true;
    JS_FreeValue(ctx, obj_ctor);

    /* Remove Promise from globalThis (kept only internally for ES module evaluation). */
    JSAtom promise_atom = JS_NewAtom(ctx, "Promise");
    JS_DeleteProperty(ctx, global, promise_atom, 0);
    JS_FreeAtom(ctx, promise_atom);

    /* Install internal bridge module (dxn.dtcg/native). */
    JSValue native_fn = JS_NewCFunction(ctx, bqs_native_call_trampoline, BQS_BRIDGE_GLOBAL, 3);
    JS_SetPropertyStr(ctx, global, BQS_BRIDGE_GLOBAL, native_fn);
    JSValue bridge_val = JS_Eval(ctx, BQS_BRIDGE_SOURCE, strlen(BQS_BRIDGE_SOURCE),
                                 BQS_NATIVE_BRIDGE, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(bridge_val)) {
        JS_FreeValue(ctx, global);
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSValue bridge_res = JS_EvalFunction(ctx, bridge_val);
    if (JS_IsException(bridge_res)) {
        JS_FreeValue(ctx, global);
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JS_FreeValue(ctx, bridge_res);
    JSAtom bridge_atom = JS_NewAtom(ctx, BQS_BRIDGE_GLOBAL);
    JS_DeleteProperty(ctx, global, bridge_atom, 0);
    JS_FreeAtom(ctx, bridge_atom);

    /* Install internal freeze/overflow module (dxn.dtcg/freeze). */
    JSValue trip_fn = JS_NewCFunction(ctx, bqs_trip_stack_fn, BQS_TRIP_GLOBAL, 0);
    JS_SetPropertyStr(ctx, global, BQS_TRIP_GLOBAL, trip_fn);
    JSValue freeze_val = JS_Eval(ctx, BQS_FREEZE_SOURCE, strlen(BQS_FREEZE_SOURCE),
                                 BQS_FREEZE_MODULE, JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
    if (JS_IsException(freeze_val)) {
        JS_FreeValue(ctx, global);
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSModuleDef *freeze_mod = (JSModuleDef *)JS_VALUE_GET_PTR(freeze_val);
    JSValue freeze_res = JS_EvalFunction(ctx, freeze_val);
    if (JS_IsException(freeze_res)) {
        JS_FreeValue(ctx, global);
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JS_FreeValue(ctx, freeze_res);
    JSValue freeze_ns = JS_GetModuleNamespace(ctx, freeze_mod);
    if (!JS_IsException(freeze_ns)) {
        vm->is_overflow_fn = JS_GetPropertyStr(ctx, freeze_ns, "isOverflow");
        vm->has_is_overflow = JS_IsFunction(ctx, vm->is_overflow_fn);
        JS_FreeValue(ctx, freeze_ns);
    }
    JSAtom trip_atom = JS_NewAtom(ctx, BQS_TRIP_GLOBAL);
    JS_DeleteProperty(ctx, global, trip_atom, 0);
    JS_FreeAtom(ctx, trip_atom);
    JS_FreeValue(ctx, global);

    /* Run HARDEN bootstrap (or lightweight helpers if harden=false). */
    const char *boot = vm->harden ? BQS_HARDEN_SOURCE : BQS_UNHARDENED_HELPERS;
    JSValue helpers = JS_Eval(ctx, boot, strlen(boot), "<bquickjs-bootstrap>", JS_EVAL_TYPE_GLOBAL);
    if (JS_IsException(helpers)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    vm->deep_freeze_fn = JS_GetPropertyUint32(ctx, helpers, 0);
    vm->drain_fn = JS_GetPropertyUint32(ctx, helpers, 1);
    vm->has_deep_freeze = JS_IsFunction(ctx, vm->deep_freeze_fn);
    vm->has_drain = JS_IsFunction(ctx, vm->drain_fn);
    JS_FreeValue(ctx, helpers);

    JS_SetMaxStackSize(rt, vm->guard.stack_limit);
    vm->guard.enforcing = true;
    if (vm->guard.used > vm->guard.memory_limit) {
        bqs_guard_trip(&vm->guard, BQS_TRIP_MEMORY);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    vm->status = BQS_STATUS_OK;
}

static bool bqs_eval_module_promise(BqsEngine *vm, JSContext *ctx, JSValue mod_val) {
    JSValue promise = JS_EvalFunction(ctx, mod_val);
    if (JS_IsException(promise)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        return false;
    }
    if (JS_IsPromise(promise)) {
        JSPromiseStateEnum st = JS_PromiseState(ctx, promise);
        if (st == JS_PROMISE_REJECTED) {
            JSValue reason = JS_PromiseResult(ctx, promise);
            JS_FreeValue(ctx, promise);
            bqs_capture_exception(vm, ctx, reason);
            return false;
        }
        if (st == JS_PROMISE_PENDING) {
            JS_FreeValue(ctx, promise);
            int trip = bqs_guard_end(vm);
            if (trip != BQS_TRIP_NONE) {
                bqs_set_trip_diag(vm, trip);
            } else {
                bqs_diag_clear(vm);
                vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
                bqs_buf_set_cstr(&vm->diag_message,
                                 "top-level `await` is not available in expression modules");
            }
            return false;
        }
    }
    JS_FreeValue(ctx, promise);
    return true;
}

static void bqs_do_eval_module(BqsEngine *vm) {
    if (vm->guard.tripped != BQS_TRIP_NONE) {
        bqs_set_trip_diag(vm, vm->guard.tripped);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    BqsModule *entry = bqs_find_module(vm, vm->op_spec.data ? vm->op_spec.data : "");
    if (!entry) {
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_MISSING_MODULE;
        bqs_buf_append_cstr(&vm->diag_message, "unknown module `");
        bqs_buf_append_bytes(&vm->diag_message, vm->op_spec.data ? vm->op_spec.data : "", vm->op_spec.len);
        bqs_buf_append_cstr(&vm->diag_message, "`");
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSContext *ctx = vm->ctx;
    bqs_drain_counter(vm);
    bqs_guard_begin(vm);
    bqs_buf_clear(&vm->out_buf);

    JSModuleDef *mod_def = entry->mod_def;
    if (!entry->evaluated) {
        if (!mod_def) {
            JSValue mod_val = JS_Eval(ctx, entry->code, entry->code_len, entry->spec,
                                      JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
            if (JS_IsException(mod_val)) {
                bqs_capture_exception(vm, ctx, JS_GetException(ctx));
                vm->status = BQS_STATUS_ERR;
                return;
            }
            mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(mod_val);
            entry->mod_def = mod_def;
            entry->compiled = true;
            if (!bqs_eval_module_promise(vm, ctx, mod_val)) {
                for (size_t i = 0; i < vm->modules_len; i++) {
                    if (vm->modules[i].compiled) {
                        vm->modules[i].evaluated = true;
                    }
                }
                vm->status = BQS_STATUS_ERR;
                return;
            }
            for (size_t i = 0; i < vm->modules_len; i++) {
                if (vm->modules[i].compiled) {
                    vm->modules[i].evaluated = true;
                }
            }
        } else {
            /* Module was pre-compiled by another module's import graph; already evaluated by QuickJS. */
            entry->evaluated = true;
        }
    }

    if (vm->guard.tripped != BQS_TRIP_NONE || vm->guard.steps_tripped) {
        int trip = bqs_guard_end(vm);
        bqs_set_trip_diag(vm, trip);
        vm->status = BQS_STATUS_ERR;
        return;
    }

    JSValue ns = JS_GetModuleNamespace(ctx, mod_def);
    if (JS_IsException(ns)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSAtom def_atom = JS_NewAtom(ctx, "default");
    int has_def = JS_HasProperty(ctx, ns, def_atom);
    if (has_def < 0) {
        JS_FreeAtom(ctx, def_atom);
        JS_FreeValue(ctx, ns);
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    if (has_def > 0) {
        JSValue def_val = JS_GetProperty(ctx, ns, def_atom);
        JS_FreeAtom(ctx, def_atom);
        JS_FreeValue(ctx, ns);
        if (JS_IsException(def_val)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_STATUS_ERR;
            return;
        }
        if (JS_IsUndefined(def_val)) {
            JS_FreeValue(ctx, def_val);
            int trip = bqs_guard_end(vm);
            if (trip != BQS_TRIP_NONE) {
                bqs_set_trip_diag(vm, trip);
                vm->status = BQS_STATUS_ERR;
                return;
            }
            bqs_buf_set_cstr(&vm->out_buf, "null");
            vm->status = BQS_STATUS_OK;
            return;
        }
        BqsBuf loc = { 0 };
        size_t nodes = 0;
        bool ok = bqs_convert_value(vm, ctx, def_val, 1, &nodes, &loc, &vm->out_buf);
        bqs_buf_free(&loc);
        JS_FreeValue(ctx, def_val);
        int trip = bqs_guard_end(vm);
        if (trip != BQS_TRIP_NONE) {
            bqs_buf_clear(&vm->out_buf);
            bqs_set_trip_diag(vm, trip);
            vm->status = BQS_STATUS_ERR;
            return;
        }
        if (!ok) {
            bqs_buf_clear(&vm->out_buf);
            vm->status = BQS_STATUS_ERR;
            return;
        }
        vm->status = BQS_STATUS_OK;
        return;
    }
    JS_FreeAtom(ctx, def_atom);
    JS_FreeValue(ctx, ns);
    int trip = bqs_guard_end(vm);
    if (trip != BQS_TRIP_NONE) {
        bqs_set_trip_diag(vm, trip);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    bqs_buf_set_cstr(&vm->out_buf, "null");
    vm->status = BQS_STATUS_OK;
}

static BqsExprEntry *bqs_find_expr(BqsEngine *vm, const char *spec) {
    for (size_t i = 0; i < vm->exprs_len; i++) {
        if (strcmp(vm->exprs[i].spec, spec) == 0) {
            return &vm->exprs[i];
        }
    }
    return NULL;
}

static void bqs_do_eval_expr(BqsEngine *vm) {
    if (vm->guard.tripped != BQS_TRIP_NONE) {
        bqs_set_trip_diag(vm, vm->guard.tripped);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSContext *ctx = vm->ctx;
    bqs_buf_clear(&vm->out_buf);
    const char *spec = vm->op_spec.data ? vm->op_spec.data : "<expr>";
    const char *src = vm->op_src.data ? vm->op_src.data : "";

    BqsExprEntry *cached = bqs_find_expr(vm, spec);
    if (cached) {
        if (cached->src_len != vm->op_src.len || memcmp(cached->src, src, vm->op_src.len) != 0) {
            bqs_diag_clear(vm);
            vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
            bqs_buf_set_cstr(&vm->diag_message, "expression wrapper specifier reused with different source");
            vm->status = BQS_STATUS_ERR;
            return;
        }
    } else {
        bqs_drain_counter(vm);
        bqs_guard_begin(vm);
        JSValue mod_val = JS_Eval(ctx, src, vm->op_src.len, spec,
                                  JS_EVAL_TYPE_MODULE | JS_EVAL_FLAG_COMPILE_ONLY);
        if (JS_IsException(mod_val)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_STATUS_ERR;
            return;
        }
        JSModuleDef *mod_def = (JSModuleDef *)JS_VALUE_GET_PTR(mod_val);
        if (!bqs_eval_module_promise(vm, ctx, mod_val)) {
            vm->status = BQS_STATUS_ERR;
            return;
        }
        JSValue ns = JS_GetModuleNamespace(ctx, mod_def);
        if (JS_IsException(ns)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_STATUS_ERR;
            return;
        }
        JSValue fn = JS_GetPropertyStr(ctx, ns, "default");
        JS_FreeValue(ctx, ns);
        if (JS_IsException(fn)) {
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_STATUS_ERR;
            return;
        }
        int trip = bqs_guard_end(vm);
        if (trip != BQS_TRIP_NONE) {
            JS_FreeValue(ctx, fn);
            bqs_set_trip_diag(vm, trip);
            vm->status = BQS_STATUS_ERR;
            return;
        }
        if (!JS_IsFunction(ctx, fn)) {
            JS_FreeValue(ctx, fn);
            bqs_diag_clear(vm);
            vm->diag_kind = BQS_DIAG_RUNTIME_THROW;
            bqs_buf_set_cstr(&vm->diag_message, "expression wrapper module must have a default function export");
            vm->status = BQS_STATUS_ERR;
            return;
        }
        if (vm->exprs_len == vm->exprs_cap) {
            size_t nc = vm->exprs_cap ? vm->exprs_cap * 2 : 16;
            BqsExprEntry *ne = (BqsExprEntry *)realloc(vm->exprs, nc * sizeof(BqsExprEntry));
            if (!ne) {
                JS_FreeValue(ctx, fn);
                bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
                vm->status = BQS_STATUS_ERR;
                return;
            }
            vm->exprs = ne;
            vm->exprs_cap = nc;
        }
        cached = &vm->exprs[vm->exprs_len++];
        cached->spec = (char *)malloc(vm->op_spec.len + 1);
        cached->src = (char *)malloc(vm->op_src.len + 1);
        if (!cached->spec || !cached->src) {
            free(cached->spec);
            free(cached->src);
            vm->exprs_len--;
            JS_FreeValue(ctx, fn);
            bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
            vm->status = BQS_STATUS_ERR;
            return;
        }
        memcpy(cached->spec, spec, vm->op_spec.len + 1);
        memcpy(cached->src, src, vm->op_src.len + 1);
        cached->src_len = vm->op_src.len;
        cached->fn = fn;
    }

    bqs_drain_counter(vm);
    bqs_guard_begin(vm);

    const char *args_txt = (vm->op_args.len > 0 && vm->op_args.data) ? vm->op_args.data : "[]";
    size_t args_txt_len = (vm->op_args.len > 0 && vm->op_args.data) ? vm->op_args.len : 2;
    JSValue args_arr = JS_ParseJSON(ctx, args_txt, args_txt_len, "<args>");
    if (JS_IsException(args_arr)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    if (!JS_IsArray(args_arr)) {
        JS_FreeValue(ctx, args_arr);
        bqs_guard_end(vm);
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_SYNTAX;
        bqs_buf_set_cstr(&vm->diag_message, "args_json must be a JSON array");
        vm->status = BQS_STATUS_ERR;
        return;
    }
    JSValue len_v = JS_GetPropertyStr(ctx, args_arr, "length");
    int64_t argc64 = 0;
    JS_ToInt64(ctx, &argc64, len_v);
    JS_FreeValue(ctx, len_v);
    int argc = (argc64 > 0 && argc64 <= INT_MAX) ? (int)argc64 : 0;
    JSValue *argv = argc > 0 ? (JSValue *)calloc((size_t)argc, sizeof(JSValue)) : NULL;
    if (argc > 0 && !argv) {
        JS_FreeValue(ctx, args_arr);
        bqs_guard_end(vm);
        bqs_set_trip_diag(vm, BQS_TRIP_MEMORY);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    for (int i = 0; i < argc; i++) {
        JSValue item = JS_GetPropertyUint32(ctx, args_arr, (uint32_t)i);
        if (JS_IsException(item)) {
            for (int j = 0; j < i; j++) JS_FreeValue(ctx, argv[j]);
            free(argv);
            JS_FreeValue(ctx, args_arr);
            bqs_capture_exception(vm, ctx, JS_GetException(ctx));
            vm->status = BQS_STATUS_ERR;
            return;
        }
        if (vm->has_deep_freeze) {
            JSValue fargs[1] = { item };
            JSValue frozen = JS_Call(ctx, vm->deep_freeze_fn, JS_UNDEFINED, 1, fargs);
            JS_FreeValue(ctx, item);
            if (JS_IsException(frozen)) {
                for (int j = 0; j < i; j++) JS_FreeValue(ctx, argv[j]);
                free(argv);
                JS_FreeValue(ctx, args_arr);
                bqs_capture_exception(vm, ctx, JS_GetException(ctx));
                vm->status = BQS_STATUS_ERR;
                return;
            }
            argv[i] = frozen;
        } else {
            argv[i] = item;
        }
    }
    JS_FreeValue(ctx, args_arr);

    JSValue ret = JS_Call(ctx, cached->fn, JS_UNDEFINED, argc, argv);
    for (int i = 0; i < argc; i++) {
        JS_FreeValue(ctx, argv[i]);
    }
    free(argv);

    if (JS_IsException(ret)) {
        bqs_capture_exception(vm, ctx, JS_GetException(ctx));
        vm->status = BQS_STATUS_ERR;
        return;
    }
    if (vm->guard.tripped != BQS_TRIP_NONE || vm->guard.steps_tripped) {
        JS_FreeValue(ctx, ret);
        int trip = bqs_guard_end(vm);
        bqs_set_trip_diag(vm, trip);
        vm->status = BQS_STATUS_ERR;
        return;
    }

    BqsBuf loc = { 0 };
    size_t nodes = 0;
    bool ok = bqs_convert_value(vm, ctx, ret, 1, &nodes, &loc, &vm->out_buf);
    bqs_buf_free(&loc);
    JS_FreeValue(ctx, ret);
    int trip = bqs_guard_end(vm);
    if (trip != BQS_TRIP_NONE) {
        bqs_buf_clear(&vm->out_buf);
        bqs_set_trip_diag(vm, trip);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    if (!ok) {
        bqs_buf_clear(&vm->out_buf);
        vm->status = BQS_STATUS_ERR;
        return;
    }
    vm->status = BQS_STATUS_OK;
}

static void bqs_worker_loop(BqsEngine *vm) {
    for (;;) {
        int op = vm->op;
        vm->op = BQS_OP_NONE;
        if (op == BQS_OP_EXIT) {
            vm->state = BQS_STATE_IDLE;
#ifdef _WIN32
            bqs_yield_to_caller(vm);
#else
            pthread_mutex_lock(&vm->mu);
            vm->turn = 0;
            pthread_cond_signal(&vm->cv_caller);
            pthread_mutex_unlock(&vm->mu);
#endif
            return;
        }
        vm->state = BQS_STATE_RUNNING;
        if (op == BQS_OP_SETUP) {
            bqs_do_setup(vm);
        } else if (op == BQS_OP_EVAL_MODULE) {
            bqs_do_eval_module(vm);
        } else if (op == BQS_OP_EVAL_EXPR) {
            bqs_do_eval_expr(vm);
        }
        vm->state = BQS_STATE_IDLE;
        bqs_yield_to_caller(vm);
    }
}

#ifdef _WIN32
static VOID WINAPI bqs_fiber_entry(LPVOID param) {
    bqs_worker_loop((BqsEngine *)param);
}
#else
static void *bqs_pthread_entry(void *param) {
    BqsEngine *vm = (BqsEngine *)param;
    pthread_mutex_lock(&vm->mu);
    while (vm->turn != 1) {
        pthread_cond_wait(&vm->cv_worker, &vm->mu);
    }
    pthread_mutex_unlock(&vm->mu);
    bqs_worker_loop(vm);
    return NULL;
}
#endif

static void bqs_free_engine(BqsEngine *vm) {
    if (!vm) return;
#ifdef _WIN32
    if (vm->js_fiber) {
        if (vm->state == BQS_STATE_DISPATCH) {
            vm->abort_flag = true;
            vm->guard.abort_flag = true;
            vm->reply_ok = false;
            bqs_switch_to_worker(vm);
        }
        vm->op = BQS_OP_EXIT;
        bqs_switch_to_worker(vm);
        DeleteFiber(vm->js_fiber);
        vm->js_fiber = NULL;
    }
#else
    if (vm->thread_started) {
        if (vm->state == BQS_STATE_DISPATCH) {
            vm->abort_flag = true;
            vm->guard.abort_flag = true;
            vm->reply_ok = false;
            bqs_switch_to_worker(vm);
        }
        vm->op = BQS_OP_EXIT;
        bqs_switch_to_worker(vm);
        pthread_join(vm->thread, NULL);
        vm->thread_started = false;
        pthread_mutex_destroy(&vm->mu);
        pthread_cond_destroy(&vm->cv_worker);
        pthread_cond_destroy(&vm->cv_caller);
    }
#endif
    if (vm->ctx) {
        for (size_t i = 0; i < vm->exprs_len; i++) {
            JS_FreeValue(vm->ctx, vm->exprs[i].fn);
            free(vm->exprs[i].spec);
            free(vm->exprs[i].src);
        }
        free(vm->exprs);
        vm->exprs = NULL;
        vm->exprs_len = 0;
        if (vm->has_object_prototype) JS_FreeValue(vm->ctx, vm->object_prototype);
        if (vm->has_deep_freeze) JS_FreeValue(vm->ctx, vm->deep_freeze_fn);
        if (vm->has_drain) JS_FreeValue(vm->ctx, vm->drain_fn);
        if (vm->has_is_overflow) JS_FreeValue(vm->ctx, vm->is_overflow_fn);
        JS_FreeContext(vm->ctx);
        vm->ctx = NULL;
    }
    if (vm->rt) {
        JS_FreeRuntime(vm->rt);
        vm->rt = NULL;
    }
    for (size_t i = 0; i < vm->modules_len; i++) {
        free(vm->modules[i].spec);
        free(vm->modules[i].code);
    }
    free(vm->modules);
    bqs_buf_free(&vm->op_spec);
    bqs_buf_free(&vm->op_src);
    bqs_buf_free(&vm->op_args);
    bqs_buf_free(&vm->out_buf);
    bqs_buf_free(&vm->req_module);
    bqs_buf_free(&vm->req_export);
    bqs_buf_free(&vm->req_args);
    bqs_buf_free(&vm->reply_buf);
    bqs_buf_free(&vm->diag_message);
    bqs_buf_free(&vm->diag_specifier);
    bqs_buf_free(&vm->diag_stack);
    free(vm);
}

static void bqs_write_err_out(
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

static int32_t bqs_add_module_internal(
    BqsEngine *vm,
    const char *spec,
    size_t spec_len,
    const char *code,
    size_t code_len,
    bool is_native,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    BqsBuf sbuf = { 0 };
    bqs_buf_set_bytes(&sbuf, spec, spec_len);
    if (sbuf.len == 0) {
        bqs_buf_free(&sbuf);
        bqs_write_err_out("module specifier must not be empty", BQS_DIAG_RUNTIME_THROW,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    if (strcmp(sbuf.data, BQS_NATIVE_BRIDGE) == 0 || strcmp(sbuf.data, BQS_FREEZE_MODULE) == 0) {
        bqs_buf_free(&sbuf);
        bqs_write_err_out("module specifier is reserved", BQS_DIAG_CAP_DENIED,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    BqsModule *existing = bqs_find_module(vm, sbuf.data);
    if (existing) {
        if (existing->compiled) {
            bqs_buf_free(&sbuf);
            bqs_write_err_out("module is already compiled and cannot be replaced", BQS_DIAG_RUNTIME_THROW,
                              err_buf, err_cap, out_err_len, out_err_kind);
            return BQS_STATUS_ERR;
        }
        char *nc = (char *)malloc(code_len + 1);
        if (!nc) {
            bqs_buf_free(&sbuf);
            bqs_write_err_out("memory limit exceeded", BQS_DIAG_MEMORY_LIMIT,
                              err_buf, err_cap, out_err_len, out_err_kind);
            return BQS_STATUS_ERR;
        }
        if (code_len > 0) memcpy(nc, code, code_len);
        nc[code_len] = '\0';
        free(existing->code);
        existing->code = nc;
        existing->code_len = code_len;
        existing->is_native = is_native;
        bqs_buf_free(&sbuf);
        return BQS_STATUS_OK;
    }
    if (vm->modules_len == vm->modules_cap) {
        size_t nc = vm->modules_cap ? vm->modules_cap * 2 : 16;
        BqsModule *nm = (BqsModule *)realloc(vm->modules, nc * sizeof(BqsModule));
        if (!nm) {
            bqs_buf_free(&sbuf);
            bqs_write_err_out("memory limit exceeded", BQS_DIAG_MEMORY_LIMIT,
                              err_buf, err_cap, out_err_len, out_err_kind);
            return BQS_STATUS_ERR;
        }
        vm->modules = nm;
        vm->modules_cap = nc;
    }
    char *sc = (char *)malloc(sbuf.len + 1);
    char *cc = (char *)malloc(code_len + 1);
    if (!sc || !cc) {
        free(sc);
        free(cc);
        bqs_buf_free(&sbuf);
        bqs_write_err_out("memory limit exceeded", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    memcpy(sc, sbuf.data, sbuf.len + 1);
    if (code_len > 0) memcpy(cc, code, code_len);
    cc[code_len] = '\0';
    BqsModule *m = &vm->modules[vm->modules_len++];
    m->spec = sc;
    m->code = cc;
    m->code_len = code_len;
    m->is_native = is_native;
    m->compiled = false;
    m->evaluated = false;
    m->mod_def = NULL;
    bqs_buf_free(&sbuf);
    return BQS_STATUS_OK;
}

/* ---------- Public C ABI ---------- */

uint64_t bqs_create(
    uint64_t memory_limit,
    uint64_t stack_limit,
    uint64_t step_budget,
    uint64_t max_result_nodes,
    int32_t harden,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    BqsEngine *vm = (BqsEngine *)calloc(1, sizeof(BqsEngine));
    if (!vm) {
        bqs_write_err_out("out of memory", BQS_DIAG_MEMORY_LIMIT, err_buf, err_cap, out_err_len, out_err_kind);
        return 0;
    }
    size_t slim = (size_t)stack_limit;
    if (slim < BQS_MIN_STACK_LIMIT) slim = BQS_MIN_STACK_LIMIT;
    size_t headroom = slim / 8;
    if (headroom > 16u * 1024u) headroom = 16u * 1024u;
    vm->guard.memory_limit = (size_t)memory_limit;
    vm->guard.stack_limit = slim;
    vm->guard.stack_threshold = slim - headroom;
    vm->guard.step_budget = step_budget > 0 ? (size_t)step_budget : 1;
    vm->harden = harden != 0;
    vm->max_result_nodes = max_result_nodes > (uint64_t)SIZE_MAX ? SIZE_MAX : (size_t)max_result_nodes;

    size_t reserve = slim + 2u * 1024u * 1024u;
    if (reserve < BQS_FIBER_RESERVE_MIN) reserve = BQS_FIBER_RESERVE_MIN;

#ifdef _WIN32
    vm->js_fiber = CreateFiberEx(BQS_FIBER_COMMIT, reserve, FIBER_FLAG_FLOAT_SWITCH, bqs_fiber_entry, vm);
    if (!vm->js_fiber) {
        bqs_write_err_out("failed to create QuickJS worker fiber", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        bqs_free_engine(vm);
        return 0;
    }
#else
    pthread_mutex_init(&vm->mu, NULL);
    pthread_cond_init(&vm->cv_worker, NULL);
    pthread_cond_init(&vm->cv_caller, NULL);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, reserve);
    if (pthread_create(&vm->thread, &attr, bqs_pthread_entry, vm) != 0) {
        pthread_attr_destroy(&attr);
        pthread_mutex_destroy(&vm->mu);
        pthread_cond_destroy(&vm->cv_worker);
        pthread_cond_destroy(&vm->cv_caller);
        bqs_write_err_out("failed to create QuickJS worker thread", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        bqs_free_engine(vm);
        return 0;
    }
    pthread_attr_destroy(&attr);
    vm->thread_started = true;
#endif

    vm->op = BQS_OP_SETUP;
    bqs_switch_to_worker(vm);
    if (vm->status != BQS_STATUS_OK) {
        bqs_write_err_out(vm->diag_message.data ? vm->diag_message.data : "setup failed",
                          vm->diag_kind, err_buf, err_cap, out_err_len, out_err_kind);
        bqs_free_engine(vm);
        return 0;
    }
    uint64_t handle = bqs_slot_insert(vm);
    if (handle == 0) {
        bqs_write_err_out("engine handle table exhausted", BQS_DIAG_MEMORY_LIMIT,
                          err_buf, err_cap, out_err_len, out_err_kind);
        bqs_free_engine(vm);
        return 0;
    }
    return handle;
}

void bqs_destroy(uint64_t handle) {
    BqsEngine *vm = bqs_slot_remove(handle);
    if (vm) {
        bqs_free_engine(vm);
    }
}

int32_t bqs_register_module(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *code,
    size_t code_len,
    int32_t is_ts,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) {
        bqs_write_err_out("invalid engine handle", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    if (is_ts) {
        bqs_write_err_out("TypeScript source must be compiled by TsCompiler before registering with QuickJs",
                          BQS_DIAG_TYPE_STRIP, err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    return bqs_add_module_internal(vm, (const char *)spec, spec_len, (const char *)code, code_len,
                                   false, err_buf, err_cap, out_err_len, out_err_kind);
}

int32_t bqs_register_native_module(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *names_packed,
    size_t names_len,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) {
        bqs_write_err_out("invalid engine handle", BQS_DIAG_HOST_ERROR,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    BqsBuf sbuf = { 0 };
    bqs_buf_set_bytes(&sbuf, (const char *)spec, spec_len);
    if (sbuf.len == 0 || bqs_is_relative(sbuf.data)) {
        bqs_buf_free(&sbuf);
        bqs_write_err_out("native module needs a bare specifier", BQS_DIAG_RUNTIME_THROW,
                          err_buf, err_cap, out_err_len, out_err_kind);
        return BQS_STATUS_ERR;
    }
    BqsBuf src = { 0 };
    bqs_buf_append_cstr(&src, "import { call, freeze } from \"" BQS_NATIVE_BRIDGE "\";\n");
    size_t pos = 0;
    size_t idx = 0;
    while (pos < names_len) {
        size_t start = pos;
        while (pos < names_len && names_packed[pos] != '\n') pos++;
        size_t nlen = pos - start;
        if (pos < names_len && names_packed[pos] == '\n') pos++;
        if (nlen == 0) continue;
        char varname[64];
        snprintf(varname, sizeof(varname), "__export%zu", idx++);
        bqs_buf_append_cstr(&src, "const ");
        bqs_buf_append_cstr(&src, varname);
        bqs_buf_append_cstr(&src, " = freeze((...args) => call(");
        bqs_buf_append_json_str(&src, sbuf.data, sbuf.len);
        bqs_buf_append_cstr(&src, ", ");
        bqs_buf_append_json_str(&src, (const char *)(names_packed + start), nlen);
        bqs_buf_append_cstr(&src, ", args));\nexport { ");
        bqs_buf_append_cstr(&src, varname);
        bqs_buf_append_cstr(&src, " as ");
        bqs_buf_append_bytes(&src, (const char *)(names_packed + start), nlen);
        bqs_buf_append_cstr(&src, " };\n");
    }
    int32_t rc = bqs_add_module_internal(vm, sbuf.data, sbuf.len, src.data ? src.data : "", src.len,
                                         true, err_buf, err_cap, out_err_len, out_err_kind);
    bqs_buf_free(&src);
    bqs_buf_free(&sbuf);
    return rc;
}

int32_t bqs_eval_module_begin(uint64_t handle, const uint8_t *entry, size_t entry_len) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return BQS_STATUS_ERR;
    if (vm->state != BQS_STATE_IDLE) {
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_HOST_ERROR;
        bqs_buf_set_cstr(&vm->diag_message, "engine is already executing");
        return BQS_STATUS_ERR;
    }
    bqs_buf_set_bytes(&vm->op_spec, (const char *)entry, entry_len);
    vm->op = BQS_OP_EVAL_MODULE;
    bqs_switch_to_worker(vm);
    return vm->status;
}

int32_t bqs_eval_expr_begin(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *src,
    size_t src_len,
    const uint8_t *args_json,
    size_t args_len) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return BQS_STATUS_ERR;
    if (vm->state != BQS_STATE_IDLE) {
        bqs_diag_clear(vm);
        vm->diag_kind = BQS_DIAG_HOST_ERROR;
        bqs_buf_set_cstr(&vm->diag_message, "engine is already executing");
        return BQS_STATUS_ERR;
    }
    bqs_buf_set_bytes(&vm->op_spec, (const char *)spec, spec_len);
    bqs_buf_set_bytes(&vm->op_src, (const char *)src, src_len);
    bqs_buf_set_bytes(&vm->op_args, (const char *)args_json, args_len);
    vm->op = BQS_OP_EVAL_EXPR;
    bqs_switch_to_worker(vm);
    return vm->status;
}

int32_t bqs_eval_resume(uint64_t handle, int32_t ok, const uint8_t *payload, size_t payload_len) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm || vm->state != BQS_STATE_DISPATCH) {
        return BQS_STATUS_ERR;
    }
    vm->reply_ok = ok != 0;
    bqs_buf_set_bytes(&vm->reply_buf, (const char *)payload, payload_len);
    bqs_switch_to_worker(vm);
    return vm->status;
}

size_t bqs_result_len(uint64_t handle) {
    BqsEngine *vm = bqs_slot_get(handle);
    return vm ? vm->out_buf.len : 0;
}

size_t bqs_result_copy(uint64_t handle, uint8_t *dst, size_t cap) {
    BqsEngine *vm = bqs_slot_get(handle);
    return vm ? bqs_copy_out(&vm->out_buf, dst, cap) : 0;
}

size_t bqs_req_len(uint64_t handle, int32_t field) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return vm->req_module.len;
    if (field == 1) return vm->req_export.len;
    return vm->req_args.len;
}

size_t bqs_req_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return bqs_copy_out(&vm->req_module, dst, cap);
    if (field == 1) return bqs_copy_out(&vm->req_export, dst, cap);
    return bqs_copy_out(&vm->req_args, dst, cap);
}

int32_t bqs_diag_meta(
    uint64_t handle,
    int32_t *out_kind,
    int32_t *out_has_line,
    uint32_t *out_line,
    int32_t *out_has_col,
    uint32_t *out_col) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return BQS_STATUS_ERR;
    if (out_kind) *out_kind = vm->diag_kind;
    if (out_has_line) *out_has_line = vm->diag_has_line ? 1 : 0;
    if (out_line) *out_line = vm->diag_line;
    if (out_has_col) *out_has_col = vm->diag_has_col ? 1 : 0;
    if (out_col) *out_col = vm->diag_col;
    return BQS_STATUS_OK;
}

size_t bqs_diag_len(uint64_t handle, int32_t field) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return vm->diag_message.len;
    if (field == 1) return vm->diag_specifier.len;
    return vm->diag_stack.len;
}

size_t bqs_diag_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap) {
    BqsEngine *vm = bqs_slot_get(handle);
    if (!vm) return 0;
    if (field == 0) return bqs_copy_out(&vm->diag_message, dst, cap);
    if (field == 1) return bqs_copy_out(&vm->diag_specifier, dst, cap);
    return bqs_copy_out(&vm->diag_stack, dst, cap);
}
