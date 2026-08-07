#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <pthread.h>



#include "misc.h"

#pragma region alloc

#ifdef P_DEBUG
#include <mimalloc.h>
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
            mi_free((void*)addr);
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

void* p_malloc(size_t size)
{
    return track_memory(mi_malloc(size), size);
}

void* p_malloc0(size_t size)
{
    return track_memory(mi_zalloc(size), size);
}

void* p_memdup(const void* data, size_t size)
{
    void* rev = track_memory(mi_malloc(size), size);
    return memcpy(rev, data, size);
    // return rev;
}

void* p_realloc(void* p, size_t size)
{
    if (!p)
        return track_memory(mi_malloc(size), size);
    pthread_mutex_lock(&def_tracker_mtx);
    sc_map_del_64(&def_tracker_memory_table, (uint64_t)p);
    if (sc_map_found(&def_tracker_memory_table))
        atomic_fetch_sub_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);
    void* rev = track_memory(mi_realloc(p, size), size);
    pthread_mutex_unlock(&def_tracker_mtx);
    return rev;
}

char* p_strdup(const char* str)
{
    uint32_t len = 1 + strlen(str);
    char* rev = track_memory(mi_malloc(len), len);
    memcpy(rev, str, len);
    return rev;
}

char* p_strndup(const char* str, size_t len)
{
    len = 1 + strnlen(str, len);
    char* rev = track_memory(mi_malloc(len), len);
    memcpy(rev, str, len);
    rev[len - 1] = '\0';
    return rev;
}

void p_free(void* p)
{
    if (!p) return;
    pthread_mutex_lock(&def_tracker_mtx);
    sc_map_del_64(&def_tracker_memory_table, (uint64_t)p);
    if (sc_map_found(&def_tracker_memory_table))
        atomic_fetch_sub_explicit(&def_tracker_memory_table_cnt, 1, memory_order_relaxed);

    mi_free(p);
    pthread_mutex_unlock(&def_tracker_mtx);
}

#pragma endregion // alloc
#endif
#pragma region log

static void p_log_default_handler(log_level_e level, const char* buffer, void* usd)
{
    (void)usd;
    if (level == E_LOG_LEVEL_CRITICAL) {
        fprintf(stderr, "\x1b[1;41m%s\x1b[0;49m", buffer);
        abort();
    }
    if (level == E_LOG_LEVEL_ERROR) {
        fprintf(stderr, "\x1b[91;49m%s\x1b[0m", buffer);
        return;
    }
    if (level == E_LOG_LEVEL_WARNING) {
        fprintf(stderr, "\x1b[93;49m%s\x1b[0m", buffer);
        return;
    }
    if (level == E_LOG_LEVEL_INFO) {
        fprintf(stderr, "\x1b[96;49m%s\x1b[0m", buffer);
        return;
    }
    fputs(buffer, stdout);
    fputc('\n', stdout);
}

static struct _p_logger {
    typeof(&p_log_default_handler) handler;
    void* usd;
} def_logger = { p_log_default_handler, NULL };

void p_log(log_level_e level, const char* format, ...)
{
    static char buff[3131];
    va_list args;
    va_start(args, format);
    memset(buff, 0, sizeof(buff));
    vsnprintf(buff, sizeof(buff) - 1, format, args);
    def_logger.handler(level, buff, def_logger.usd);
    va_end(args);
}

#pragma endregion // log
#pragma region utf8cover
#ifdef _WIN32
#include <sysinfoapi.h>
#include <stringapiset.h>

wchar_t* p_utf8_to_utf16(const char* utf8, uint32_t* len)
{
    if (P_LIKELY(!utf8))
        return NULL;
    int n = MultiByteToWideChar(CP_UTF8, 0, utf8, -1, NULL, 0);
    if (n <= 0)
        return NULL;
    wchar_t* wstr = p_malloc((size_t)n * sizeof(wchar_t));
    MultiByteToWideChar(CP_UTF8, 0, utf8, -1, wstr, n);
    if (len)
        *len = (uint32_t)n;
    return wstr;
}

char* p_utf16_to_utf8(const wchar_t* utf16, uint32_t* len)
{
    if (P_LIKELY(!utf16))
        return NULL;
    int n = WideCharToMultiByte(CP_UTF8, 0, utf16, -1, NULL, 0, NULL, NULL);
    if (n <= 0)
        return NULL;
    char* str = p_malloc((size_t)n);
    WideCharToMultiByte(CP_UTF8, 0, utf16, -1, str, n, NULL, NULL);
    if (len)
        *len = (uint32_t)n;
    return str;
}
#endif
#pragma endregion // utf8cover
#pragma region orchestrator
#define DEF_ORCH_WORKER_MIN_CNT 6u
#define DEF_ORCH_WORKER_MAX_CNT 64u

/**
 * p_orchestrator_t:
 * @mtx: Protects internal orchestrator state and job ring access.
 * @cond: Condition variable used to wake workers and pushers.
 * @head: Ring buffer of jobs.
 * @cons: Consumer cursor for worker threads.
 * @prod: Producer cursor for submission.
 * @workers: Worker thread handles.
 * @cnt: Number of workers and ring size.
 * @state: Orchestrator state, see p_orchestrator_state_e.
 * @ref: Atomic reference count.
 *
 * Internal orchestrator object used to manage a fixed-size pool of worker
 * threads and a ring of jobs.
 */
