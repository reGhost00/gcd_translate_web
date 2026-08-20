#include <fileapi.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>
#include "cter.h"
#include "misc.h"
#include "cmac.h"

#pragma region platform_specific
#ifdef _WIN32
#pragma region vfs
#include <windows.h>

static int64_t mac_vfs_source_read(uint8_t* buff, uint64_t bytes, void* usd) {
    mac_vfs_source_t* src = usd;
    HANDLE hwnd;
    DWORD got = 0;
    if (!src || !buff || src->hwnd == INVALID_HANDLE_VALUE)
        return -1;
    if (!bytes)
        return 0;
    if (bytes > 0xffffffffu)
        bytes = 0xffffffffu;
    hwnd = (HANDLE)src->hwnd;
    if (!ReadFile(hwnd, buff, (DWORD)bytes, &got, NULL))
        return -1;
    return (int64_t)got;
}

//  返回移动之前的位置
static int64_t mac_vfs_source_seek(uint64_t offset, mac_file_seek_e whence, void* usd) {
    mac_vfs_source_t* src = usd;
    LARGE_INTEGER prev, move = {0};
    SetFilePointerEx((HANDLE)src->hwnd, move, &prev, FILE_CURRENT);
    
    DWORD method = FILE_BEGIN;
    if (!src || src->hwnd == INVALID_HANDLE_VALUE)
        return -1;
    if (MAC_FILE_SEEK_CUR == whence)
        method = FILE_CURRENT;
    else if (MAC_FILE_SEEK_END == whence)
        method = FILE_END;
    move.QuadPart = (LONGLONG)offset;
    if (!SetFilePointerEx((HANDLE)src->hwnd, move, NULL, method))
        return -1;
    return prev.QuadPart;
}

static int64_t mac_vfs_source_query(void* usd) {
    mac_vfs_source_t* src = usd;
    LARGE_INTEGER sz;
    if (!src || src->hwnd == INVALID_HANDLE_VALUE)
        return -1;
    if (!GetFileSizeEx((HANDLE)src->hwnd, &sz))
        return -1;
    return sz.QuadPart;
}

static void mac_vfs_source_close(void* usd) {
    mac_vfs_source_t* src = usd;
    if (!src || !src->hwnd || src->hwnd == INVALID_HANDLE_VALUE)
        return;
    CloseHandle((HANDLE)src->hwnd);
    src->hwnd = INVALID_HANDLE_VALUE;
}

void mac_vfs_source_destroy(mac_vfs_source_t* src) {
    if (MAC_UNLIKELY(!src)) return;
    mac_vfs_source_close(src);
    mac_free(src->wpath);
    memset(src, 0, sizeof(mac_vfs_source_t));
}

