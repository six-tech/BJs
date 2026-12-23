# BJs — Agent Rules & Architecture

Reusable, swappable JS/TS engine and compiler workspace for Blood `0.0.19`.

## Mandatory Blood Skill Rule

**ALWAYS load and follow the Blood skill before writing, editing, or debugging ANY `.blood` or `package.blood` file:**
- Load `blood/SKILL.md` (and `bloodport/SKILL.md` when porting Rust code) from your configured skills directory.
- Consult `references/language.md`, `references/errors.md`, and `references/traps.md` for syntax, ownership, and diagnostic questions.
- Use the native `blood` CLI (`blood --version`):
  - `blood guide <topic>` (`std`, `language`, `ownership`, `effects`, `packages`, `ffi`, `traps`)
  - `blood map --sig src/` / `blood show --docs <sym>`
  - Inner loop: `blood --db .blood/worker-<name> test -k '<pat>' <file>` (always use an isolated `--db` per parallel worker; use the default `.blood/store` for final verification)
  - Finish gate: `blood check`, `blood lint` (**0 findings**), and `blood test --release --all-reaching` (**0 failed, 0 skipped, 0 refused**).

## Blood Language Rules (Never Violate)

- **Visibility:** Always write explicit `pub` on exported items/fields and `priv` on internal items/fields. Never leave new definitions bare.
- **No `let mut`:** Write `let i: u64 = 0; i += 1`.
- **No `copy struct`:** Write `@derive(Copy, Eq)` on plain value types (`linear struct` for must-consume handles). Never write `@derive(Clone)`.
- **Explicit `mut` / `move` at call sites:** `f(mut x)`, `f(move x)` (dot-call `mut` receiver is automatic).
- **Trailing effects:** `fn f(x: T) -> U needs { S } fails { E }` — `needs`/`fails` always come after `-> U`.
- **Leading-dot constructors:** `.Some(x)`, `.None`, `.Ok(x)`, `.Err(e)` (never `Option.Some { value: x }`).
- **Comments:** `//` and `///` ONLY (`/* */` is a syntax error).
- **No `as` casts:** Use `.to_f32()`, `.to_f64()`, `.to_u64()`, `.to_i64()`, `.to_u32()`, etc.
- **Zero `unsafe`:** Never write `unsafe` anywhere in `.blood`.
- **No struct operator overloading:** Use `.add()`, `.sub()`, `.mul()`, etc. on value types.
- **No unrefined `type` aliases & no trait associated types:** Use concrete types directly, flat `Vec`/slab containers, or Blood `service` seams.
- **Second-class closures only:** Pass `{ x => ... }` inline as call arguments; never store capturing closures in locals, structs, or enums.
- **No moving out of index places:** Use `std.mem.take`, `std.mem.replace`, `Vec.replace`, or `Vec.take`.
- **Pure contract package:** Keep `bjs` strictly `caps: []`, `test_caps: []`, and free of any QuickJS/OXC/VM-internal types.
- **Manifest rule:** Never put `src: "src"` in a `package.blood` that has `tests/` beside `src/`; every `Batch.include` glob must match at least one existing `.blood` file.
- **Omit trailing `;`** unless separating two statements on one line.
- **LF line endings:** Keep `core.autocrlf=false` and `core.eol=lf`.

## Architecture & Module Map

- `bjs/` — Pure `service JsEngine`, `service TsCompiler`, normalized `JsDiagnostic`, and mock test layers (`caps: []`).
- `bquickjs/` — QuickJS-NG C core + C23 shim via `c_sources` (`-O2`/`-O3`), implementing `layer JsEngine.QuickJs: bjs.JsEngine`.
- `boxc/` — Thin Rust `cdylib` wrapping pinned `oxc = 0.153.0`, implementing `layer TsCompiler.Oxc: bjs.TsCompiler`.
