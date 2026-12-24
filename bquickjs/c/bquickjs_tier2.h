#ifndef BQUICKJS_TIER2_H
#define BQUICKJS_TIER2_H

#include <stddef.h>
#include <stdint.h>

#include "bquickjs_shim.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes returned by Tier 2 trampoline and utility functions. */
#define BQS_APP_STATUS_OK            0
#define BQS_APP_STATUS_NEED_DISPATCH 1
#define BQS_APP_STATUS_ERR           2
#define BQS_APP_STATUS_BUDGET_HIT    3
#define BQS_APP_STATUS_UNCAUGHT_JOB  4
#define BQS_APP_STATUS_NEED_GROW     5

/* Feature flag bits passed to bqs_app_create. */
#define BQS_APP_FLAG_HARDEN        (1u << 0)
#define BQS_APP_FLAG_PROMISES      (1u << 1)
#define BQS_APP_FLAG_DATE          (1u << 2)
#define BQS_APP_FLAG_PROXY         (1u << 3)
#define BQS_APP_FLAG_BIGINT        (1u << 4)
#define BQS_APP_FLAG_WEAKREF       (1u << 5)
#define BQS_APP_FLAG_DOM_EXCEPTION (1u << 6)
#define BQS_APP_FLAG_ATOB          (1u << 7)

/* Immortal JsValId handles (never freed, no slot allocation). */
#define BQS_APP_VAL_UNDEFINED 0ULL
#define BQS_APP_VAL_NULL      1ULL
#define BQS_APP_VAL_FALSE     2ULL
#define BQS_APP_VAL_TRUE      3ULL

/* JsValTag ordinals matching bjs.JsValTag declaration order. */
#define BQS_APP_TAG_UNDEFINED     0
#define BQS_APP_TAG_NULL          1
#define BQS_APP_TAG_BOOL          2
#define BQS_APP_TAG_INT32         3
#define BQS_APP_TAG_FLOAT64       4
#define BQS_APP_TAG_STRING        5
#define BQS_APP_TAG_SYMBOL        6
#define BQS_APP_TAG_BIGINT        7
#define BQS_APP_TAG_OBJECT        8
#define BQS_APP_TAG_FUNCTION      9
#define BQS_APP_TAG_ARRAY_BUFFER  10
#define BQS_APP_TAG_TYPED_ARRAY   11
#define BQS_APP_TAG_NATIVE_OBJECT 12
#define BQS_APP_TAG_OTHER         13

/* HostCallKind ordinals matching bjs.HostCallKind declaration order. */
#define BQS_APP_CALL_CONSTRUCT      0
#define BQS_APP_CALL_METHOD         1
#define BQS_APP_CALL_GETTER         2
#define BQS_APP_CALL_SETTER         3
#define BQS_APP_CALL_CALL           4
#define BQS_APP_CALL_MODULE_RESOLVE 5
#define BQS_APP_CALL_PACKED_OP      6

/* HostCallResult reply kinds passed to bqs_app_resume. */
#define BQS_APP_REPLY_VALUE       0
#define BQS_APP_REPLY_CONSTRUCTED 1
#define BQS_APP_REPLY_BYTES       2
#define BQS_APP_REPLY_THROW       3

/* BytecodeStrip ordinals matching bjs.BytecodeStrip declaration order. */
#define BQS_APP_STRIP_NOTHING 0
#define BQS_APP_STRIP_SOURCE  1
#define BQS_APP_STRIP_ALL     2

/* ChunkPayloadKind ordinals matching bjs.ChunkPayloadKind declaration order. */
#define BQS_APP_CHUNK_SOURCE   0
#define BQS_APP_CHUNK_BYTECODE 1

/* Lifecycle & runtime controls */
BQS_EXPORT uint64_t bqs_app_create(
    uint64_t memory_limit,
    uint64_t stack_limit,
    uint64_t call_budget_ms,
    uint32_t flags,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind);

BQS_EXPORT void bqs_app_destroy(uint64_t handle);
BQS_EXPORT void bqs_app_stop(uint64_t handle);
BQS_EXPORT int32_t bqs_app_is_oom(uint64_t handle);
BQS_EXPORT int32_t bqs_app_is_finalizing(uint64_t handle);
BQS_EXPORT void bqs_app_set_call_budget_ms(uint64_t handle, uint64_t budget_ms);
BQS_EXPORT void bqs_app_run_gc(uint64_t handle);

/* Microtasks & unhandled rejections */
BQS_EXPORT int32_t bqs_app_drain_microtasks_begin(uint64_t handle, uint32_t max_jobs);
BQS_EXPORT size_t bqs_app_drain_rejections_begin(uint64_t handle);

/* Native classes, weak wrapper identity, GC edges & finalization queue */
BQS_EXPORT int32_t bqs_app_register_class(
    uint64_t handle,
    const uint8_t *desc_bytes,
    size_t desc_len,
    uint32_t *out_class_id);