bool mac_vfs_source_init(mac_vfs_source_t* src, const char* path) {
    mac_return_val_if_fail(src && path, false);
    // memset(src, 0, sizeof(*src));
    src->wpath = misc_utf8_to_utf16(path, &src->wlen);
    if (MAC_UNLIKELY(!src->wpath)) return false;
    src->hwnd = CreateFileW(src->wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (MAC_LIKELY(INVALID_HANDLE_VALUE != src->hwnd)) {
        static const mac_data_source_t defs = {
            .read = mac_vfs_source_read,
            .seek = mac_vfs_source_seek,
            .query = mac_vfs_source_query,
            .close = mac_vfs_source_close
        };
        memcpy(&src->core, &defs, sizeof(mac_data_source_t));
        src->path = path;
        return true;
    }
    mac_free(src->wpath);
    src->wpath = NULL;
    return false;
}

bool mac_vfs_source_clone(mac_vfs_source_t* dst, const mac_vfs_source_t* src) {
    HANDLE hwnd;
    if (!dst || !src || !src->wpath)
        return false;
    hwnd = CreateFileW(src->wpath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, 0, NULL);
    if (MAC_LIKELY(INVALID_HANDLE_VALUE != hwnd)) {
        size_t wbytes = (size_t)src->wlen * sizeof(wchar_t);
        memcpy(dst, src, sizeof(mac_vfs_source_t));
        dst->wpath = mac_malloc(wbytes);
        if (MAC_UNLIKELY(!dst->wpath)) {
            CloseHandle(hwnd);
            return false;
        }
        memcpy(dst->wpath, src->wpath, wbytes);
        dst->hwnd = hwnd;
        return true;
    }
    return false;
}

#pragma endregion // vfs
wchar_t* misc_utf8_to_utf16(const char* utf8, uint32_t* len)
{
    if (!utf8)
        return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t* wstr = mac_malloc((size_t)n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wstr, n);
    if (len)
        *len = (uint32_t)n;
    return wstr;
}

char* misc_utf16_to_utf8(const wchar_t* utf16, uint32_t* len)
{
    if (!utf16)
        return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, utf16, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char* str = mac_malloc((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, utf16, -1, str, n, NULL, NULL);
    if (len)
        *len = (uint32_t)n;
    return str;
}
#else // _WIN32
#pragma region vfs
#include <fcntl.h>
#include <limits.h>
#include <unistd.h>

static int64_t mac_vfs_source_read(uint8_t* buff, uint64_t bytes, void* usd) {
    mac_vfs_source_t* src = usd;
    ssize_t got;
    size_t want;
    if (!src || !buff || src->fd < 0)
        return -1;
    if (!bytes)
        return 0;
    want = (bytes > (uint64_t)SSIZE_MAX) ? (size_t)SSIZE_MAX : (size_t)bytes;
    got = read(src->fd, buff, want);
    return (int64_t)got;
}

static int64_t mac_vfs_source_seek(uint64_t offset, mac_file_seek_e whence, void* usd) {
    mac_vfs_source_t* src = usd;
    int method = SEEK_SET;
    off_t out;
    if (!src || src->fd < 0)
        return -1;
    if (MAC_FILE_SEEK_CUR == whence)
        method = SEEK_CUR;
    else if (MAC_FILE_SEEK_END == whence)
        method = SEEK_END;
    out = lseek(src->fd, (off_t)offset, method);
    return (out < 0) ? -1 : (int64_t)out;
}

static int64_t mac_vfs_source_query(void* usd) {
    mac_vfs_source_t* src = usd;
    off_t cur, end;
    if (!src || src->fd < 0)
        return -1;
    cur = lseek(src->fd, 0, SEEK_CUR);
    if (cur < 0)
        return -1;
    end = lseek(src->fd, 0, SEEK_END);
    lseek(src->fd, cur, SEEK_SET);
    return (end < 0) ? -1 : (int64_t)end;
}

static void mac_vfs_source_close(void* usd) {
    mac_vfs_source_t* src = usd;
    if (!src || src->fd < 0)
        return;
    close(src->fd);
    src->fd = -1;
}

void mac_vfs_source_destroy(mac_vfs_source_t* src) {
    if (MAC_UNLIKELY(!src)) return;
    mac_vfs_source_close(src);
    memset(src, 0, sizeof(mac_vfs_source_t));
    src->fd = -1;
}

bool mac_vfs_source_init(mac_vfs_source_t* src, const char* path) {
    if (!src || !path) return false;
    memset(src, 0, sizeof(*src));
    src->path = path;
    src->fd = open(path, O_RDONLY);
    if (src->fd < 0)
        return false;
    {
        static const mac_data_source_t defs = {
            .read = mac_vfs_source_read,
            .seek = mac_vfs_source_seek,
            .query = mac_vfs_source_query,
            .close = mac_vfs_source_close
        };
        memcpy(&src->core, &defs, sizeof(mac_data_source_t));
    }
    return true;
}

bool mac_vfs_source_clone(mac_vfs_source_t* dst, const mac_vfs_source_t* src) {
    int fd;
    if (!dst || !src || !src->path)
        return false;
    fd = open(src->path, O_RDONLY);
    if (fd < 0)
        return false;
    memcpy(dst, src, sizeof(mac_vfs_source_t));
    dst->fd = fd;
    return true;
}
#pragma endregion // vfs
void pf_sleep_milliseconds(uint32_t ms) {
    struct timespec ts = {
        .tv_sec = (time_t)(ms / 1000u),
        .tv_nsec = (long)(ms % 1000u) * 1000000L
    };
    nanosleep(&ts, NULL);
}
#endif
#pragma endregion // platform_specific
#pragma region alloc
#ifdef MAC_DEBUG
#include "sc_map.h"
static struct sc_map_64 def_tracker_memory_table;
static atomic_uint_fast32_t def_tracker_memory_table_cnt = 0;
static pthread_mutex_t def_tracker_mtx;

static void* tracker_track_with_init(void* p, size_t size);
static typeof(&tracker_track_with_init) track_memory = tracker_track_with_init;

static void tracker_track_leak() {
    const uint32_t cnt = atomic_load_explicit(&def_tracker_memory_table_cnt, memory_order_relaxed);
    if (cnt) {
        uint64_t addr;
        size_t size, total = 0;
        sc_map_foreach(&def_tracker_memory_table, addr, size)
        {
            fprintf(stderr, "Memory leak: %p %zu bytes\n", (void*)addr, size);
            total += size;
            // note
            // 此处无法分辨 addr 是如果分配的，如果是对齐的内存，在 window 上此处可能会崩溃
            // 但是进入这里本身就是有内存泄漏，所以此处不处理
            free((void*)addr);
        }

        if (total)
            fprintf(stderr, "Memory leak: %d blocks %zu bytes\n", cnt, total);
    }
    sc_map_term_64(&def_tracker_memory_table);
}

static void* tracker_track(void* p, size_t size) {

    pthread_mutex_lock(&def_tracker_mtx);
    atomic_fetch_add_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);
    sc_map_put_64(&def_tracker_memory_table, (uint64_t)p, size);
    pthread_mutex_unlock(&def_tracker_mtx);
    return p;
}

static void* tracker_track_with_init(void* p, size_t size)
{
    pthread_mutexattr_t attr;
    pthread_mutexattr_init(&attr);
    pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&def_tracker_mtx, &attr);
    pthread_mutexattr_destroy(&attr);

    sc_map_init_64(&def_tracker_memory_table, 0, 0);
    atexit(tracker_track_leak);
    track_memory = tracker_track;
    return tracker_track(p, size);
}