typedef struct _p_orchestrator {
    pthread_mutex_t mtx;
    pthread_cond_t cond;
    p_orchestrator_job_t *head, *cons, *prod;
    pthread_t* workers;
    uint32_t cnt; // worker count & ring length
    atomic_uint_fast32_t state; // p_orchestrator_state_e
    atomic_uint_fast32_t ref;
} p_orchestrator_t;

static uint32_t p_orch_get_hardware_concurrency()
{
#ifdef _WIN32
    SYSTEM_INFO sysinfo;
    GetSystemInfo(&sysinfo);
    return p_clampu((uint32_t)sysinfo.dwNumberOfProcessors, DEF_ORCH_WORKER_MIN_CNT, DEF_ORCH_WORKER_MAX_CNT);
#else // _WIN32
    long cnt = sysconf(_SC_NPROCESSORS_ONLN);
    return p_clampu((uint32_t)cnt, DEF_ORCH_WORKER_MIN_CNT, DEF_ORCH_WORKER_MAX_CNT);
#endif // _WIN32
}

static void* p_orchestrator_task(void* args)
{
    p_orchestrator_t* orch = (p_orchestrator_t*)args;
    pthread_mutex_lock(&orch->mtx);
    while (true) {
        p_orchestrator_state_e state = atomic_load_explicit(&orch->state, memory_order_acquire);
        while (state && E_ORCH_STATE_READY != atomic_load_explicit(&orch->cons->state, memory_order_acquire)) {
            pthread_cond_wait(&orch->cond, &orch->mtx);
            state = atomic_load_explicit(&orch->state, memory_order_acquire);
        }
        if (!state) {
            pthread_mutex_unlock(&orch->mtx);
            return NULL;
        }

        p_orchestrator_job_t* job = orch->cons;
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
 * p_orchestrator_free:
 * @orch: (nullable): Orchestrator instance to destroy.
 *
 * Stops all worker threads, joins them, invokes pending abort callbacks for
 * jobs that are still ready, and releases all associated resources.
 *
 * If @orch is %NULL, this function does nothing.
 */
void p_orchestrator_free(p_orchestrator_t* orch)
{
    if (!orch) return;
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
    p_free(orch->head);
    p_free(orch->workers);
    p_free(orch);
}

/**
 * p_orchestrator_new:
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
p_orchestrator_t* p_orchestrator_new(uint32_t cnt)
{
    p_orchestrator_t* orch = p_new0(p_orchestrator_t);
    if (!cnt)
        orch->cnt = p_orch_get_hardware_concurrency();
    else
        orch->cnt = p_clampu(cnt, DEF_ORCH_WORKER_MIN_CNT, DEF_ORCH_WORKER_MAX_CNT);
    pthread_mutex_init(&orch->mtx, NULL);
    pthread_cond_init(&orch->cond, NULL);
    orch->head = p_newn0(p_orchestrator_job_t, orch->cnt);
    orch->workers = p_newn0(pthread_t, orch->cnt);
    for (uint32_t i = 0; i < orch->cnt; i++) {
        orch->head[i].next = &orch->head[(i + 1) % orch->cnt];
        atomic_init(&orch->head[i].state, E_ORCH_STATE_DONE);
    }
    orch->cons = orch->prod = orch->head;

    atomic_init(&orch->state, E_ORCH_STATE_READY);
    atomic_init(&orch->ref, 1);
    for (uint32_t i = 0; i < orch->cnt; i++) {
        if (pthread_create(orch->workers + i, NULL, p_orchestrator_task, orch)) {
            p_orchestrator_free(orch);
            return NULL;
        }
    }
    return orch;
}

/**
 * p_orchestrator_push:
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
void p_orchestrator_push(p_orchestrator_t* orch, pfn_notify func, pfn_notify abort, void* usd)
{
    p_return_if_fail(orch && func);
    pthread_mutex_lock(&orch->mtx);
    while (atomic_load_explicit(&orch->state, memory_order_acquire) && E_ORCH_STATE_DONE != atomic_load_explicit(&orch->prod->state, memory_order_acquire))
        pthread_cond_wait(&orch->cond, &orch->mtx);
    if (!atomic_load_explicit(&orch->state, memory_order_acquire)) {
        pthread_mutex_unlock(&orch->mtx);
        if (abort)
            abort(usd);
        return;
    }

    p_orchestrator_job_t* job = orch->prod;
    job->abort = abort;
    job->func = func;
    job->usd = usd;
    atomic_store_explicit(&job->state, E_ORCH_STATE_READY, memory_order_release);
    orch->prod = job->next;
    pthread_cond_signal(&orch->cond);
    pthread_mutex_unlock(&orch->mtx);
}

#pragma endregion // orchestrator
#pragma region interfaces
uint32_t p_maxu(uint32_t a, uint32_t b) { return a > b ? a : b; }

int32_t p_maxi(int32_t a, int32_t b) { return a > b ? a : b; }

float p_maxf(float a, float b) { return a > b ? a : b; }

uint32_t p_minu(uint32_t a, uint32_t b) { return a < b ? a : b; }

int32_t p_mini(int32_t a, int32_t b) { return a < b ? a : b; }

float p_minf(float a, float b) { return a < b ? a : b; }

uint32_t p_clampu(uint32_t val, uint32_t min, uint32_t max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

int32_t p_clampi(int32_t val, int32_t min, int32_t max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

float p_clampf(float val, float min, float max)
{
    if (val < min)
        return min;
    if (val > max)
        return max;
    return val;
}

#pragma endregion // interfaces