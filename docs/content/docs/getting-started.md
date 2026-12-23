---
title: Getting started
description: Build the boxc_native cdylib and run the bjs, bquickjs, and boxc Blood test suites.
group: Start
order: 10
---

## Prerequisites

- **Blood `0.0.19`**
- **Clang 16+** (compiles `bquickjs` `c_sources` directly with `-O3`, zero CMake)
- **Rust stable** (builds `boxc/native` `cdylib` pinning `oxc = "=0.153.0"`)

## Build `boxc_native`

```bash
cargo build --release --manifest-path boxc/native/Cargo.toml
```

This emits `libboxc_native.so` (Linux), `libboxc_native.dylib` (macOS), or
`boxc_native.dll` + `boxc_native.dll.lib` (Windows) under `boxc/native/target/release/`.

## Set dynamic library path

- **Linux:** `export LD_LIBRARY_PATH="${PWD}/boxc/native/target/release${LD_LIBRARY_PATH:+:${LD_LIBRARY_PATH}}"`
- **macOS:** `export DYLD_LIBRARY_PATH="${PWD}/boxc/native/target/release${DYLD_LIBRARY_PATH:+:${DYLD_LIBRARY_PATH}}"`
- **Windows PowerShell:** `$env:PATH = "boxc\native\target\release;$env:PATH"`

## Verify all packages

```bash
blood check bjs bquickjs boxc
blood lint bjs bquickjs boxc
blood test --release --all-reaching bjs
blood test --release --all-reaching bquickjs
blood test --release --all-reaching boxc
```