static void def_free(void* ptr)
{
    if (MAC_UNLIKELY(!ptr)) return;
    pthread_mutex_lock(&def_tracker_mtx);
    sc_map_del_64(&def_tracker_memory_table, (uint64_t)ptr);
    if (sc_map_found(&def_tracker_memory_table))
        atomic_fetch_sub_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);
    free(ptr);
    pthread_mutex_unlock(&def_tracker_mtx);
}

static void* def_malloc_wrap(size_t size)
{
    return track_memory(malloc(size), size);
}

static void* def_realloc_wrap(void* ptr, size_t size)
{
    if (MAC_UNLIKELY(!ptr)) return track_memory(malloc(size), size);
    pthread_mutex_lock(&def_tracker_mtx);
    sc_map_del_64(&def_tracker_memory_table, (uint64_t)ptr);
    if (sc_map_found(&def_tracker_memory_table))
        atomic_fetch_sub_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);
    ptr = track_memory(realloc(ptr, size), size);
    pthread_mutex_unlock(&def_tracker_mtx);
    return ptr;
}

#ifdef _WIN32
#include <malloc.h>

static void def_aligned_free(void* ptr)
{
    if (MAC_UNLIKELY(!ptr)) return;
    pthread_mutex_lock(&def_tracker_mtx);
    sc_map_del_64(&def_tracker_memory_table, (uint64_t)ptr);
    if (sc_map_found(&def_tracker_memory_table))
        atomic_fetch_sub_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);
    _aligned_free(ptr);
    pthread_mutex_unlock(&def_tracker_mtx);
}

static void* def_align_malloc_wrap(size_t size, size_t align) {
    return track_memory(_aligned_malloc(size, align), size);
}
#else // _WIN32
#define def_aligned_free def_free

static void* def_align_malloc_wrap(size_t size, size_t align) {
    void* ptr = NULL;
    if (MAC_UNLIKELY(posix_memalign(&ptr, align, size)))
        return NULL;
    return track_memory(ptr, size);
}
#endif // _WIN32
#else // MAC_DEBUG
#ifdef _WIN32
#include <malloc.h>
#define def_free free
#define def_aligned_free _aligned_free
#define def_align_malloc_wrap _aligned_malloc
#else // _WIN32
#define def_free free
#define def_aligned_free free
static void* def_align_malloc_wrap(size_t size, size_t align)
{
    void* ptr = NULL;
    if (MAC_UNLIKELY(posix_memalign(&ptr, align, size)))
        return NULL;
    return ptr;
}
#endif // _WIN32
#define def_malloc_wrap malloc
#define def_realloc_wrap realloc
#endif // MAC_DEBUG
typedef enum _alloc_state : uint_fast32_t {
    E_ALLOC_STATE_NONE,
    E_ALLOC_STATE_INITED,
    E_ALLOC_STATE_CNT
} alloc_state_e;

static void* def_malloc(size_t size);
static void* def_realloc(void* ptr, size_t size);
static void* def_align_malloc(size_t size, size_t align);

static atomic_uint_fast32_t def_alloc_state = E_ALLOC_STATE_NONE; // alloc_state_e
mac_allocator_t def_alloc = { def_malloc, def_realloc, def_free, def_align_malloc, def_aligned_free };

static void* def_malloc(size_t size)
{
    alloc_state_e exp = E_ALLOC_STATE_NONE;
    if (atomic_compare_exchange_strong(&def_alloc_state, &exp, E_ALLOC_STATE_INITED)) {
        def_alloc.malloc = def_malloc_wrap;
        def_alloc.realloc = def_realloc_wrap;
        def_alloc.align_malloc = def_align_malloc_wrap;
        c_set_allocator((c_allocator_t*)&def_alloc);
        return def_malloc_wrap(size);
    }
    fprintf(stderr, "Allocator already initialized!\n");
    abort();
}

static void* def_realloc(void* ptr, size_t size)
{
    alloc_state_e exp = E_ALLOC_STATE_NONE;
    if (atomic_compare_exchange_strong(&def_alloc_state, &exp, E_ALLOC_STATE_INITED)) {
        def_alloc.malloc = def_malloc_wrap;
        def_alloc.realloc = def_realloc_wrap;
        def_alloc.align_malloc = def_align_malloc_wrap;
        c_set_allocator((c_allocator_t*)&def_alloc);
        return def_realloc_wrap(ptr, size);
    }
    fprintf(stderr, "Allocator already initialized!\n");
    abort();
}

static void* def_align_malloc(size_t size, size_t align)
{
    alloc_state_e exp = E_ALLOC_STATE_NONE;
    if (atomic_compare_exchange_strong(&def_alloc_state, &exp, E_ALLOC_STATE_INITED)) {
        def_alloc.malloc = def_malloc_wrap;
        def_alloc.realloc = def_realloc_wrap;
        def_alloc.align_malloc = def_align_malloc_wrap;
        c_set_allocator((c_allocator_t*)&def_alloc);
        return def_align_malloc_wrap(size, align);
    }
    fprintf(stderr, "Allocator already initialized!\n");
    abort();
}

bool MAC_API mac_misc_set_allocator(const mac_allocator_t* alloc)
{
    if (MAC_UNLIKELY(!(alloc && alloc->malloc && alloc->realloc && alloc->free)))
        return false;

    alloc_state_e exp = E_ALLOC_STATE_NONE;
    if (atomic_compare_exchange_strong(&def_alloc_state, &exp, E_ALLOC_STATE_INITED)) {
        memcpy(&def_alloc, alloc, sizeof(mac_allocator_t));
        return true;
    }
    return false;
}

