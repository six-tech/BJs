---
title: BJs
description: Reusable, swappable JavaScript and TypeScript engine and compiler workspace for Blood 0.0.19 — pure bjs service contracts, QuickJS-NG v0.18.0, and OXC 0.153.0 with zero unsafe in Blood.
eyebrow: JS/TS stack for Blood
headline: Swappable JS/TS execution and compilation for Blood.
lede: >-
  BJs separates pure Blood service contracts (bjs) from concrete backends: QuickJS-NG v0.18.0
  (bquickjs) compiled directly via Clang c_sources and OXC 0.153.0 (boxc) wrapped as a panic-safe
  Rust cdylib — zero unsafe and zero raw pointers in Blood.
install: |-
  cargo build --release --manifest-path boxc/native/Cargo.toml
  blood test --release --all-reaching bjs bquickjs boxc
facts:
  - { label: Contracts, value: "bjs (caps: [], pure Blood)" }
  - { label: JS engine, value: "QuickJS-NG v0.18.0" }
  - { label: TS compiler, value: "OXC 0.153.0 cdylib" }
  - { label: Safety, value: "0 unsafe in .blood" }
  - { label: Dispatch, value: "Coroutine trampoline" }
  - { label: Future slot, value: "bibex (Expo Ibex)" }
heroTitle: eval.blood
heroLang: blood
heroCode: |
  provide { bquickjs.QuickJs } {
      let handle = bjs.JsEngine.create(bjs.EngineConfig {
          memory_limit: 16_777_216
          stack_limit: 262_144
          step_budget: 1_000
          harden: true
      })?
      defer bjs.JsEngine.destroy(move handle)

      let out = bjs.JsEngine.eval_expr(
          handle,
          "expr://add",
          "export default (a, b) => a + b;",
          "[2, 40]",
          { _m, _e, _a => .Err(bjs.HostError { message: "unexpected" }) },
      )?
      assert out == "42"
  }
features:
  - title: Pure, VM-independent contracts
    text: "bjs defines service JsEngine, service TsCompiler, closed 12-variant JsDiagnosticKind, linear EngineHandle, and Mock layers with caps: [] and zero backend leaks."
    link: ./docs/services.md
  - title: Hardened QuickJS-NG v0.18.0
    text: Compiles directly via c_sources (-O3, zero CMake) with counting-allocator memory limits, uncatchable stack limits, deterministic step budgets, and HARDEN bootstrap.
    link: ./docs/bquickjs.md
  - title: Zero-@c_fn sync native dispatch
    text: Single-threaded coroutine trampoline (Windows Fiber / POSIX ping-pong pthread) keeps Blood's second-class dispatch closure on Blood's own stack with zero raw pointers.
    link: ./docs/bquickjs.md
  - title: Panic-safe OXC 0.153.0 cdylib
    text: Parses JS/TS, catches early semantic and RegExp errors, instruments stack-overflow checks, strips types with 0-based source maps, and validates .d.ts files.
    link: ./docs/boxc.md
  - title: Built for clean backend swaps
    text: Consumers like BDtcg's bdtcg_expressions program solely against needs { bjs.JsEngine, bjs.TsCompiler }, keeping a future bibex swap to one provide line.
    link: ./docs/swapping-backends.md
  - title: Verified on Linux, macOS & Windows
    text: Clean zero-unsafe FFI across ubuntu-24.04, macos-15, and Windows x86_64 with Clang 16+ and Rust stable.
    link: ./docs/platform-and-ci.md
next:
  - { title: Get started, text: "Build boxc_native and run all three package suites.", link: ./docs/getting-started.md }
  - { title: Service contracts, text: "Explore JsEngine, TsCompiler, and JsDiagnostic.", link: ./docs/services.md }
  - { title: bquickjs internals, text: "Sandbox rules, limits, and the coroutine trampoline.", link: ./docs/bquickjs.md }
  - { title: boxc internals, text: "OXC pipeline, coordinates, and .d.ts validation.", link: ./docs/boxc.md }
---

## Architecture at a glance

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

## Build and test

```bash
cargo build --release --manifest-path boxc/native/Cargo.toml
blood check bjs bquickjs boxc
blood lint bjs bquickjs boxc
blood test --release --all-reaching bjs
blood test --release --all-reaching bquickjs
blood test --release --all-reaching boxc
```
