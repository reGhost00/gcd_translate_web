#pragma once
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>

#pragma region platform_specific
#ifdef _WIN32
wchar_t* p_utf8_to_utf16(const char* utf8, uint32_t* len);
char* p_utf16_to_utf8(const wchar_t* utf16, uint32_t* len);
#else
#define p_utf8_to_utf16(str, len) NULL
#define p_utf16_to_utf8(str, len) NULL
#endif
#pragma endregion // platform_specific
#pragma region alloc
#ifdef P_DEBUG
void* p_malloc(size_t size);
void* p_malloc0(size_t size);
void* p_realloc(void* p, size_t size);
char* p_strdup(const char* str);
char* p_strndup(const char* str, size_t len);
void p_free(void* p);
#else   // P_DEBUG
#include <mimalloc.h>
#define p_malloc(size) mi_malloc(size)
#define p_malloc0(size) mi_zalloc(size)
#define p_realloc(p, size) mi_realloc(p, size)
#define p_strdup(str) mi_strdup(str)
#define p_strndup(str, n) mi_strndup(str, u)
#define p_free(p) mi_free(p)
#endif  // P_DEBUG
#pragma endregion // alloc
#define p_new(type) ((type*)p_malloc(sizeof(type)))
#define p_new0(type) ((type*)p_malloc0(sizeof(type)))
#define p_newn(type, n) ((type*)p_malloc((n) * sizeof(type)))
#define p_newn0(type, n) ((type*)p_malloc0((n) * sizeof(type)))
#pragma region log
typedef enum _log_level {
    E_LOG_LEVEL_CRITICAL,
    E_LOG_LEVEL_ERROR,
    E_LOG_LEVEL_WARNING,
    E_LOG_LEVEL_INFO,
    E_LOG_LEVEL_DEBUG,
    E_LOG_LEVEL_CNT
} log_level_e;

#ifdef P_DEBUG
#define p_critical(message, ...) p_log(E_LOG_LEVEL_CRITICAL, message, ##__VA_ARGS__)
#define p_error(message, ...) p_log(E_LOG_LEVEL_ERROR, message, ##__VA_ARGS__)
#define p_warning(message, ...) p_log(E_LOG_LEVEL_WARNING, message, ##__VA_ARGS__)
#define p_info(message, ...) p_log(E_LOG_LEVEL_INFO, message, ##__VA_ARGS__)
#define p_debug(message, ...) p_log(E_LOG_LEVEL_DEBUG, message, ##__VA_ARGS__)
#define p_return_if_fail(expr)                      \
    do {                                              \
        if (!(expr)) {                                \
            p_warning("%s: %s\n", __func__, #expr); \
            return;                                   \
        }                                             \
    } while (0)

#define p_return_if_true(expr)                      \
    do {                                              \
        if (expr) {                                   \
            p_warning("%s: %s\n", __func__, #expr); \
            return;                                   \
        }                                             \
    } while (0)

#define p_return_val_if_fail(expr, val)             \
    do {                                              \
        if (!(expr)) {                                \
            p_warning("%s: %s\n", __func__, #expr); \
            return (val);                             \
        }                                             \
    } while (0)

#define p_return_val_if_true(expr, val)             \
    do {                                              \
        if (expr) {                                   \
            p_warning("%s: %s\n", __func__, #expr); \
            return (val);                             \
        }                                             \
    } while (0)
#define p_print_func() p_debug("%s", __func__)

#else
#define p_critical(message, ...) p_log(MAC_LOG_LEVEL_CRITICAL, message, ##__VA_ARGS__)
#define p_error(message, ...) p_log(MAC_LOG_LEVEL_ERROR, message, ##__VA_ARGS__)
#define p_warning(message, ...) p_log(MAC_LOG_LEVEL_WARNING, message, ##__VA_ARGS__)
#define p_info(message, ...)
#define p_debug(message, ...)
#define p_return_if_fail(expr)
#define p_return_if_true(expr)
#define p_return_val_if_fail(expr, val)
#define p_return_val_if_true(expr, val)
#define p_print_func()
#endif
void p_log(log_level_e level, const char* format, ...);
#pragma endregion // log
#pragma region orchestrator

typedef void (*pfn_notify)(void*);

typedef enum _p_orchestrator_state {
    E_ORCH_STATE_NONE,
    E_ORCH_STATE_READY,
    E_ORCH_STATE_BUSY,
    E_ORCH_STATE_DONE,
    E_ORCH_STATE_CNT
} p_orchestrator_state_e;

typedef struct _p_orchestrator_job {
    struct _p_orchestrator_job* next;
    pfn_notify func, abort;
    void* usd;
    _Atomic(p_orchestrator_state_e) state;
} p_orchestrator_job_t;

typedef struct _p_orchestrator p_orchestrator_t;

//
// create a new orchestrator with @cnt worker threads
// 0 means hardware concurrency
p_orchestrator_t* p_orchestrator_new(uint32_t cnt);
void p_orchestrator_free(p_orchestrator_t* orch);
void p_orchestrator_push(p_orchestrator_t* orch, pfn_notify func, pfn_notify abort, void* usd);

#pragma endregion // orchestrator
#pragma region misc
#define P_LIKELY(expr)   __builtin_expect(!!(expr), 1)
#define P_UNLIKELY(expr) __builtin_expect(!!(expr), 0)

uint32_t p_clampu(uint32_t val, uint32_t min, uint32_t max);
int32_t p_clampi(int32_t val, int32_t min, int32_t max);
float p_clampf(float val, float min, float max);

uint32_t p_maxu(uint32_t a, uint32_t b);
int32_t p_maxi(int32_t a, int32_t b);
float p_maxf(float a, float b);

uint32_t p_minu(uint32_t a, uint32_t b);
int32_t p_mini(int32_t a, int32_t b);
float p_minf(float a, float b);
#pragma endregion // misc