void MAC_API mac_misc_free(void* ptr) { def_free(ptr); }
#pragma endregion // alloc
#pragma region log

static void misc_log_default_handler(mac_log_level_e level, const char* buffer, void* usd)
{
    (void)usd;
    if (MAC_LOG_LEVEL_WARNING == level) {
        fprintf(stderr, "\x1b[93;49m%s\x1b[0m", buffer);
        return;
    }
    if (MAC_LOG_LEVEL_INFO == level) {
        fprintf(stderr, "\x1b[96;49m%s\x1b[0m", buffer);
        return;
    }
    if (MAC_LOG_LEVEL_ERROR == level) {
        fprintf(stderr, "\x1b[91;49m%s\x1b[0m", buffer);
        return;
    }
    if (MAC_LOG_LEVEL_CRITICAL == level) {
        fprintf(stderr, "\x1b[1;41m%s\x1b[0;49m", buffer);
        abort();
    }

    fputs(buffer, stdout);
    fputc('\n', stdout);
}

static struct _mac_logger {
    pfn_mac_log_handle handler;
    void* usd;
} def_logger = { misc_log_default_handler, NULL };

void MAC_API mac_misc_set_log_handler(pfn_mac_log_handle ph, void* usd)
{
    mac_return_if_fail(ph);
    def_logger.handler = ph;
    def_logger.usd = usd;
}

void MAC_API mac_misc_log(mac_log_level_e level, const char* format, ...)
{
    static char buff[3131];
    va_list args;
    va_start(args, format);
    memset(buff, 0, sizeof(buff));
    vsnprintf(buff, sizeof(buff) - 1, format, args);
    def_logger.handler(level, buff, def_logger.usd);
    va_end(args);
}

void MAC_API mac_error_print_and_free(mac_error_t* err) {
    if (!err) return;
    def_logger.handler(MAC_LOG_LEVEL_ERROR, err->message, def_logger.usd);
    mac_error_free(err);
}


#pragma endregion // log
#pragma region error

void mac_error_init(mac_error_t** err, mac_error_domain_e domain, mac_error_code_e code, const char* message)
{
    #define cpy_msg(err, buff, str, msg) do {\
        if (msg && msg[0]) {\
            snprintf(buff, sizeof(buff), "%s: %s", str, msg);\
            memcpy(err->message, buff, sizeof(buff));\
            return;\
        }\
        snprintf(buff, sizeof(buff), "%s", str);\
        memcpy(err->message, buff, sizeof(buff));\
        return;\
    } while (0)
    if (!(err && code)) return;
    mac_error_t* e = *err;
    char buff[512];
    if (!e)
        e = mac_new0(mac_error_t);
    if (!e->message)
        e->message = mac_malloc(sizeof(buff));
    e->domain = domain;
    e->code = code;
    *err = e;
    if (MAC_ERROR_BAD_PARAMETER == code) {
        cpy_msg(e, buff, "Error: bad parameter", message);
    }
    if (MAC_ERROR_INVALID_INPUT_FILE == code) {
        cpy_msg(e, buff, "Error: invalid input file", message);
    }
    if (MAC_ERROR_DECODER_FRAME == code) {
        cpy_msg(e, buff, "Error: failed to decode frame", message);
    }
    if (MAC_ERROR_ENCODER_FRAME == code) {
        cpy_msg(e, buff, "Error: failed to encode frame", message);
    }
    if (MAC_ERROR_INSUFFICIENT_MEMORY == code) {
        cpy_msg(e, buff, "Error: insufficient memory", message);
    }
    if (MAC_ERROR_INVALID_OPERATION == code) {
        cpy_msg(e, buff, "Error: invalid operation", message);
    }
    if (MAC_ERROR_INVALID_INPUT_FILE == code) {
        cpy_msg(e, buff, "Error: invalid input file", message);
    }
    if (MAC_ERROR_UNSUPPORTED_INPUT_FILE == code) {
        cpy_msg(e, buff, "Error: unsupported input file", message);
    }
    if (MAC_ERROR_OPERATION_FAILED == code) {
        cpy_msg(e, buff, "Error: operation failed", message);
    }
    if (MAC_ERROR_TOO_MUCH_DATA == code) {
        cpy_msg(e, buff, "Error: too much data", message);
    }
    if (MAC_ERROR_NO_DATA == code) {
        cpy_msg(e, buff, "Error: no produced data", message);
    }
    if (MAC_NEED_MORE_DATA == code) {
        cpy_msg(e, buff, "Need more data", message);
    }
    if (MAC_NEED_MORE_SPACE == code) {
        cpy_msg(e, buff, "Need more space", message);
    }
    if (MAC_EOF == code) {
        cpy_msg(e, buff, "EOF", message);
    }
    cpy_msg(e, buff, "Error: unknown", message);
    #undef cpy_msg
}

void mac_error_propagate(mac_error_t** dst, mac_error_t* src)
{
    if (!dst) {
        mac_error_free(src);
        return;
    }
    if (*dst) 
        mac_error_free(*dst);
    *dst = src;
}

