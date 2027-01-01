#ifndef BQUICKJS_RX_H
#define BQUICKJS_RX_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "vendor/quickjs.h"

struct BqsAppVm;

typedef struct BqsRxGraph BqsRxGraph;

/* Lookup helper provided by bquickjs_tier2.c (runtime -> BqsAppVm*). */
struct BqsAppVm *bqs_app_vm_of_runtime(JSRuntime *rt);
BqsRxGraph *bqs_app_vm_rx(struct BqsAppVm *vm);

/* Install native Solid 1.9 reactive classes (Signal, SignalSetter, Memo, Resource)
 * and `globalThis.__bjs_rx` on `vm->ctx`. Returns true on success. */
bool bqs_rx_install(struct BqsAppVm *vm, JSRuntime *rt, JSContext *ctx);

/* Free every JSValue and heap allocation held by the reactive graph during VM teardown
 * (must be called AFTER unregistering rt from STATES and BEFORE JS_FreeContext). */
void bqs_rx_free_all(BqsRxGraph *rx, JSRuntime *rt);

/* Fast C-to-C helpers for `bquickjs_ops.c` (zero JS->C trampoline overhead). */
void bqs_rx_track_node_c(BqsRxGraph *rx, JSContext *ctx, JSValueConst node);
bool bqs_rx_is_busy_c(BqsRxGraph *rx);

#endif /* BQUICKJS_RX_H */
