---
title: Platform support and CI
description: Running BJs on Linux, macOS, Windows, iOS, Android, and Web (wasm32), plus prebuilt C-ABI release artifacts.
group: Reference
order: 60
---

## Prebuilt C-ABI artifacts

`BJs` publishes SHA-256-verified native archives on GitHub Releases (`v*.*.*`) so downstream
workspaces like `BDtcg` and `Tinto` do **not** need Rust or a 50–65s OXC build:

- **Linux / macOS:** `./scripts/fetch-native.sh v0.2.1`
- **Windows:** `.\scripts\fetch-native.ps1 -Tag v0.2.1`

Each archive bundles both `boxc_native` (`oxc = "=0.153.0"`) and `bquickjs_shim` (QuickJS-NG
`v0.18.0` + `bquickjs_shim.h`). `bjs` itself is 100% pure Blood (`caps: []`).

## Target matrix (desktop, mobile, and web)

| Target | `bjs` | `bquickjs` (QuickJS-NG) | `boxc` (OXC) | Notes |
| --- | --- | --- | --- | --- |
| `linux-x86_64` | Pure Blood | `.so` / `.a` / `c_sources` | `.so` / `.a` | Verified in CI (`ubuntu-24.04`) |
| `macos-arm64` | Pure Blood | `.dylib` / `.a` / `c_sources` | `.dylib` / `.a` | Verified in CI (`macos-15`) |
| `windows-x86_64` | Pure Blood | Static `.lib` (`/MD`) / `.dll` | Static `.lib` / `.dll` | Links static `bquickjs_shim.lib` and `boxc_native.lib` (`ntdll`, `userenv`, `ws2_32`, `bcrypt`); zero runtime `.dll` `PATH` requirement |
| `ios-arm64` / `ios-sim-arm64` | Pure Blood | `.a` staticlib | `.a` staticlib | Interpreter-only (App Store safe); Blood emits `--emit staticlib --target ios-arm64` |
| `android-arm64` | Pure Blood | `.so` (NDK, `malloc_usable_size`) | `.so` (NDK `cdylib`) | Ship in `jniLibs/arm64-v8a/` (Blood `staticlib` does not target Android) |
| **Web (`wasm32-unknown-unknown`)** | Pure Blood | **Not needed** (use host JS) | **Not needed** or opt-in Wasm | Browser already ships a native JIT JS engine; add a thin `bjs_web` host-import layer (`--allow-undefined`) rather than running QuickJS or POSIX `pthread` inside Wasm |

## Zero-Rust path for `nsh` and `Tinto`

- `bjs`, `BDtcg/bdtcg`, and `BDtcg/bdtcg_gen` already contain **0% Rust and 0% C**.
- `bquickjs` contains **0% Rust** (pure C + Clang).
- `boxc` is the **only** Rust dependency — isolated behind pure `service bjs.TsCompiler` and
  distributed as prebuilt `.so`/`.dylib`/`.dll`/`.a` binaries so downstream builds never install
  or compile Rust. Over time, a pure-Blood `bjs_ts` layer (and `bjs_web` on browsers) can replace
  even `boxc` with zero changes to consumers.

## Dynamic library path for `boxc_native`

On Linux and macOS, Blood's native test runner executes temporary cohort binaries outside
`boxc/native/target/release`, so pass the `cdylib` directory to the OS dynamic loader at test runtime:

- **Linux:** `LD_LIBRARY_PATH="${PWD}/boxc/native/target/release"`
- **macOS:** `DYLD_LIBRARY_PATH="${PWD}/boxc/native/target/release"`
- **Windows:** Not required — `bquickjs` and `boxc` link static `.lib` archives (`bquickjs_shim.lib`, `boxc_native.lib` + `ntdll`/`userenv`/`ws2_32`/`bcrypt`) with zero runtime `.dll` `PATH` dependency.