void MAC_API mac_error_free(mac_error_t* err)
{
    if (!err) return;
    if (err->message)
        mac_free(err->message);
    mac_free(err);
}

#pragma endregion // error

#pragma region misc_cancellable
/**
 * \name Thread-safe cancellation flag for long-running cmac operations.
 *
 * `mac_cancellable_t` is a small ref-counted flag the worker threads
 * poll between coarse work units (between APE frames, between
 * segment jobs, before issuing an IO call). One thread creates the
 * cancellable, hands a borrowed ref to the operation, and either:
 *
 *  - calls `mac_cancellable_cancel()` from any other thread (SIGINT
 *    handler, UI thread, watchdog) — safe, just sets an atomic flag;
 *  - calls `mac_cancellable_set_error_if_cancelled()` once the
 *    operation observes the flag and decides to bail out.
 *
 * The flag is sticky: once cancelled, it stays set until
 * `mac_cancellable_reset()` flips it back. Reusing a single
 * cancellable across two operations is fine — the second one will
 * see the cancelled state until reset. In concurrent scenarios
 * with multiple workers polling the same cancellable, prefer
 * allocating a fresh cancellable per operation rather than reset-
 * sharing, to avoid races with the previous operation's tail.
 *
 * Per-sample polling (e.g. inside `nn_compress`) is not supported:
 * the NN hot path has neither the room nor the semantic justification
 * for atomic checks. Cancel happens at frame/segment/IO boundaries.
 */
typedef struct _mac_cancellable {
    atomic_uint_least32_t ref;          /* 1..N */
    atomic_uint_least32_t cancelled;    /* 0 or 1 */
} mac_cancellable_t;

mac_cancellable_t* MAC_API mac_cancellable_new(void)
{
    mac_cancellable_t* c = (mac_cancellable_t*)mac_malloc(sizeof(*c));
    if (!c) return NULL;
    atomic_init(&c->ref, 1u);
    atomic_init(&c->cancelled, 0u);
    return c;
}

mac_cancellable_t* MAC_API mac_cancellable_ref(mac_cancellable_t* c)
{
    if (!c) return NULL;
    atomic_fetch_add_explicit(&c->ref, 1u, memory_order_relaxed);
    return c;
}

void MAC_API mac_cancellable_unref(mac_cancellable_t* c)
{
    if (!c) return;
    if (atomic_fetch_sub_explicit(&c->ref, 1u, memory_order_acq_rel) == 1u)
        mac_free(c);
}

void MAC_API mac_cancellable_free(mac_cancellable_t* c)
{
    mac_cancellable_unref(c);
}

void MAC_API mac_cancellable_cancel(mac_cancellable_t* c)
{
    if (!c) return;
    atomic_store_explicit(&c->cancelled, 1u, memory_order_release);
}

bool MAC_API mac_cancellable_is_cancelled(const mac_cancellable_t* c)
{
    if (!c) return false;
    return atomic_load_explicit(&c->cancelled, memory_order_acquire) != 0u;
}

void MAC_API mac_cancellable_reset(mac_cancellable_t* c)
{
    if (!c) return;
    atomic_store_explicit(&c->cancelled, 0u, memory_order_release);
}

bool MAC_API mac_cancellable_set_error_if_cancelled(mac_cancellable_t* c,
                                                    mac_error_t** err)
{
    if (!c) return false;
    if (atomic_load_explicit(&c->cancelled, memory_order_acquire) != 0u) {
        mac_error_init(err, MAC_ERROR_DOMAIN_GLOBAL,
                       MAC_ERROR_CANCELLED,
                       "operation cancelled");
        return true;
    }
    return false;
}

#pragma endregion // misc_cancellable
#pragma region orchestrator
#define DEF_ORCH_WORKER_MIN_CNT 6u
#define DEF_ORCH_WORKER_MAX_CNT 64u

/**
 * misc_orchestrator_t:
 * @mtx: Protects internal orchestrator state and job ring access.
 * @cond: Condition variable used to wake workers and pushers.
 * @head: Ring buffer of jobs.
 * @cons: Consumer cursor for worker threads.
 * @prod: Producer cursor for submission.
 * @workers: Worker thread handles.
 * @cnt: Number of workers and ring size.
 * @state: Orchestrator state, see misc_orchestrator_state_e.
 * @ref: Atomic reference count.
 *
 * Internal orchestrator object used to manage a fixed-size pool of worker
 * threads and a ring of jobs.
 */
typedef struct _misc_orchestrator {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    misc_orchestrator_job_t *head, *cons, *prod;
    pthread_t* workers;
    uint32_t cnt; // worker count & ring length
    atomic_uint_fast32_t state; // misc_orchestrator_state_e
    atomic_uint_fast32_t ref;
} misc_orchestrator_t;

