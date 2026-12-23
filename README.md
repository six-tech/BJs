# BJs

[![CI](https://github.com/six-tech/BJs/actions/workflows/ci.yml/badge.svg)](https://github.com/six-tech/BJs/actions/workflows/ci.yml)
[![Docs](https://github.com/six-tech/BJs/actions/workflows/docs.yml/badge.svg)](https://github.com/six-tech/BJs/actions/workflows/docs.yml)
![Blood 0.0.19](https://img.shields.io/badge/blood-0.0.19-blue)
![Zero unsafe](https://img.shields.io/badge/unsafe-0%20in%20.blood-brightgreen)

**Documentation:** https://six-tech.github.io/BJs/

A reusable, swappable JavaScript and TypeScript engine and compiler workspace for Blood `0.0.19`,
with **zero `unsafe`** and **zero `std.Unsafe`** in `.blood`. Consumer packages (such as
[`BDtcg`](https://github.com/six-tech/BDtcg)'s `bdtcg_expressions`) program exclusively against
the pure `bjs` service contracts (`JsEngine` and `TsCompiler`) and wire concrete backends with
Blood's `provide { ... }`.

Today `BJs` ships two production backends — `bquickjs` (vendored QuickJS-NG `v0.18.0` via a coarse
C shim compiled directly with Clang, zero CMake) and `boxc` (pinned OXC `0.153.0` Rust `cdylib`) —
plus in-memory mock layers for unit tests and a clean drop-in slot for future `bibex` (Expo Ibex)
adoption.

## Features

- **Pure VM-independent contracts (`bjs`, `caps: []`)**: `service JsEngine`, `service TsCompiler`,
  closed 12-variant `JsDiagnosticKind`, `JsDiagnostic`, `EngineConfig`, linear `EngineHandle`,
  `CompileOptions`, `CompiledOutput`, `SourceMapping`, `TextInsertion`, and `Mock` layers. Zero
  QuickJS or OXC types leak outside their backend packages.
- **Sandboxed QuickJS-NG runtime (`bquickjs`)**:
  - Compiled directly via Blood `Ffi { Link { c_sources } }` (`-O3`, zero CMake, no `quickjs-libc.c`
    OS I/O).
  - Counting allocator enforcing `memory_limit`, `JS_SetMaxStackSize` + `CHECK_STACK_ROOM` headroom
    enforcing `stack_limit` uncatchably, and interrupt-driven `step_budget` with single-retry
    `drain_counter()` reset between calls.
  - `HARDEN` bootstrap blocking `eval`, `Function`/`AsyncFunction`/`GeneratorFunction`/
    `AsyncGeneratorFunction`, `Promise`, `queueMicrotask`, `Array.fromAsync`,
    `AsyncDisposableStack`, `Math.random`, `Error.{prepareStackTrace,stackTraceLimit}`, and
    `RegExp.prototype.compile`; 20-level RegExp nesting check; deep-frozen intrinsics & inputs; no
    `Date`, `Proxy`, `WeakRef`, or timers.
  - Static and cyclic ES module loading, JSON normalization (`-0.0` -> `0`, integral `±2^53`,
    rejects `NaN`/`Infinity`/`undefined`/symbols/bigints/functions/non-plain objects), and
    synchronous native module dispatch over a single-threaded coroutine trampoline (Windows
    `CreateFiberEx` / POSIX ping-pong `pthread`) with zero `@c_fn` or raw pointers in `.blood`.
- **OXC `0.153.0` TypeScript compiler (`boxc`)**:
  - Panic-safe Rust `cdylib` (`catch_unwind` around every `extern "C"` boundary) pinning
    `oxc = "=0.153.0"` (`ast_visit`, `codegen`, `regular_expression`, `semantic`, `transformer`).
  - Expression checking, ES/TS parsing with RegExp syntax errors, `SemanticBuilder` early errors,
    static import scanning (rejecting dynamic `import()` and internal freeze module), uncatchable
    stack-overflow instrumentation (`try`/`catch`/`finally` + iterator `return`), TypeScript type
    stripping with 0-based `SourceMapping` + `TextInsertion` remapping, Unicode ES identifier check,
    and `.d.ts` declaration validation.
- **Swappable by design**: consumers write `needs { bjs.JsEngine, bjs.TsCompiler }` and swap
  `provide { bquickjs.QuickJs, boxc.TsCompiler.Oxc }` for `JsEngine.Mock` / `TsCompiler.Mock` (or
  a future `bibex.Ibex` backend) with zero code changes.

## Platform support

| Platform | Status |
| --- | --- |
| Linux x86_64 (`ubuntu-24.04`) | Tested in CI: `check`, `lint` (`0` findings), release tests (`bjs`, `bquickjs`, `boxc`) |
| macOS arm64 (`macos-15`) | Tested in CI: `check`, `lint` (`0` findings), release tests (`bjs`, `bquickjs`, `boxc`) |
| Windows x86_64 | Verified locally with Clang 21 + MSVC (`boxc\native\target\release` required on runtime `PATH`) |

- **Blood:** `0.0.19`
- **Build prerequisites:** Clang 16+ (for `bquickjs` `c_sources`) and Rust stable (for
  `boxc/native` `cdylib`).

## Quick start

Build the `boxc_native` Rust `cdylib` once:

```sh
cargo build --release --manifest-path boxc/native/Cargo.toml
```

Export the dynamic library path when running tests that link `boxc_native`:

- **Linux:** `export LD_LIBRARY_PATH="${PWD}/boxc/native/target/release${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"`
- **macOS:** `export DYLD_LIBRARY_PATH="${PWD}/boxc/native/target/release${DYLD_LIBRARY_PATH:+:${DYLD_LIBRARY_PATH}}"`
- **Windows PowerShell:** `$env:PATH = "boxc\native\target\release;$env:PATH"`

Then run:

```sh
blood check bjs bquickjs boxc
blood lint bjs bquickjs boxc
blood test --release --all-reaching bjs
blood test --release --all-reaching bquickjs
blood test --release --all-reaching boxc
```

## Examples

### Evaluate a hardened expression with `bquickjs.QuickJs`

```blood
provide { bquickjs.QuickJs } {
    let cfg = bjs.EngineConfig {
        memory_limit: 16_777_216
        stack_limit: 262_144
        step_budget: 1_000
        harden: true
    }
    let handle = bjs.JsEngine.create(cfg)?
    defer bjs.JsEngine.destroy(move handle)

    let out = bjs.JsEngine.eval_expr(
        handle,
        "expr://add",
        "export default (a, b) => a + b;",
        "[2, 40]",
        { _mod, _exp, _args => .Err(bjs.HostError { message: "unexpected host call" }) },
    )?
    assert out == "42"
}
```

### Compile and strip TypeScript with `boxc.TsCompiler.Oxc`

```blood
provide { boxc.TsCompiler.Oxc } {
    let opts = bjs.CompileOptions {
        source_map: true
        instrument_stack_checks: true
        freeze_specifier: .None
    }
    let compiled = bjs.TsCompiler.compile_module(
        "export const sum = (a: number, b: number): number => a + b;",
        .TypeScript,
        opts,
    )?
    assert compiled.code.contains("const sum")
}
```

### Test consumer code with pure mock layers

```blood
provide { bjs.JsEngine.Mock, bjs.TsCompiler.Mock } {
    assert bjs.TsCompiler.is_valid_identifier("themeColor")
}
```

## Architecture

```text
consumer (e.g. BDtcg/bdtcg_expressions)
        │  needs { bjs.JsEngine, bjs.TsCompiler }
        ▼
┌─────────────────────────────────────────┐
│  bjs (caps: [], zero VM types leaked)   │
│  service JsEngine  ·  service TsCompiler│
└───────┬─────────────────────────┬───────┘
        │                         │
        ▼                         ▼
bquickjs.QuickJs           boxc.TsCompiler.Oxc
(QuickJS-NG v0.18.0 C)     (OXC 0.153.0 Rust cdylib)
   [future slot: bibex (Expo Ibex)]
```

## Workspace Packages

| Package | Path | Role |
| --- | --- | --- |
| `bjs` | `bjs/` | Pure service contracts (`JsEngine`, `TsCompiler`, `JsDiagnostic`, `Mock` layers; `caps: []`) |
| `bquickjs` | `bquickjs/` | Vendored QuickJS-NG `v0.18.0` C shim implementing `JsEngine.QuickJs` (`pub bundle QuickJs`) |
| `boxc` | `boxc/` | Pinned OXC `0.153.0` Rust `cdylib` implementing `TsCompiler.Oxc` |

## Documentation

Browse the full documentation site at **https://six-tech.github.io/BJs/** or read the source
chapters under [`docs/content/docs/`](docs/content/docs/):

1. [Getting started](docs/content/docs/getting-started.md) — build prerequisites and first run
2. [Service contracts (`bjs`)](docs/content/docs/services.md) — `JsEngine`, `TsCompiler`, `JsDiagnostic`, mocks
3. [QuickJS-NG backend (`bquickjs`)](docs/content/docs/bquickjs.md) — sandbox, coroutine trampoline, limits
4. [OXC backend (`boxc`)](docs/content/docs/boxc.md) — TS stripping, source maps, instrumentation
5. [Swapping backends](docs/content/docs/swapping-backends.md) — multi-repo workspaces and future `bibex`
6. [Platform support and CI](docs/content/docs/platform-and-ci.md) — Linux, macOS, Windows notes

## License

MIT-licensed QuickJS-NG `v0.18.0` vendored under `bquickjs/c/vendor/LICENSE`; `boxc` wraps OXC
`0.153.0`. See [`boxc/README.md`](boxc/README.md) for `cdylib` build details.
