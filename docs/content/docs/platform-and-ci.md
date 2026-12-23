---
title: Platform support and CI
description: Running BJs on Linux, macOS, and Windows including dynamic loader path setup for boxc_native.
group: Reference
order: 60
---

## Matrix

`.github/workflows/ci.yml` verifies all three packages (`bjs`, `bquickjs`, `boxc`) on `ubuntu-24.04`
and `macos-15` with Clang 16+, Rust stable, and Blood `0.0.19` (`check`, `lint`,
`test --release --all-reaching`, and a zero-`unsafe` scan over all `.blood` files).

## Dynamic library path for `boxc_native`

Because Blood's native test runner executes temporary cohort binaries outside
`boxc/native/target/release`, pass the `cdylib` directory to the OS dynamic loader at test runtime:

- **Linux:** `LD_LIBRARY_PATH="${PWD}/boxc/native/target/release"`
- **macOS:** `DYLD_LIBRARY_PATH="${PWD}/boxc/native/target/release"`
- **Windows:** prepend `boxc\native\target\release` to `PATH`