static void* misc_orchestrator_task(void* args)
{
    misc_orchestrator_t* orch = (misc_orchestrator_t*)args;
    pthread_mutex_lock(&orch->mtx);
    while (true) {
        misc_orchestrator_state_e state = atomic_load_explicit(&orch->state, memory_order_acquire);
        while (state && E_ORCH_STATE_READY != atomic_load_explicit(&orch->cons->state, memory_order_acquire)) {
            pthread_cond_wait(&orch->cond, &orch->mtx);
            state = atomic_load_explicit(&orch->state, memory_order_acquire);
        }
        if (!state) {
            pthread_mutex_unlock(&orch->mtx);
            return NULL;
        }

        misc_orchestrator_job_t* job = orch->cons;
        orch->cons = job->next;
        atomic_store_explicit(&job->state, E_ORCH_STATE_BUSY, memory_order_release);
        pthread_mutex_unlock(&orch->mtx);

        job->func(job->usd);

        pthread_mutex_lock(&orch->mtx);
        atomic_store_explicit(&job->state, E_ORCH_STATE_DONE, memory_order_release);
        pthread_cond_broadcast(&orch->cond);
    }
}

/**
 * misc_orchestrator_free:
 * @orch: (nullable): Orchestrator instance to destroy.
 *
 * Stops all worker threads, joins them, invokes pending abort callbacks for
 * jobs that are still ready, and releases all associated resources.
 *
 * If @orch is %NULL, this function does nothing.
 */
void misc_orchestrator_free(misc_orchestrator_t* orch)
{
    if (MAC_UNLIKELY(!orch)) return;
    pthread_mutex_lock(&orch->mtx);
    atomic_store_explicit(&orch->state, E_ORCH_STATE_NONE, memory_order_release);
    pthread_cond_broadcast(&orch->cond);
    pthread_mutex_unlock(&orch->mtx);

    for (uint32_t i = 0; i < orch->cnt; i++)
        pthread_join(orch->workers[i], NULL);
    for (uint32_t i = 0; i < orch->cnt; i++) {
        if (E_ORCH_STATE_READY == atomic_load_explicit(&orch->head[i].state, memory_order_acquire) && orch->head[i].abort)
            orch->head[i].abort(orch->head[i].usd);
    }

    pthread_cond_destroy(&orch->cond);
    pthread_mutex_destroy(&orch->mtx);
    mac_free(orch->head);
    mac_free(orch->workers);
    mac_free(orch);
}

/**
 * misc_orchestrator_new:
 * @cnt: Requested worker count and the ring buffer length.
 * Use 0 to auto-detect based on hardware concurrency.
 *
 * Creates a new orchestrator instance, initializes its worker ring, starts the
 * worker threads, and returns the new object.
 *
 * The requested worker count is clamped to the supported range.
 *
 * Returns: A newly created orchestrator, or %NULL on failure.
 */
misc_orchestrator_t* misc_orchestrator_new(uint32_t cnt)
{
    misc_orchestrator_t* orch = mac_new0(misc_orchestrator_t);
    if (!cnt)
        orch->cnt = misc_get_hardware_concurrency();
    else
        orch->cnt = misc_clampu(cnt, DEF_ORCH_WORKER_MIN_CNT, DEF_ORCH_WORKER_MAX_CNT);
    pthread_mutex_init(&orch->mtx, NULL);
    pthread_cond_init(&orch->cond, NULL);
    orch->head = mac_newn0(misc_orchestrator_job_t, orch->cnt);
    orch->workers = mac_newn0(pthread_t, orch->cnt);
    for (uint32_t i = 0; i < orch->cnt; i++) {
        orch->head[i].next = &orch->head[(i + 1) % orch->cnt];
        atomic_init(&orch->head[i].state, E_ORCH_STATE_DONE);
    }
    orch->cons = orch->prod = orch->head;

    atomic_init(&orch->state, E_ORCH_STATE_READY);
    atomic_init(&orch->ref, 1);
    for (uint32_t i = 0; i < orch->cnt; i++) {
        if (pthread_create(orch->workers + i, NULL, misc_orchestrator_task, orch)) {
            misc_orchestrator_free(orch);
            return NULL;
        }
    }
    return orch;
}

/**
 * misc_orchestrator_push:
 * @orch: The orchestrator instance.
 * @func: Callback to execute on a worker thread.
 * @abort: Optional callback invoked if the orchestrator is already shutting
 *         down and the job cannot be queued.
 * @usd: User data passed to @func and @abort.
 *
 * Queues a job for execution by the orchestrator.
 *
 * If the orchestrator is shutting down, the job is not queued and @abort is
 * called immediately if provided.
 */
void misc_orchestrator_push(misc_orchestrator_t* orch, pfn_mac_notify func, pfn_mac_notify abort, void* usd)
{
    mac_return_if_fail(orch && func);
    pthread_mutex_lock(&orch->mtx);
    while (atomic_load_explicit(&orch->state, memory_order_acquire) && E_ORCH_STATE_DONE != atomic_load_explicit(&orch->prod->state, memory_order_acquire))
        pthread_cond_wait(&orch->cond, &orch->mtx);
    if (!atomic_load_explicit(&orch->state, memory_order_acquire)) {
        pthread_mutex_unlock(&orch->mtx);
        if (abort)
            abort(usd);
        return;
    }

    misc_orchestrator_job_t* job = orch->prod;
    job->abort = abort;
    job->func = func;
    job->usd = usd;
    atomic_store_explicit(&job->state, E_ORCH_STATE_READY, memory_order_release);
    orch->prod = job->next;
    pthread_cond_signal(&orch->cond);
    pthread_mutex_unlock(&orch->mtx);
}

