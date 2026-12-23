# Vendored QuickJS-NG Core

- **Upstream project:** [quickjs-ng/quickjs](https://github.com/quickjs-ng/quickjs)
- **Version / baseline commit:** `v0.18.0` (`d7215b0`) — clean core baseline extracted from `quickjs-jit-sys` `0.15.1` (without JIT patches).
- **License:** MIT (`LICENSE` in this directory).
- **Excluded OS I/O:** `quickjs-libc.c`, `quickjs-libc.h`, `api-test.c`, and all WASI/JIT files are intentionally omitted.
- **Local patch applied:** 1-line interrupt double-free fix in `js_array_find` (`val = JS_UNDEFINED;` immediately after `JS_FreeValue(ctx, val);`, matching upstream `quickjs-jit-sys` patch `0035-array-find-interrupt.patch`).

## Vendored Files (20)

- Sources: `dtoa.c`, `libregexp.c`, `libunicode.c`, `quickjs.c`
- Headers: `builtin-array-fromasync.h`, `builtin-iterator-zip-keyed.h`, `builtin-iterator-zip.h`, `cutils.h`, `dtoa.h`, `libregexp-opcode.h`, `libregexp.h`, `libunicode-table.h`, `libunicode.h`, `list.h`, `quickjs-atom.h`, `quickjs-c-atomics.h`, `quickjs-opcode.h`, `quickjs.h`
- Metadata: `LICENSE`, `README.md`
