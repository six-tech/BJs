#ifndef BQUICKJS_SHIM_H
#define BQUICKJS_SHIM_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Status codes returned by bqs_eval_* functions. */
#define BQS_STATUS_OK            0
#define BQS_STATUS_NEED_DISPATCH 1
#define BQS_STATUS_ERR           2

/* Diagnostic kind ordinals matching bjs.JsDiagnosticKind declaration order. */
#define BQS_DIAG_SYNTAX          0
#define BQS_DIAG_SEMANTIC        1
#define BQS_DIAG_TYPE_STRIP      2
#define BQS_DIAG_REGEX           3
#define BQS_DIAG_FUEL_EXHAUSTED  4
#define BQS_DIAG_MEMORY_LIMIT    5
#define BQS_DIAG_STACK_OVERFLOW  6
#define BQS_DIAG_RUNTIME_THROW   7
#define BQS_DIAG_CYCLIC_IMPORT   8
#define BQS_DIAG_MISSING_MODULE  9
#define BQS_DIAG_CAP_DENIED      10
#define BQS_DIAG_HOST_ERROR      11

#ifdef _WIN32
  #ifdef BQS_BUILD_DLL
    #define BQS_EXPORT __declspec(dllexport)
  #else
    #define BQS_EXPORT
  #endif
#elif defined(__GNUC__) || defined(__clang__)
  #define BQS_EXPORT __attribute__((visibility("default")))
#else
  #define BQS_EXPORT
#endif

/* Lifecycle */
BQS_EXPORT uint64_t bqs_create(
    uint64_t memory_limit,
    uint64_t stack_limit,
    uint64_t step_budget,
    uint64_t max_result_nodes,
    int32_t harden,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind);

BQS_EXPORT void bqs_destroy(uint64_t handle);

/* Module registration */
BQS_EXPORT int32_t bqs_register_module(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *code,
    size_t code_len,
    int32_t is_ts,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind);

BQS_EXPORT int32_t bqs_register_native_module(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *names_packed,
    size_t names_len,
    uint8_t *err_buf,
    size_t err_cap,
    size_t *out_err_len,
    int32_t *out_err_kind);

/* Evaluation trampoline (same-thread fiber on Windows, ping-pong pthread on POSIX). */
BQS_EXPORT int32_t bqs_eval_module_begin(
    uint64_t handle,
    const uint8_t *entry,
    size_t entry_len);

BQS_EXPORT int32_t bqs_eval_expr_begin(
    uint64_t handle,
    const uint8_t *spec,
    size_t spec_len,
    const uint8_t *src,
    size_t src_len,
    const uint8_t *args_json,
    size_t args_len);

BQS_EXPORT int32_t bqs_eval_resume(
    uint64_t handle,
    int32_t ok,
    const uint8_t *payload,
    size_t payload_len);

/* Result extraction */
BQS_EXPORT size_t bqs_result_len(uint64_t handle);
BQS_EXPORT size_t bqs_result_copy(uint64_t handle, uint8_t *dst, size_t cap);

/* Pending native dispatch request extraction: field 0=module, 1=export, 2=args_json. */
BQS_EXPORT size_t bqs_req_len(uint64_t handle, int32_t field);
BQS_EXPORT size_t bqs_req_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap);

/* Structured diagnostic extraction: field 0=message, 1=specifier, 2=stack. */
BQS_EXPORT int32_t bqs_diag_meta(
    uint64_t handle,
    int32_t *out_kind,
    int32_t *out_has_line,
    uint32_t *out_line,
    int32_t *out_has_col,
    uint32_t *out_col);

BQS_EXPORT size_t bqs_diag_len(uint64_t handle, int32_t field);
BQS_EXPORT size_t bqs_diag_copy(uint64_t handle, int32_t field, uint8_t *dst, size_t cap);

#ifdef __cplusplus
}
#endif

#endif /* BQUICKJS_SHIM_H */