uint32_t misc_orchestrator_get_worker_count(misc_orchestrator_t* orch) {
    mac_return_val_if_fail(orch, 0);
    return orch->cnt;
}

uint32_t misc_get_cpu_count(void)
{
#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    return misc_clampu(sysinfo.dwNumberOfProcessors, 1, DEF_ORCH_WORKER_MAX_CNT);
#else
    long cnt = sysconf(_SC_NPROCESSORS_ONLN);
    return misc_clampi(cnt, 1, DEF_ORCH_WORKER_MAX_CNT);
#endif
}

uint32_t misc_get_hardware_concurrency()
{
    return misc_clampu(misc_get_cpu_count(), DEF_ORCH_WORKER_MIN_CNT, DEF_ORCH_WORKER_MAX_CNT);
}

#pragma endregion // orchestrator
#pragma region bitstream
#pragma region bitstream_private

#define MISC_BW_GROW_NUM  12u
#define MISC_BW_GROW_DEN  10u
#define MISC_BW_MIN_BYTES 64u

static bool misc_bitwriter_grow(misc_bitwriter_t* w, uint32_t need_bits)
{
    uint32_t cur_words = w->words_cap;
    uint32_t need_words = (need_bits + 31u) / 32u;
    while (cur_words < need_words) {
        uint32_t step = cur_words / MISC_BW_GROW_DEN * MISC_BW_GROW_NUM;
        if (step <= cur_words) step = cur_words + 1u;
        if (step > 0x40000000u) step = 0x40000000u;
        cur_words = step;
    }
    uint32_t* grown = mac_realloc(w->words, (size_t)cur_words * sizeof(uint32_t));
    if (MAC_UNLIKELY(!grown)) return false;
    if (cur_words > w->words_cap) {
        memset(grown + w->words_cap, 0, (size_t)(cur_words - w->words_cap) * sizeof(uint32_t));
    }
    w->words = grown;
    w->words_cap = cur_words;
    w->bytes_cap = cur_words * 4u;
    return true;
}

static inline uint32_t misc_br_u32_le(const uint8_t* p, uint32_t word_idx)
{
    const uint8_t* q = p + word_idx * 4u;
    return (uint32_t)q[0]
         | ((uint32_t)q[1] << 8)
         | ((uint32_t)q[2] << 16)
         | ((uint32_t)q[3] << 24);
}
#pragma endregion // bitstream_private
#pragma region bitstream_reader

void misc_bitreader_init(misc_bitreader_t* r, const uint8_t* bytes, size_t len)
{
    mac_return_if_fail(r);
    r->bytes = bytes;
    r->bytes_len = len;
    r->bit_index = 0;
    r->bits_len = (uint32_t)(len * 8u);
    r->underflow = false;
}

uint32_t misc_bitreader_read_bits(misc_bitreader_t* r, uint32_t n_bits)
{
    if (MAC_UNLIKELY(!r || n_bits > 32u)) { if (r) r->underflow = true; return 0; }
    if (MAC_UNLIKELY(r->bit_index + n_bits > r->bits_len)) {
        r->underflow = true;
        return 0;
    }
    uint32_t word_idx = r->bit_index >> 5;
    uint32_t bit_off  = r->bit_index & 31u;
    uint32_t inv      = 32u - bit_off;
    uint32_t v;
    if (!r->bytes) { r->underflow = true; return 0; }
    if (bit_off == 0u) {
        v = misc_br_u32_le(r->bytes, word_idx);
        v >>= 32u - n_bits;
    } else if (n_bits <= inv) {
        v = misc_br_u32_le(r->bytes, word_idx);
        v = (v >> (inv - n_bits)) & ((1u << n_bits) - 1u);
    } else {
        uint32_t lo = misc_br_u32_le(r->bytes, word_idx);
        uint32_t hi = misc_br_u32_le(r->bytes, word_idx + 1u);
        v = (lo << (n_bits - inv)) | (hi >> (32u - (n_bits - inv)));
        v &= (1u << n_bits) - 1u;
    }
    r->bit_index += n_bits;
    return v;
}

bool misc_bitreader_align_to_byte(misc_bitreader_t* r)
{
    mac_return_val_if_fail(r, false);
    uint32_t mod = r->bit_index & 7u;
    if (mod) r->bit_index += 8u - mod;
    return true;
}

bool misc_bitreader_underflow(const misc_bitreader_t* r)
{
    return !r || r->underflow;
}

#pragma endregion // bitstream_reader
#pragma region bitstream_writer

void misc_bitwriter_destroy(misc_bitwriter_t* w)
{
    if (MAC_UNLIKELY(!w)) return;
    mac_free(w->words);
    memset(w, 0, sizeof(misc_bitwriter_t));
}

bool misc_bitwriter_init(misc_bitwriter_t* w, uint32_t initial_bytes)
{
    mac_return_val_if_fail(w, false);
    uint32_t bytes = initial_bytes ? initial_bytes : MISC_BW_MIN_BYTES;
    bytes = (bytes + 3u) & ~3u;
    if (bytes < MISC_BW_MIN_BYTES)
        bytes = MISC_BW_MIN_BYTES;
    w->words = mac_malloc0(bytes);
    w->words_cap = bytes / 4u;
    w->bytes_cap = bytes;
    w->bit_index = 0;
    return true;
}

