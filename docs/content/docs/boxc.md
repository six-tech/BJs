---
title: OXC backend (boxc)
description: Pinned OXC 0.153.0 panic-safe Rust cdylib implementing bjs.TsCompiler with source maps and instrumentation.
group: Backends
order: 40
---

`boxc` wraps pinned `oxc = "=0.153.0"` (`default-features = false`, features: `ast_visit`,
`codegen`, `regular_expression`, `semantic`, `transformer`) as a Rust `cdylib` (`boxc_native`).

## Zero-`unsafe` Blood binding

Every `extern "C"` entrypoint wraps execution in `std::panic::catch_unwind` and returns nullable
handles decoded in Blood through `Option<std.ffi.Ptr<u8>>` + `boxc_buf_len` + `boxc_buf_copy` +
`defer boxc_free_buf` — zero `unsafe` and zero `std.Unsafe` in `.blood`.

## Compilation pipeline

- `parse_expression` single-expression check and `parse` with `parse_regular_expression: true`
- `SemanticBuilder::with_check_syntax_error(true).with_enum_eval(true)` early errors
- `ImportScan` collecting static imports / `export from` / `export *` while rejecting dynamic
  `import()` and the internal freeze specifier (`dxn.dtcg/freeze` by default)
- `Scan` + instrumentation for uncatchable stack-overflow checks (`try`/`catch`/`finally` and
  iterator `return`)
- `Transformer` (`only_remove_type_imports: true`) + `Codegen` source map (`expression.ts`)
- `is_valid_identifier` (ECMAScript `IdentifierName`; callers check JS reserved words separately)
- `validate_dts` checking generated or host `.d.ts` declarations

## Coordinate conventions

- `TextInsertion` (`line`, `col`, `len`) and `SourceMapping` (`gen_line`, `gen_col`, `src_line`,
  `src_col`) are **0-based**.
- `JsDiagnostic.line` and `JsDiagnostic.column` are **1-based**.
