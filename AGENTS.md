# BJs — Agent Rules & Architecture

Reusable, swappable JS/TS engine and compiler workspace for Blood `0.0.22+`.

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

- `bjs/` — Pure `service JsEngine`, `service TsCompiler`, `service TsAnalyzer`, `service JsAppHost`, normalized `JsDiagnostic`, and mock test layers (`caps: []`).
- `bquickjs/` — Prebuilt `bquickjs_shim` (built via `./scripts/build-bquickjs.sh` or `.\scripts\build-bquickjs.ps1`), implementing Tier 1 `QuickJs` + pure-C23 Tier 2 `QuickJsApp` (JIT OFF, 0% LLRT).
- `boxc/` — Prebuilt Rust `cdylib`/`staticlib`/`wasm32` wrapping pinned `oxc = 0.153.0`, exporting `pub bundle Oxc = { BoxcFfi, TsCompiler.Oxc, TsAnalyzer.Oxc }` (JSX/TSX, V3 sourcemaps, AST JSON `*.meta.tsx`, minifier, `wasm32` `boxc_native.wasm`).
- `bjs_web/` — Browser host (`pub bundle BrowserHost` over `@target(os: "wasm") WebJsAbi`, 20-bit/12-bit generation-checked `HandleTable`, `bjs_web/js/bjs_web.js`).
- **Local build & CI:** Rebuild local `bquickjs_shim` with `./scripts/build-bquickjs.sh` or `.\scripts\build-bquickjs.ps1`; on Windows, `bquickjs` and `boxc` link static `.lib` archives (`bquickjs_shim.lib` compiled with `-fms-runtime-lib=dll` and `boxc_native.lib` + `ntdll`/`userenv`/`ws2_32`/`bcrypt`) with zero runtime `.dll` `PATH` dependency; CI runs Linux, macOS, and Windows (`verify-windows`) plus `wasm32` `boxc_native.wasm` and `node --test bjs_web/tests/bjs_web_js_test.mjs`.

## Releases (BloodyRelease)

`BloodyRelease` is in effect for releases, configured by `bloody-release.toml` (all 4 packages share `version_group = "bjs"` and a single `vX.Y.Z` tag owned by `bjs`; existing `.github/workflows/release.yml` builds native C-ABI + `wasm32` artifacts and publishes GitHub Releases, so `git_release_enable = false`).

- **Use Conventional Commits** (`feat:`, `fix:`, `perf:`, `feat!:`). **Do not manually bump `package.blood` versions, edit `CHANGELOG.md` release headers, or push `v*.*.*` tags by hand** — let `bloody-release` drive them.
- **Install CLI:** download `bloody-release-{linux-x86_64,macos-arm64,windows-x86_64.exe}` from https://github.com/six-tech/BloodyRelease/releases/latest (or build from `../BloodyRelease` via `blood build --opt 3 pkg/bloody_cli -o target/bloody-release`).
- **Standard commands (run from repo root):**
  - Preview next bump & tags: `bloody-release update --manifest-path workspace.blood --dry-run -o json`
  - Apply version bumps & `CHANGELOG.md`: `bloody-release update --manifest-path workspace.blood`
  - Open/update Release PR: `bloody-release release-pr --manifest-path workspace.blood --git-token "$GIT_TOKEN"`
  - Preview/create release tag (`verify_check`, `verify_lint`, `verify_test` enabled): `bloody-release release --manifest-path workspace.blood --dry-run` (drop `--dry-run` and pass `--git-token "$GIT_TOKEN"` to tag & push)
  - Explicit version override across all 4 packages: `bloody-release set-version <version> --manifest-path workspace.blood`
  - Note: a tag pushed with default `GITHUB_TOKEN` will not trigger downstream `.github/workflows/release.yml`; use a PAT or GitHub App token when automating CI tag pushes.
