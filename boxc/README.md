# boxc

OXC `0.153.0` Rust `cdylib` backend implementing `bjs.TsCompiler` (`boxc.TsCompiler.Oxc`).

## Native Build Prerequisite

Build the `boxc_native` shared library once before running `blood test` or linking consumers (relative to `BJs/`):

```sh
cargo build --release --manifest-path boxc/native/Cargo.toml
```

This produces:
- Windows: `boxc/native/target/release/boxc_native.dll` and `boxc_native.dll.lib`
- Linux: `boxc/native/target/release/libboxc_native.so`
- macOS: `boxc/native/target/release/libboxc_native.dylib`

`boxc/native/target/` is ignored by git and must not be committed.

## Windows Runtime `PATH` Note

Blood `0.0.19` links `boxc_native.dll.lib` via `Ffi.windows.Link.lib_dirs`, but does not automatically add `lib_dirs` to `PATH` when launching test binaries (without it, Windows exits `53` / `STATUS_DLL_NOT_FOUND`). On Windows PowerShell, prepend the relative directory for the duration of the command (from `BJs/`):

```powershell
$old=$env:PATH; $env:PATH="boxc\native\target\release;$env:PATH"
blood test --release boxc
$env:PATH=$old
```

From the ancestor workspace (`../_wt/bdtcg-port`), use `BJs\boxc\native\target\release`.

## Coordinate & Identifier Conventions

- `JsDiagnostic.line` and `JsDiagnostic.column` are **1-based** line and UTF-8 character columns.
- `CompiledOutput.mappings` (`SourceMapping`) are **0-based** generated/source line and column pairs (matching OXC source maps).
- `CompiledOutput.insertions` (`TextInsertion`) are **0-based** line/column and character lengths (matching `bjs.TextInsertion`).
- `is_valid_identifier` matches ECMAScript `IdentifierName` (`oxc::syntax::identifier::{is_identifier_start, is_identifier_part}`); callers check reserved words separately if forbidding keywords as bindings.
- `freeze_specifier: .None` defaults to `"dxn.dtcg/freeze"` for both internal-import rejection and stack-check imports.
