#ifndef BQUICKJS_OPS_H
#define BQUICKJS_OPS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vendor/quickjs.h"

struct BqsAppVm;

typedef struct BqsOpWriter BqsOpWriter;

/* Helpers provided by bquickjs_tier2.c */
BqsOpWriter *bqs_app_vm_ops(struct BqsAppVm *vm);
void bqs_app_vm_set_ops(struct BqsAppVm *vm, BqsOpWriter *ops);
JSValue bqs_app_dispatch_packed_ops_raw(
    struct BqsAppVm *vm,
    JSContext *ctx,
    const uint8_t *data,
    size_t len);

/* Install `globalThis.__bjs_ops` native C23 zero-JSON binary op writer. */
bool bqs_ops_install(struct BqsAppVm *vm, JSRuntime *rt, JSContext *ctx);

/* Free writer buffer & cached atoms during VM teardown. */
void bqs_ops_free(BqsOpWriter *ops, JSRuntime *rt);

/* Fast C-to-C writers used by `bquickjs_rx.c` native `bindClass`/`bindStyle`. */
bool bqs_ops_write_class_c(BqsOpWriter *ops, JSContext *ctx, uint32_t id, JSValueConst cls_val);
int64_t bqs_ops_write_style_c(BqsOpWriter *ops, JSContext *ctx, uint32_t id, JSValueConst style_val, int64_t prev_hash);

#endif /* BQUICKJS_OPS_H */