bool misc_bitwriter_write_bits(misc_bitwriter_t* w, uint32_t value, uint32_t n_bits)
{
    mac_return_val_if_true(!w || n_bits > 32u, false);
    mac_return_val_if_true(value >> n_bits, false);
    uint32_t after = w->bit_index + n_bits;
    if (MAC_UNLIKELY(after > w->words_cap * 32u)) {
        if (!misc_bitwriter_grow(w, after)) return false;
    }
    uint32_t word_idx = w->bit_index >> 5;
    uint32_t bit_off  = w->bit_index & 31u;
    uint32_t inv      = 32u - bit_off;          // remaining bits in current word
    if (bit_off == 0u) {
        w->words[word_idx] = value << (32u - n_bits);
    } else if (n_bits <= inv) {
        w->words[word_idx] |= value << (inv - n_bits);
    } else {
        w->words[word_idx]     |= value >> (n_bits - inv);
        w->words[word_idx + 1u]  = value << (32u - (n_bits - inv));
    }
    w->bit_index = after;
    return true;
}

bool misc_bitwriter_align_to_byte(misc_bitwriter_t* w)
{
    mac_return_val_if_fail(w, false);
    uint32_t mod = w->bit_index & 7u;
    if (mod) w->bit_index += 8u - mod;
    return true;
}

bool misc_bitwriter_steal(misc_bitwriter_t* w, uint8_t** out_bytes, size_t* out_len)
{
    mac_return_val_if_fail(w && out_bytes && out_len, false);
    size_t nbytes = (w->bit_index + 7u) / 8u;
    if (nbytes == 0) {
        *out_bytes = NULL;
        *out_len = 0;
        mac_free(w->words);
        w->words = NULL;
        w->words_cap = 0;
        return true;
    }
    uint32_t want_words = (uint32_t)((nbytes + 3u) / 4u);
    if (want_words < w->words_cap) {
        uint32_t* shrunk = mac_realloc(w->words, (size_t)want_words * sizeof(uint32_t));
        if (shrunk) {
            w->words = shrunk;
            w->words_cap = want_words;
        }
    }
    *out_bytes = (uint8_t*)w->words;
    *out_len = nbytes;
    w->words = NULL;
    w->words_cap = 0;
    return true;
}


#pragma endregion // bitstream_writer





#pragma region crc32
// CRC32 with polynomial 0x04C11DB7, init 0xFFFFFFFF, final xor 0xFFFFFFFF.
// Matches the APE SDK and zlib's crc32() on inputs <4GB.
static uint32_t misc_crc32_table[256];
static bool     misc_crc32_table_built = false;

static void misc_crc32_build_table(void)
{
    for (uint32_t i = 0; i < 256u; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ ((c & 1u) ? 0xEDB88320u : 0u);
        misc_crc32_table[i] = c;
    }
    misc_crc32_table_built = true;
}

uint32_t misc_crc32_update(uint32_t crc, const uint8_t* buf, size_t len)
{
    if (!misc_crc32_table_built) misc_crc32_build_table();
    for (size_t i = 0; i < len; i++)
        crc = (crc >> 8) ^ misc_crc32_table[(crc ^ buf[i]) & 0xFFu];
    return crc;
}

uint32_t misc_crc32(const uint8_t* buf, size_t len)
{
    return misc_crc32_update(0xFFFFFFFFu, buf, len) ^ 0xFFFFFFFFu;
}
#pragma endregion // crc32
#pragma endregion // bitstream
#pragma region interfaces_private
uint64_t misc_maxu64(uint64_t a, uint64_t b) { return a > b ? a : b; }

uint32_t misc_maxu(uint32_t a, uint32_t b) { return a > b ? a : b; }

int32_t misc_maxi(int32_t a, int32_t b) { return a > b ? a : b; }

float misc_maxf(float a, float b) { return a > b ? a : b; }

uint32_t misc_minu(uint32_t a, uint32_t b) { return a < b ? a : b; }

uint64_t misc_minu64(uint64_t a, uint64_t b) { return a < b ? a : b; }

int32_t misc_mini(int32_t a, int32_t b) { return a < b ? a : b; }

float misc_minf(float a, float b) { return a < b ? a : b; }

uint32_t misc_clampu(uint32_t val, uint32_t min, uint32_t max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

int32_t misc_clampi(int32_t val, int32_t min, int32_t max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

float misc_clampf(float val, float min, float max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

void misc_relative_from_now(struct timespec* abs, uint32_t ms) {
    timespec_get(abs, TIME_UTC);
    abs->tv_sec += (time_t)(ms / 1000u);
    abs->tv_nsec += (long)((ms % 1000u) * 1000000u);
    if (abs->tv_nsec >= 1000000000L) {
        abs->tv_sec += 1;
        abs->tv_nsec -= 1000000000L;
    }
}

#pragma endregion // interfaces_private


void MAC_API mac_misc_wave_s16_to_f32(const int16_t* src, float* dst, uint64_t frames, uint32_t channels)
{
    if (!src || !dst || !frames || !channels)
        return;
    uint64_t total = frames * (uint64_t)channels;
    for (uint64_t i = 0; i < total; i++)
        dst[i] = (float)src[i] * (1.0f / 32768.0f);
}

#pragma endregion // interfaces
