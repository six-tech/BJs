---
title: Service contracts (bjs)
description: Pure Blood JsEngine, TsCompiler, JsDiagnostic, linear EngineHandle, and Mock layers with zero VM types leaked.
group: Contracts
order: 20
---

`bjs` has `caps: []` and `test_caps: []`, and exposes no QuickJS or OXC types.

## `service JsEngine`

- `create(cfg: EngineConfig) -> EngineHandle fails { JsDiagnostic }`
- `destroy(move h: EngineHandle) -> ()` — `EngineHandle` is a `linear struct` so handles must be
  consumed (`defer bjs.JsEngine.destroy(move handle)`).
- `register_module(h, specifier, source)` / `register_native_module(h, specifier, exports)`
- `eval_module(h, entry, dispatch)` / `eval_expr(h, wrapper_spec, wrapper_src, args_json, dispatch)`

The `dispatch` callback uses `(str, str, str) -> Result<str, HostError>` because Blood `0.0.19`
closure types forward `fails E` rather than naming concrete error types.

## `service TsCompiler`

- `check_expression(source, lang) -> () fails { JsDiagnostic }`
- `compile_module(source, lang, options) -> CompiledOutput fails { JsDiagnostic }`
- `is_valid_identifier(name) -> bool`
- `validate_dts(source) -> () fails { JsDiagnostic }`

## Diagnostics and mocks

`JsDiagnosticKind` is a closed 12-variant enum (`Syntax`, `Semantic`, `TypeStrip`, `Regex`,
`FuelExhausted`, `MemoryLimit`, `StackOverflow`, `RuntimeThrow`, `CyclicImport`, `MissingModule`,
`CapDenied`, `HostError`). `bjs/src/mock.blood` supplies `JsEngine.Mock` and `TsCompiler.Mock` for
pure consumer unit tests.
