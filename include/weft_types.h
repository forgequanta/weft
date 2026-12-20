#ifndef WEFT_TYPES_H
#define WEFT_TYPES_H

#include <stddef.h>
#include <stdint.h>

/* Version of the public weft_config / engine weft_engine_config layouts.
 * Configurations passed explicitly to weft_load()/weft_engine_init() must
 * carry struct_size == sizeof(their struct) and abi_version == WEFT_ABI_VERSION.
 * weft_load(NULL) fills these defaults automatically. */
#define WEFT_ABI_VERSION 1u

#if defined(__GNUC__) || defined(__clang__)
#define WEFT_API __attribute__((visibility("default")))
#else
#define WEFT_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

typedef struct weft_ctx weft_ctx;
typedef struct weft_engine weft_engine;

typedef enum {
    WEFT_OK = 0,
    WEFT_ERR_INVALID = -1,
    WEFT_ERR_NOMEM = -2,
    WEFT_ERR_NOT_FOUND = -3,
    WEFT_ERR_UNSUPPORTED = -4,
    WEFT_ERR_BUSY = -5,
    WEFT_ERR_NOT_INIT = -6,
    WEFT_ERR_IO = -7,
    WEFT_ERR_SIGNATURE = -8,
    WEFT_ERR_CONFLICT = -9
} weft_status;

typedef enum {
    WEFT_EXIT_LINUX = 0,        /* 默认，Linux 语义 */
    WEFT_EXIT_PARK = 1,         /* 调试：挂起调用线程 */
    WEFT_EXIT_RETURN_ERROR = 2  /* 调试：记录错误并返回 */
} weft_exit_policy;

typedef enum {
    WEFT_VAARGS_NONE = 0,
    WEFT_VAARGS_NULL_TERMINATED = 1
} weft_vaargs_policy;

/* Return values for weft_handle_signal / weft_engine_handle_signal. */
#define WEFT_SIGNAL_HANDLED    0  /* engine handled the signal */
#define WEFT_SIGNAL_UNHANDLED  1  /* caller must forward to host/original handler */
#define WEFT_SIGNAL_INVALID  (-1) /* invalid arguments / no active context */

typedef struct weft_config {
    const char   *library_paths;        /* NULL/空使用默认路径 */
    int           dynarec;              /* 0=解释器, 1=dynarec, -1=默认 */
    int           trace;                /* 0/1 */
    const char   *log_path;             /* NULL=stderr/无文件 */
    weft_exit_policy exit_policy;       /* 默认 WEFT_EXIT_LINUX */
    int           host_dispatch_signal; /* 0/1 */
    size_t        guest_stack_size;     /* 0=默认(32MB) */
    size_t        struct_size;          /* 必须为 sizeof(weft_config) */
    uint32_t      abi_version;          /* 必须为 WEFT_ABI_VERSION */
} weft_config;

#ifdef __cplusplus
}
#endif

#endif /* WEFT_TYPES_H */
