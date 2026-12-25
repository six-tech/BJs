# boxc

OXC `0.153.0` Rust `cdylib` / `staticlib` / `wasm32` backend implementing `bjs.TsCompiler`
(`boxc.TsCompiler.Oxc`) and `bjs.TsAnalyzer` (`boxc.TsAnalyzer.Oxc`), wired together via
`pub bundle Oxc`.

## Capabilities

- **Module & Expression Compilation (`TsCompiler.Oxc`):**
  - `.js`, `.ts`, `.jsx`, and `.tsx` (`SourceLang.{JavaScript, TypeScript, Jsx, Tsx}`) across
    `JsxRuntimeKind.{Preserve, Classic, Automatic}`.
  - Safe TypeScript `enum` lowering (`SemanticBuilder::new().with_enum_eval(true)`).
  - Standard V3 JSON sourcemap output (`CompileOptions.emit_v3_sourcemap: true`, custom `filename`)
    alongside Tier 1 0-based `SourceMapping` tuples.
  - Optional OXC minifier (`CompileOptions.minify: true`, `mangle_properties: None`) and explicit
    `ascii_only: true` codegen escaping so QuickJS UTF-8 columns align 1:1 with V3 UTF-16 sourcemaps.
  - Configurable `CompileOptions.freeze_specifier`: defaults to `.None` (no implicit freeze-module
    rejection in `boxc_compile_module_v2` or `scan_imports_full` unless explicitly set; legacy
    `boxc_compile_module` C-ABI retains the Tier 1 `"dxn.dtcg/freeze"` fallback).
- **Static Analysis (`TsAnalyzer.Oxc`):**
  - `parse_ast_json`: structured AST JSON projection (imports, exports, occupied bindings, top-level
    declarations, JSX tree with spans/line/col, and `ComponentMeta<C>` static/code extraction).
  - `scan_imports_full`: distinguishes static value/type-only/side-effect imports, `export ... from`,
    `export * from`, and dynamic `import()` (rejected unless `allow_dynamic_import: true`).
  - `strip_types_preserve_spans`: replaces stripped TS/TSX type spans with `' '` while preserving
    every `\n`/`\r` (optional async-IIFE wrapper), rejecting non-`declare` `enum` and constructor
    parameter properties.
  - `lookup_sourcemap`: greatest-lower-bound V3 JSON sourcemap lookup.

## Native & Wasm Build Prerequisites

Build the `boxc_native` shared library once before running `blood test` or linking consumers
(relative to `BJs/`):

```sh
cargo build --release --manifest-path boxc/native/Cargo.toml
```

This produces:
- Windows: `boxc/native/target/release/boxc_native.dll`, `boxc_native.dll.lib`, `boxc_native.lib`
- Linux: `boxc/native/target/release/libboxc_native.so`, `libboxc_native.a`
- macOS: `boxc/native/target/release/libboxc_native.dylib`, `libboxc_native.a`

To build the browser/Wasm compiler artifact (`boxc_native.wasm`, exporting `boxc_alloc` and
`boxc_dealloc` alongside the C-ABI entry points):

```sh
cargo build --release --target wasm32-unknown-unknown --manifest-path boxc/native/Cargo.toml
```

`boxc/native/target/` is ignored by git and must not be committed. Or fetch prebuilt SHA-256-verified
binaries via `./scripts/fetch-native.sh` (Linux/macOS) or `.\scripts\fetch-native.ps1` (Windows).

## Windows Static Library Linking

On Windows, `boxc/package.blood` links the static `boxc_native.lib` archive together with the
required Windows import libraries (`ntdll`, `userenv`, `ws2_32`, `bcrypt`) via `Ffi.windows.Link`
(`lib_dirs: ["native/target/release"]`, plus `%LIB%` when installed in a shared native folder).
No runtime `.dll` directory needs to be added to `PATH`, so `blood test --release --all-reaching boxc`
works directly — including under Blood's scrubbed `Pure`-cohort test environment:

```powershell
blood test --release --all-reaching boxc
```

## Coordinate & Identifier Conventions

- `JsDiagnostic.line` and `JsDiagnostic.column` are **1-based** line and UTF-8 character columns.
- `CompiledOutput.mappings` (`SourceMapping`) and `OriginalPosition` are **0-based** line and column pairs.
- `CompiledOutput.insertions` (`TextInsertion`) are **0-based** line/column and character lengths (matching `bjs.TextInsertion`).
- `is_valid_identifier` matches ECMAScript `IdentifierName` (`oxc::syntax::identifier::{is_identifier_start, is_identifier_part}`); callers check reserved words separately if forbidding keywords as bindings.
