# BJs

[![CI](https://github.com/six-tech/BJs/actions/workflows/ci.yml/badge.svg)](https://github.com/six-tech/BJs/actions/workflows/ci.yml)
[![Docs](https://github.com/six-tech/BJs/actions/workflows/docs.yml/badge.svg)](https://github.com/six-tech/BJs/actions/workflows/docs.yml)
![Blood 0.0.22](https://img.shields.io/badge/blood-0.0.22-blue)
![Zero unsafe](https://img.shields.io/badge/unsafe-0%20in%20.blood-brightgreen)

**Documentation:** https://six-tech.github.io/BJs/

A reusable, swappable JavaScript and TypeScript engine, analyzer, and compiler workspace for Blood
`0.0.22+`, with **zero `unsafe`** and **zero `std.Unsafe`** in `.blood`. Consumer packages (such as
[`BDtcg`](https://github.com/six-tech/BDtcg)'s `bdtcg_expressions` and Tinto's `tinto_js`) program
exclusively against the pure `bjs` service contracts (`JsEngine`, `TsCompiler`, `TsAnalyzer`, and
`JsAppHost`) and wire concrete backends with Blood's `provide { ... }`.

Today `BJs` ships three production backends — `bquickjs` (prebuilt vendored QuickJS-NG `v0.18.0`
pure-C23 Tier 1 sandbox + Tier 2 async app host, zero CMake, JIT off), `boxc` (pinned OXC `0.153.0`
Rust `cdylib`/`staticlib`/`wasm32` compiler & analyzer), and `bjs_web` (browser-native `wasm32`
host bridge + `bjs_web/js/bjs_web.js`) — plus pure in-memory mock layers for unit tests and a clean
drop-in slot for future `bibex` (Expo Ibex) adoption.

## Features

- **Pure VM-independent contracts (`bjs`, `caps: []`)**:
  - **Tier 1 (frozen):** `service JsEngine` (6 ops), `service TsCompiler` (4 ops), closed 12-variant
    `JsDiagnosticKind` (`0..11`), `JsDiagnostic`, `EngineConfig`, linear `EngineHandle`,
    `CompileOptions`, `CompiledOutput`, `SourceMapping`, `TextInsertion`, and `Mock` layers.
  - **Additive analyzer & Tier 2 contracts:** `SourceLang.{Jsx, Tsx}`, `JsxRuntimeKind`,
    `service TsAnalyzer` (`parse_ast_json`, `scan_imports_full`, `strip_types_preserve_spans`,
    `lookup_sourcemap`), `service JsAppHost` (linear `AppVmHandle`, `JsValId`, `ClassId`,
    `HostObjectId`, `AppVmConfig`, `BytecodeStrip`, `ChunkPayloadKind`, `DrainStatus`), plus
    `TsAnalyzer.Mock` and `JsAppHost.Mock`. Zero QuickJS or OXC types leak outside their packages.
- **QuickJS-NG `v0.18.0` pure-C23 backend (`bquickjs`)**:
  - Prebuilt `bquickjs_shim` shared/static library (`scripts/build-bquickjs.{sh,ps1}` or
    `scripts/fetch-native.{sh,ps1}` — zero C compilation for external `.Git` consumers, zero CMake,
    zero Rust, JIT off, zero LLRT).
  - **Tier 1 (`bquickjs.QuickJs`):** hardened expression/module sandbox with counting allocator
    (`memory_limit`), `stack_limit`, interrupt-driven `step_budget`, `max_result_nodes`, frozen
    intrinsics, cyclic ESM, JSON normalization, and same-thread coroutine trampoline dispatch
    (Windows `CreateFiberEx` / POSIX ping-pong `pthread`) with zero `@c_fn` or raw pointers in `.blood`.
  - **Tier 2 (`bquickjs.QuickJsApp`):** configurable intrinsics (`Promise`, `Date`, `Proxy`,
    `BigInt`, `WeakRef`, `DOMException`, `AToB`), microtask draining & unhandled rejection capture,
    opaque native classes with C-traced `JS_MarkValue` GC edges & weak wrapper identity cache
    (`a.x === a.x`), WTF-8 lone-surrogate sanitization, zero-copy `ArrayBuffer`/`Uint8Array`
    transfers, packed op-buffer batches, bytecode precompilation (`Nothing`/`Source`/`All` with
    automatic dynamic-import debug preservation), and sticky fatal `oom_latch`.
- **OXC `0.153.0` compiler & analyzer (`boxc`)**:
  - Panic-safe Rust `cdylib` / `staticlib` / `wasm32` (`boxc_native.wasm`) pinning `oxc = "=0.153.0"`.
  - **`boxc.TsCompiler.Oxc`:** JS/TS/JSX/TSX compilation (`Preserve` / `Classic` / `Automatic`),
    safe TS `enum` lowering, configurable `freeze_specifier`, standard V3 JSON sourcemaps,
    optional minifier (`mangle_properties: None`) + `ascii_only` codegen, uncatchable stack-check
    instrumentation, Unicode identifier checks, and `.d.ts` validation.
  - **`boxc.TsAnalyzer.Oxc` & `boxc.Oxc` bundle:** structured AST JSON projection (including
    `ComponentMeta<C>` static/code extraction), full static/re-export/dynamic import scanner,
    space-preserving TS/TSX span stripping, and V3 sourcemap lookup.
- **Browser-native Wasm host (`bjs_web`)**:
  - Implements `bjs.JsAppHost` (`bjs_web.BrowserHost`) over `@target(os: "wasm") extern service WebJsAbi`
    guarded by `std.os.target() is std.os.Os.Wasm` (compiles and tests cleanly on native hosts too).
  - Matching 20-bit-index / 12-bit-generation handle table (`0..=3` immortals, `0xFFFFFFFF`
    exception, resting-slot quarantine) paired with companion `bjs_web/js/bjs_web.js` (`>>> 0` sign
    normalization, `WeakRef`/`FinalizationRegistry` wrapper cache, binary/packed-batch transfer,
    throttled `trace()` cycle accounting).

## Platform support & prebuilt releases

| Platform | CI Status | Prebuilt Release Artifacts |
| --- | --- | --- |
| Linux x86_64 (`ubuntu-24.04`) | Tested in CI (`check`, `lint`, release tests, `wasm32`, `node --test`) | `boxc_native` (`.so`, `.a`), `bquickjs_shim` (`.so`, `.a`, `.h`) |
| Linux arm64 (`ubuntu-24.04-arm`) | Release matrix | `boxc_native` (`.so`, `.a`), `bquickjs_shim` (`.so`, `.a`, `.h`) |
| macOS arm64 (`macos-15`) | Tested in CI (`check`, `lint`, release tests, `wasm32`, `node --test`) | `boxc_native` (`.dylib`, `.a`), `bquickjs_shim` (`.dylib`, `.a`, `.h`) |
| Windows x86_64 (`windows-latest`) | Tested in CI (`check`, `lint`, release tests, `node --test`) | `boxc_native` (`.dll`, `.dll.lib`, `.lib`), `bquickjs_shim` (`.dll`, `.dll.lib`, `.lib`, `.h`) |
| iOS arm64 / Simulator arm64 | Release matrix | `boxc_native` (`.a`), `bquickjs_shim` (`.a`, `.h`) |
| Android arm64 | Release matrix | `boxc_native` (`.so`), `bquickjs_shim` (`.so`, `.a`, `.h`) |
| Web (`wasm32-unknown-unknown`) | `boxc_native.wasm` built in CI & Release | `boxc_native.wasm` (browser JS uses `bjs_web` + `bjs_web/js/bjs_web.js`) |

- **Blood:** `0.0.22+`
- **Build prerequisites (building from source):** Clang 16+ (for `scripts/build-bquickjs.{sh,ps1}`),
  Rust stable (for `boxc/native`), and Node.js 20+ (for `bjs_web/tests/bjs_web_js_test.mjs`). Or
  fetch prebuilt SHA-256-verified binaries with `./scripts/fetch-native.sh` /
  `.\scripts\fetch-native.ps1`.

## Quick start

Build (or fetch) both native libraries once:

```sh
cargo build --release --manifest-path boxc/native/Cargo.toml
bash ./scripts/build-bquickjs.sh
```

Or on Windows PowerShell:

```powershell
cargo build --release --manifest-path boxc/native/Cargo.toml
.\scripts\build-bquickjs.ps1
```

Export the dynamic library paths when running tests that link `boxc_native` and `bquickjs_shim`:

- **Linux:** `export LD_LIBRARY_PATH="${PWD}/boxc/native/target/release:${PWD}/bquickjs/native/out${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"`
- **macOS:** `export DYLD_LIBRARY_PATH="${PWD}/boxc/native/target/release:${PWD}/bquickjs/native/out${DYLD_LIBRARY_PATH:+:${DYLD_LIBRARY_PATH}}"`
- **Windows PowerShell:** `$env:PATH = "boxc\native\target\release;bquickjs\native\out;$env:PATH"`

Then run:

```sh
blood check
blood lint --json
blood test --release --all-reaching
node --test bjs_web/tests/bjs_web_js_test.mjs
```

## Examples

### Evaluate a hardened expression with `bquickjs.QuickJs`

```rust
provide { bquickjs.QuickJs } {
    let config = bjs.EngineConfig {
        memory_limit: 16_777_216
        stack_limit: 262_144
        step_budget: 1_000
        harden: true
    }
    let handle = bjs.JsEngine.create(config)?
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

### Compile TSX and query AST with `boxc.Oxc`

```rust
provide { boxc.Oxc } {
    let options = bjs.CompileOptions {
        jsx: bjs.JsxConfig { runtime: .Automatic, import_source: .Some("react") }
        emit_v3_sourcemap: true
        ascii_only: true
    }
    let compiled = bjs.TsCompiler.compile_module(
        "export const Badge = (p: { label: string }) => <span>{p.label}</span>;",
        .Tsx,
        options,
    )?
    assert compiled.source_map_json is .Some(_)

    let ast_json = bjs.TsAnalyzer.parse_ast_json(
        "export const Badge = () => <span />;",
        .Tsx,
        bjs.AstQueryOptions {},
    )?
    assert ast_json.contains("\"components\"")
}
```

### Test consumer code with pure mock layers

```rust
provide { bjs.JsEngine.Mock, bjs.TsCompiler.Mock, bjs.TsAnalyzer.Mock, bjs.JsAppHost.Mock } {
    assert bjs.TsCompiler.is_valid_identifier("themeColor")
}
```

## Architecture

```text
consumer (e.g. BDtcg/bdtcg_expressions, Tinto/tinto_js)
        │  needs { bjs.JsEngine | bjs.JsAppHost, bjs.TsCompiler | bjs.TsAnalyzer }
        ▼
┌──────────────────────────────────────────────────────────┐
│  bjs (caps: [], zero VM types leaked)                    │
│  JsEngine · TsCompiler · TsAnalyzer · JsAppHost          │
└──────────┬───────────────────────┬───────────────────────┘
           │                       │
           ▼                       ▼
bquickjs.QuickJs / QuickJsApp   boxc.Oxc (TsCompiler + TsAnalyzer)
(QuickJS-NG v0.18.0 pure C23)   (OXC 0.153.0 Rust cdylib/wasm32)
bjs_web.BrowserHost             [future slot: bibex (Expo Ibex)]
(wasm32 + bjs_web/js/bjs_web.js)
```

## Workspace Packages

| Package | Path | Role |
| --- | --- | --- |
| `bjs` | `bjs/` | Pure service contracts (`JsEngine`, `TsCompiler`, `TsAnalyzer`, `JsAppHost`, `JsDiagnostic`, `Mock` layers; `caps: []`) |
| `bquickjs` | `bquickjs/` | Prebuilt QuickJS-NG `v0.18.0` pure-C23 shim implementing `QuickJs` (Tier 1) and `QuickJsApp` (Tier 2) |
| `boxc` | `boxc/` | Pinned OXC `0.153.0` Rust `cdylib`/`staticlib`/`wasm32` implementing `TsCompiler.Oxc`, `TsAnalyzer.Oxc`, and `pub bundle Oxc` |
| `bjs_web` | `bjs_web/` | Browser-native `wasm32` `JsAppHost` (`BrowserHost`), generation-checked 20b/12b handle table, and companion `bjs_web/js/bjs_web.js` |

## Documentation

Browse the full documentation site at **https://six-tech.github.io/BJs/** or read the source
chapters under [`docs/content/docs/`](docs/content/docs/):

1. [Getting started](docs/content/docs/getting-started.md) — build prerequisites and first run
2. [Service contracts (`bjs`)](docs/content/docs/services.md) — `JsEngine`, `TsCompiler`, `TsAnalyzer`, `JsAppHost`, mocks
3. [QuickJS-NG backend (`bquickjs`)](docs/content/docs/bquickjs.md) — Tier 1 sandbox, Tier 2 async app host, limits
4. [OXC backend (`boxc`)](docs/content/docs/boxc.md) — TS/JSX/TSX stripping, V3 sourcemaps, minifier, AST JSON, import scan
5. [Swapping backends](docs/content/docs/swapping-backends.md) — multi-repo workspaces, `bjs_web`, and future `bibex`
6. [Platform support and CI](docs/content/docs/platform-and-ci.md) — Linux, macOS, Windows, mobile, and Web notes

## License

MIT-licensed QuickJS-NG `v0.18.0` vendored under `bquickjs/c/vendor/LICENSE`; `boxc` wraps OXC
`0.153.0`. See [`boxc/README.md`](boxc/README.md) for `cdylib` and `wasm32` build details.
