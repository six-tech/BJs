---
title: QuickJS-NG backend (bquickjs)
description: Vendored QuickJS-NG v0.18.0 C shim, HARDEN bootstrap, resource budgets, and coroutine trampoline.
group: Backends
order: 30
---

`bquickjs` embeds vendored MIT-licensed QuickJS-NG `v0.18.0` (`d7215b0`) without `quickjs-libc.c`
OS I/O, compiled directly with `-O3` via Blood `Ffi { Link { c_sources } }`.

## Providing `QuickJs`

Blood `0.0.19` requires listing package-local `extern service` dependencies on layers, so
`bquickjs` exports `pub bundle QuickJs = { QuickJsAbi, JsEngine.QuickJs }`:

```blood
provide { bquickjs.QuickJs } {
    // Call bjs.JsEngine.* operations here.
}
```

## Sandbox and limits

- **Memory:** custom counting allocator (`_msize` / `malloc_usable_size` / `malloc_size`) enforcing
  `memory_limit` terminally.
- **Stack:** `JS_SetMaxStackSize` + `JS_UpdateStackTop` + `CHECK_STACK_ROOM` (64 KiB) enforcing
  `stack_limit` uncatchably.
- **Steps:** interrupt handler enforcing `step_budget` with single-retry `drain_counter()` reset
  before each evaluation.
- **`HARDEN` bootstrap:** removes `eval`, `Function`/`AsyncFunction`/`GeneratorFunction`/
  `AsyncGeneratorFunction`, `Promise`, `queueMicrotask`, `Array.fromAsync`,
  `AsyncDisposableStack`, `Math.random`, `Error.{prepareStackTrace,stackTraceLimit}`, and
  `RegExp.prototype.compile`; enforces 20-level RegExp nesting; deep-freezes intrinsics and inputs.

## Coroutine trampoline

Because Blood `0.0.19` second-class closures cannot be captured inside `@c_fn` callbacks, native
module calls yield from QuickJS to Blood's caller stack through a single-threaded coroutine
trampoline (Windows `CreateFiberEx` with `FIBER_FLAG_FLOAT_SWITCH`; POSIX ping-pong `pthread`). On
exit (`BQS_OP_EXIT`), the POSIX worker notifies `turn = 0` and returns cleanly so `pthread_join`
completes immediately.