BQS_EXPORT int32_t bqs_app_new_native_object(
    uint64_t handle,
    uint32_t class_id,
    uint64_t host_id,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_wrap_or_get_native_object(
    uint64_t handle,
    uint32_t class_id,
    uint64_t host_id,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_get_native_host_id(
    uint64_t handle,
    uint64_t val_id,
    uint32_t class_id,
    uint64_t *out_host_id);

BQS_EXPORT int32_t bqs_app_set_gc_refs(
    uint64_t handle,
    uint64_t host_id,
    const uint8_t *children_le,
    size_t children_bytes_len);

BQS_EXPORT size_t bqs_app_drain_finalized_begin(uint64_t handle);

/* Fast value & property operations */
BQS_EXPORT int32_t bqs_app_dup_val(uint64_t handle, uint64_t val_id, uint64_t *out_val_id);
BQS_EXPORT void bqs_app_free_val(uint64_t handle, uint64_t val_id);
BQS_EXPORT int32_t bqs_app_val_tag(uint64_t handle, uint64_t val_id);
BQS_EXPORT int32_t bqs_app_same_value(uint64_t handle, uint64_t a_id, uint64_t b_id);

BQS_EXPORT uint64_t bqs_app_new_i32(uint64_t handle, int32_t value);
BQS_EXPORT uint64_t bqs_app_new_f64(uint64_t handle, double value);
BQS_EXPORT int32_t bqs_app_new_str(
    uint64_t handle,
    const uint8_t *utf8,
    size_t utf8_len,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_as_bool(uint64_t handle, uint64_t val_id, int32_t *out_val);
BQS_EXPORT int32_t bqs_app_as_i32(uint64_t handle, uint64_t val_id, int32_t *out_val);
BQS_EXPORT int32_t bqs_app_as_f64(uint64_t handle, uint64_t val_id, double *out_val);
BQS_EXPORT int32_t bqs_app_as_str_begin(
    uint64_t handle,
    uint64_t val_id,
    int32_t *out_is_str,
    size_t *out_len);

BQS_EXPORT int32_t bqs_app_get_prop(
    uint64_t handle,
    uint64_t obj_id,
    const uint8_t *key,
    size_t key_len,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_set_prop(
    uint64_t handle,
    uint64_t obj_id,
    const uint8_t *key,
    size_t key_len,
    uint64_t val_id);

/* Script, module & function execution over the coroutine trampoline */
BQS_EXPORT int32_t bqs_app_eval_script_begin(
    uint64_t handle,
    const uint8_t *filename,
    size_t filename_len,
    const uint8_t *source,
    size_t source_len);

BQS_EXPORT int32_t bqs_app_eval_module_begin(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len,
    const uint8_t *source,
    size_t source_len);

BQS_EXPORT int32_t bqs_app_call_fn_begin(
    uint64_t handle,
    uint64_t callee_id,
    uint64_t receiver_id,
    const uint8_t *args_le,
    size_t args_bytes_len);

/* Zero-copy binary & packed op-buffer interop */
BQS_EXPORT int32_t bqs_app_byte_length(uint64_t handle, uint64_t val_id, uint64_t *out_len);
BQS_EXPORT int32_t bqs_app_copy_bytes(
    uint64_t handle,
    uint64_t val_id,
    uint8_t *dst,
    size_t dst_cap,
    uint64_t *out_copied);

BQS_EXPORT int32_t bqs_app_new_uint8_array(
    uint64_t handle,
    const uint8_t *data,
    size_t data_len,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_new_array_buffer(
    uint64_t handle,
    const uint8_t *data,
    size_t data_len,
    uint64_t *out_val_id);

BQS_EXPORT int32_t bqs_app_submit_packed_ops_begin(
    uint64_t handle,
    const uint8_t *ops,
    size_t ops_len);

/* Bytecode precompilation, chunks & HMR module cache invalidation */
BQS_EXPORT size_t bqs_app_bytecode_version(uint8_t *dst, size_t cap);

BQS_EXPORT int32_t bqs_app_compile_bytecode(
    const uint8_t *source,
    size_t source_len,
    const uint8_t *filename,
    size_t filename_len,
    int32_t strip,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind);

BQS_EXPORT int32_t bqs_app_eval_bytecode_begin(
    uint64_t handle,
    const uint8_t *bytes,
    size_t bytes_len);

BQS_EXPORT int32_t bqs_app_load_chunk_begin(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len,
    const uint8_t *payload,
    size_t payload_len,
    int32_t kind);

BQS_EXPORT void bqs_app_invalidate_module_cache(
    uint64_t handle,
    const uint8_t *specifier,
    size_t specifier_len);

/* Trampoline dispatch request / resume / output / diagnostic helpers */
BQS_EXPORT int32_t bqs_app_resume(
    uint64_t handle,
    int32_t reply_kind,
    uint64_t val_or_host_id,
    int32_t diag_kind,
    const uint8_t *payload,
    size_t payload_len);

BQS_EXPORT uint64_t bqs_app_result_val(uint64_t handle);
BQS_EXPORT size_t bqs_app_out_len(uint64_t handle);
BQS_EXPORT size_t bqs_app_out_copy(uint64_t handle, uint8_t *dst, size_t cap);

BQS_EXPORT int32_t bqs_app_req_meta(
    uint64_t handle,
    int32_t *out_kind,
    uint32_t *out_class_id,
    uint64_t *out_host_id,
    uint32_t *out_member_id,
    uint64_t *out_receiver,
    uint32_t *out_argc,
    size_t *out_name_len,
    size_t *out_payload_len);

BQS_EXPORT uint64_t bqs_app_req_arg(uint64_t handle, uint32_t idx);
BQS_EXPORT size_t bqs_app_req_copy_name(uint64_t handle, uint8_t *dst, size_t cap);
BQS_EXPORT size_t bqs_app_req_copy_payload(uint64_t handle, uint8_t *dst, size_t cap);

BQS_EXPORT int32_t bqs_app_diag_meta(
    uint64_t handle,
    int32_t *out_kind,
    int32_t *out_has_line,
    uint32_t *out_line,
    int32_t *out_has_col,
    uint32_t *out_col);

BQS_EXPORT size_t bqs_app_diag_len(uint64_t handle, int32_t field);
BQS_EXPORT size_t bqs_app_diag_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BQUICKJS_TIER2_H */
