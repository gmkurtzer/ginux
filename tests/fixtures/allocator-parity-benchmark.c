/* allocator-parity-benchmark.c: fixed-duration allocator parity harness. */

#define _GNU_SOURCE

#include <assert.h>
#include <errno.h>
#include <pthread.h>
#include <sched.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum {
    BENCH_EXIT_USAGE         = 2,
    BENCH_EXIT_INIT          = 3,
    BENCH_EXIT_RUN           = 4,
    BENCH_MIN_THREADS        = 1,
    BENCH_MAX_THREADS        = 16,
    BENCH_MIN_DURATION_MS    = 100,
    BENCH_MAX_DURATION_MS    = 300000,
    BENCH_NS_PER_MS          = 1000000,
    BENCH_NS_PER_SEC         = 1000000000,
    BENCH_PAGE_BYTES         = 4096,
    BENCH_STATM_FIELDS       = 2,
    BENCH_MIN_SMALL_BYTES    = 16,
    BENCH_SMALL_SPAN_BYTES   = 4096,
    BENCH_SMALL_STRIDE       = 73,
    BENCH_THREAD_STRIDE      = 31,
    BENCH_LIVE_SLOTS         = 256,
    BENCH_MIXED_SLOTS        = 64,
    BENCH_CRA_SLOTS          = 64,
    BENCH_LARGE_SLOTS        = 16,
    BENCH_RING_SLOTS         = 1024,
    BENCH_RING_MASK          = BENCH_RING_SLOTS - 1,
    BENCH_SMALL_BATCH_OPS    = 256,
    BENCH_LARGE_BATCH_OPS    = 8,
    BENCH_MAX_BATCHES        = 200000000,
    BENCH_MAX_DRAIN_ITERS    = 100000000,
    BENCH_CRA_KINDS          = 3,
    BENCH_CRA_BASE_BYTES     = 64,
    BENCH_CRA_CALLOC_STEPS   = 16,
    BENCH_CRA_REALLOC_STEPS  = 8,
    BENCH_CRA_GROW_FACTOR    = 3,
    BENCH_CRA_ALIGN_COUNT    = 3,
    BENCH_MIXED_CLASS_COUNT  = 16,
    BENCH_LARGE_CLASS_COUNT  = 4,
    BENCH_CROSS_BYTES        = 128,
    BENCH_CROSS_SPAN_BYTES   = 1024,
    BENCH_SENTINEL_BYTE      = 0x5a,
    BENCH_DECIMAL_BASE       = 10,
    BENCH_MIN_ARGC           = 4,
    BENCH_MAX_ARGC           = 5,
    BENCH_CACHE_LINE_BYTES   = 64
};

#define BENCH_STATM_PATH "/proc/self/statm"

typedef enum {
    BENCH_OK = 0,
    BENCH_ERR_ARG,
    BENCH_ERR_CLOCK,
    BENCH_ERR_STATM,
    BENCH_ERR_SYNC,
    BENCH_ERR_THREAD,
    BENCH_ERR_ALLOC,
    BENCH_ERR_VERIFY,
    BENCH_ERR_RUSAGE
} bench_status_t;

/* Propagates any non-OK status. Used only in functions acquiring nothing. */
#define BENCH_TRY(expr)                                \
    do {                                               \
        bench_status_t bench_try_s_ = (expr);          \
        if (bench_try_s_ != BENCH_OK)                  \
            return bench_try_s_;                       \
    } while (0)

typedef enum {
    BENCH_WORKLOAD_SMALL_CHURN = 0,
    BENCH_WORKLOAD_MIXED_SIZES,
    BENCH_WORKLOAD_CRA,
    BENCH_WORKLOAD_CROSS_THREAD,
    BENCH_WORKLOAD_LARGE_RECLAIM,
    BENCH_WORKLOAD_COUNT
} bench_workload_id_t;

typedef struct bench_ctx bench_ctx_t;
typedef struct bench_worker_state bench_worker_state_t;

typedef bench_status_t (*bench_workload_fn)(bench_worker_state_t *state);

typedef struct {
    const char          *name;
    bench_workload_id_t  id;
    bench_workload_fn    run_fn;
} bench_workload_entry_t;

/* Bounded SPSC ring linking producer thread i to consumer (i + 1) % N.
 * Invariant: head and tail advance monotonically; live count is head - tail <= BENCH_RING_SLOTS. */
typedef struct {
    _Alignas(BENCH_CACHE_LINE_BYTES) atomic_size_t head;
    _Alignas(BENCH_CACHE_LINE_BYTES) atomic_size_t tail;
    void *entries[BENCH_RING_SLOTS];
} bench_ring_t;

/* Immutable configuration parsed from CLI arguments.
 * Invariant: thread_count in [BENCH_MIN_THREADS, BENCH_MAX_THREADS],
 * duration_ms in [BENCH_MIN_DURATION_MS, BENCH_MAX_DURATION_MS]. */
typedef struct {
    bench_workload_id_t workload;
    size_t              thread_count;
    uint64_t            duration_ms;
    bool                pin_cpus;
} bench_cfg_t;

/* Per-worker execution state. Owned by bench_ctx_t for the thread lifetime. */
struct bench_worker_state {
    bench_ctx_t    *ctx;
    size_t          worker_idx;
    uint64_t        operations;
    uint64_t        checksum;
    bench_status_t  status;
};

/* Shared benchmark run context. Barriers synchronize live-set measurement and timing. */
struct bench_ctx {
    bench_cfg_t          cfg;
    pthread_barrier_t    ready_barrier;
    pthread_barrier_t    start_barrier;
    pthread_barrier_t    stop_barrier;
    atomic_uint_fast64_t deadline_ns;
    atomic_size_t        live_requested_bytes;
    atomic_size_t        producers_done;
    bench_ring_t         rings[BENCH_MAX_THREADS];
    bench_worker_state_t workers[BENCH_MAX_THREADS];
    pthread_t            threads[BENCH_MAX_THREADS];
};

/* Aggregated sample result printed to stdout as key=value fields. */
typedef struct {
    uint64_t operations;
    uint64_t elapsed_ns;
    uint64_t live_requested_bytes;
    uint64_t live_rss_delta_bytes;
    long     peak_rss_kib;
    uint64_t checksum;
} bench_report_t;

static const size_t BENCH_MIXED_CLASSES[BENCH_MIXED_CLASS_COUNT] = {
    16, 32, 48, 64, 96, 128, 192, 256,
    384, 512, 1024, 2048, 4096, 8192, 16384, 65536
};

static const size_t BENCH_LARGE_CLASSES[BENCH_LARGE_CLASS_COUNT] = {
    98304, 131072, 262144, 524288
};

static const size_t BENCH_CRA_ALIGNMENTS[BENCH_CRA_ALIGN_COUNT] = {
    64, 256, 4096
};

/* Parses CLI arguments into out_cfg. Fails with BENCH_ERR_ARG on invalid input. */
static bench_status_t bench_parse_args(bench_cfg_t *out_cfg, int argc, char **argv);

/* Parses an unsigned 64-bit decimal integer within [min_val, max_val]. */
static bench_status_t bench_parse_u64(uint64_t *out_val, const char *text,
                                      uint64_t min_val, uint64_t max_val);

/* Resolves workload name to its dispatch table index. Fails with BENCH_ERR_ARG. */
static bench_status_t bench_find_workload(bench_workload_id_t *out_id, const char *name);

/* Reads monotonic clock in nanoseconds. Fails with BENCH_ERR_CLOCK. */
static bench_status_t bench_now_ns(uint64_t *out_ns);

/* Reads current process RSS in bytes from /proc/self/statm. Fails with BENCH_ERR_STATM. */
static bench_status_t bench_resident_bytes(uint64_t *out_bytes);

/* Waits on a pthread barrier. Fails with BENCH_ERR_SYNC. */
static bench_status_t bench_barrier_wait(pthread_barrier_t *barrier);

/* Synchronizes worker entry across ready and start barriers even on prior error. */
static bench_status_t bench_sync_start(bench_ctx_t *ctx, bench_status_t prior);

/* Pins calling thread to logical CPU worker_idx % online_cpus when enabled. */
static void bench_pin_worker_cpu(size_t worker_idx, bool pin_cpus);

/* Touches first, last, and every page boundary byte of buf; returns checksum fold. */
static uint64_t bench_touch_pages(uint8_t *buf, size_t len, uint8_t tag);

/* Computes deterministic small-churn allocation size for (iter, worker_idx). */
static size_t bench_small_size(size_t iter, size_t worker_idx);

/* Initializes shared barriers and worker structs in ctx. Fails with BENCH_ERR_SYNC. */
static bench_status_t bench_ctx_init(bench_ctx_t *ctx, const bench_cfg_t *cfg);

/* Destroys shared barriers owned by ctx. */
static void bench_ctx_deinit(bench_ctx_t *ctx);

/* Executes the full timed benchmark and fills out_report. */
static bench_status_t bench_run(bench_ctx_t *ctx, bench_report_t *out_report);

/* Spawns worker threads up to cfg.thread_count. Fails with BENCH_ERR_THREAD. */
static bench_status_t bench_spawn_workers(bench_ctx_t *ctx);

/* Joins all spawned worker threads and aggregates status, ops, and checksum. */
static bench_status_t bench_join_workers(bench_ctx_t *ctx, bench_report_t *out_report);

/* Deviation: pthread_create mandates a void *(*)(void *) signature. */
static void *bench_worker_entry(void *arg);

/* Runs the small-object replacement churn workload for state. */
static bench_status_t bench_run_small_churn(bench_worker_state_t *state);

/* Pre-populates slots for small-churn and records live_requested_bytes. */
static bench_status_t bench_prefill_small(bench_worker_state_t *state, uint8_t **slots);

/* Executes one batch of small-object churn replacements. */
static bench_status_t bench_small_churn_batch(uint8_t **slots, size_t *out_ops,
                                              uint64_t *out_sum, size_t worker_idx);

/* Runs the mixed-size slab spectrum workload for state. */
static bench_status_t bench_run_mixed_sizes(bench_worker_state_t *state);

/* Pre-populates slots for mixed-sizes and records live_requested_bytes. */
static bench_status_t bench_prefill_mixed(bench_worker_state_t *state, uint8_t **slots);

/* Executes one batch of mixed-size replacements. */
static bench_status_t bench_mixed_batch(uint8_t **slots, size_t *out_ops,
                                        uint64_t *out_sum, size_t worker_idx);

/* Runs the calloc/realloc/posix_memalign workload for state. */
static bench_status_t bench_run_cra(bench_worker_state_t *state);

/* Pre-populates slots for calloc-realloc-aligned and records live_requested_bytes. */
static bench_status_t bench_prefill_cra(bench_worker_state_t *state, uint8_t **slots);

/* Executes one batch of calloc/realloc/aligned replacements. */
static bench_status_t bench_cra_batch(uint8_t **slots, size_t *out_ops,
                                      uint64_t *out_sum, size_t worker_idx);

/* Performs one calloc replacement and zero-check on slot. */
static bench_status_t bench_cra_calloc(uint8_t **slot, uint64_t *out_sum,
                                       size_t iter, size_t worker_idx);

/* Performs one malloc + grow realloc replacement on slot. */
static bench_status_t bench_cra_realloc(uint8_t **slot, uint64_t *out_sum,
                                        size_t iter, size_t worker_idx);

/* Performs one posix_memalign replacement and alignment check on slot. */
static bench_status_t bench_cra_aligned(uint8_t **slot, uint64_t *out_sum,
                                        size_t iter, size_t worker_idx);

/* Runs the cross-thread ring handoff workload for state. */
static bench_status_t bench_run_cross_thread(bench_worker_state_t *state);

/* Executes one batch of cross-thread ring push/pop operations. */
static bench_status_t bench_cross_batch(bench_ring_t *out_ring, bench_ring_t *in_ring,
                                        bench_worker_state_t *state, size_t *out_iter);

/* Attempts one push to out_ring and one pop+free from in_ring. */
static bench_status_t bench_cross_step(bench_ring_t *out_ring, bench_ring_t *in_ring,
                                       bench_worker_state_t *state, size_t iter);

/* Drains incoming cross-thread ring until all producers finish and ring is empty. */
static bench_status_t bench_cross_drain(bench_ctx_t *ctx, bench_ring_t *in_ring,
                                        uint64_t *out_sum);

/* Runs the large-allocation (>64 KiB) and reclamation workload for state. */
static bench_status_t bench_run_large_reclaim(bench_worker_state_t *state);

/* Pre-populates slots for large-reclaim and records live_requested_bytes. */
static bench_status_t bench_prefill_large(bench_worker_state_t *state, uint8_t **slots);

/* Executes one batch of large-allocation replacements. */
static bench_status_t bench_large_batch(uint8_t **slots, size_t *out_ops,
                                        uint64_t *out_sum, size_t worker_idx);

/* Frees every non-NULL pointer in slots[0..count]. */
static void bench_free_slots(uint8_t **slots, size_t count);

/* Prints the formatted benchmark sample line to stdout. */
static void bench_print_report(const bench_cfg_t *cfg, const bench_report_t *report);

static const bench_workload_entry_t BENCH_WORKLOADS[BENCH_WORKLOAD_COUNT] = {
    { "small-churn",            BENCH_WORKLOAD_SMALL_CHURN,   bench_run_small_churn   },
    { "mixed-sizes",            BENCH_WORKLOAD_MIXED_SIZES,   bench_run_mixed_sizes   },
    { "calloc-realloc-aligned", BENCH_WORKLOAD_CRA,           bench_run_cra           },
    { "cross-thread",           BENCH_WORKLOAD_CROSS_THREAD,  bench_run_cross_thread  },
    { "large-reclaim",          BENCH_WORKLOAD_LARGE_RECLAIM, bench_run_large_reclaim }
};

int main(int argc, char **argv)
{
    bench_cfg_t cfg = { 0 };
    if (bench_parse_args(&cfg, argc, argv) != BENCH_OK) {
        fprintf(stderr, "usage: allocator-parity-benchmark <workload> <threads> <duration_ms> [pin_cpus]\n");
        return BENCH_EXIT_USAGE;
    }

    bench_ctx_t ctx = { 0 };
    bench_status_t status = bench_ctx_init(&ctx, &cfg);
    if (status != BENCH_OK) {
        fprintf(stderr, "allocator-parity-benchmark init failed: status=%d\n", (int)status);
        return BENCH_EXIT_INIT;
    }

    bench_report_t report = { 0 };
    status = bench_run(&ctx, &report);
    bench_ctx_deinit(&ctx);
    if (status != BENCH_OK) {
        fprintf(stderr, "allocator-parity-benchmark run failed: status=%d\n", (int)status);
        return BENCH_EXIT_RUN;
    }

    bench_print_report(&cfg, &report);
    return 0;
}

static bench_status_t bench_parse_args(bench_cfg_t *out_cfg, int argc, char **argv)
{
    if (out_cfg == NULL || argv == NULL || argc < BENCH_MIN_ARGC || argc > BENCH_MAX_ARGC)
        return BENCH_ERR_ARG;

    bench_workload_id_t workload = BENCH_WORKLOAD_SMALL_CHURN;
    BENCH_TRY(bench_find_workload(&workload, argv[1]));

    uint64_t threads = 0;
    BENCH_TRY(bench_parse_u64(&threads, argv[2], BENCH_MIN_THREADS, BENCH_MAX_THREADS));

    uint64_t duration_ms = 0;
    BENCH_TRY(bench_parse_u64(&duration_ms, argv[3], BENCH_MIN_DURATION_MS, BENCH_MAX_DURATION_MS));

    uint64_t pin_flag = 1;
    if (argc == BENCH_MAX_ARGC)
        BENCH_TRY(bench_parse_u64(&pin_flag, argv[4], 0, 1));

    *out_cfg = (bench_cfg_t){
        .workload     = workload,
        .thread_count = (size_t)threads,
        .duration_ms  = duration_ms,
        .pin_cpus     = pin_flag != 0
    };
    return BENCH_OK;
}

static bench_status_t bench_parse_u64(uint64_t *out_val, const char *text,
                                      uint64_t min_val, uint64_t max_val)
{
    assert(out_val != NULL);
    if (text == NULL || text[0] == '\0' || text[0] == '-')
        return BENCH_ERR_ARG;

    errno = 0;
    char *end = NULL;
    unsigned long long parsed = strtoull(text, &end, BENCH_DECIMAL_BASE);
    if (errno != 0 || end == text || *end != '\0')
        return BENCH_ERR_ARG;
    if (parsed < min_val || parsed > max_val)
        return BENCH_ERR_ARG;

    *out_val = (uint64_t)parsed;
    return BENCH_OK;
}

static bench_status_t bench_find_workload(bench_workload_id_t *out_id, const char *name)
{
    assert(out_id != NULL);
    if (name == NULL)
        return BENCH_ERR_ARG;

    for (size_t i = 0; i < BENCH_WORKLOAD_COUNT; ++i) {
        if (strcmp(BENCH_WORKLOADS[i].name, name) == 0) {
            *out_id = BENCH_WORKLOADS[i].id;
            return BENCH_OK;
        }
    }
    return BENCH_ERR_ARG;
}

static bench_status_t bench_now_ns(uint64_t *out_ns)
{
    assert(out_ns != NULL);
    struct timespec value = { 0 };
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
        return BENCH_ERR_CLOCK;

    *out_ns = (uint64_t)value.tv_sec * (uint64_t)BENCH_NS_PER_SEC + (uint64_t)value.tv_nsec;
    return BENCH_OK;
}

static bench_status_t bench_resident_bytes(uint64_t *out_bytes)
{
    assert(out_bytes != NULL);
    FILE *source = fopen(BENCH_STATM_PATH, "r");
    if (source == NULL)
        return BENCH_ERR_STATM;

    unsigned long total_pages = 0;
    unsigned long resident_pages = 0;
    int scanned = fscanf(source, "%lu %lu", &total_pages, &resident_pages);
    fclose(source);
    (void)total_pages;
    if (scanned != BENCH_STATM_FIELDS)
        return BENCH_ERR_STATM;

    long page_bytes = sysconf(_SC_PAGESIZE);
    if (page_bytes <= 0)
        return BENCH_ERR_STATM;

    *out_bytes = (uint64_t)resident_pages * (uint64_t)page_bytes;
    return BENCH_OK;
}

static bench_status_t bench_barrier_wait(pthread_barrier_t *barrier)
{
    assert(barrier != NULL);
    int rc = pthread_barrier_wait(barrier);
    if (rc != 0 && rc != PTHREAD_BARRIER_SERIAL_THREAD)
        return BENCH_ERR_SYNC;
    return BENCH_OK;
}

static bench_status_t bench_sync_start(bench_ctx_t *ctx, bench_status_t prior)
{
    assert(ctx != NULL);
    bench_status_t ready_rc = bench_barrier_wait(&ctx->ready_barrier);
    bench_status_t start_rc = bench_barrier_wait(&ctx->start_barrier);
    if (prior != BENCH_OK)
        return prior;
    return ready_rc != BENCH_OK ? ready_rc : start_rc;
}

static void bench_pin_worker_cpu(size_t worker_idx, bool pin_cpus)
{
    if (!pin_cpus)
        return;

    long online = sysconf(_SC_NPROCESSORS_ONLN);
    if (online <= 0)
        return;

    cpu_set_t set;
    CPU_ZERO(&set);
    CPU_SET(worker_idx % (size_t)online, &set);
    (void)sched_setaffinity(0, sizeof(set), &set);
}

static uint64_t bench_touch_pages(uint8_t *buf, size_t len, uint8_t tag)
{
    assert(buf != NULL);
    assert(len > 0);
    for (size_t offset = 0; offset < len; offset += BENCH_PAGE_BYTES)
        buf[offset] = tag;
    buf[len - 1] = (uint8_t)(tag ^ BENCH_SENTINEL_BYTE);
    return (uint64_t)buf[0] + (uint64_t)buf[len - 1];
}

static size_t bench_small_size(size_t iter, size_t worker_idx)
{
    return BENCH_MIN_SMALL_BYTES +
        ((iter * BENCH_SMALL_STRIDE + worker_idx * BENCH_THREAD_STRIDE) %
         BENCH_SMALL_SPAN_BYTES);
}

static bench_status_t bench_ctx_init(bench_ctx_t *ctx, const bench_cfg_t *cfg)
{
    assert(ctx != NULL);
    assert(cfg != NULL);
    ctx->cfg = *cfg;
    atomic_init(&ctx->deadline_ns, 0);
    atomic_init(&ctx->live_requested_bytes, 0);
    atomic_init(&ctx->producers_done, 0);

    unsigned participants = (unsigned)cfg->thread_count + 1U;
    if (pthread_barrier_init(&ctx->ready_barrier, NULL, participants) != 0)
        return BENCH_ERR_SYNC;
    if (pthread_barrier_init(&ctx->start_barrier, NULL, participants) != 0) {
        pthread_barrier_destroy(&ctx->ready_barrier);
        return BENCH_ERR_SYNC;
    }
    if (pthread_barrier_init(&ctx->stop_barrier, NULL, participants) != 0) {
        pthread_barrier_destroy(&ctx->start_barrier);
        pthread_barrier_destroy(&ctx->ready_barrier);
        return BENCH_ERR_SYNC;
    }

    for (size_t i = 0; i < cfg->thread_count; ++i) {
        atomic_init(&ctx->rings[i].head, 0);
        atomic_init(&ctx->rings[i].tail, 0);
        ctx->workers[i] = (bench_worker_state_t){
            .ctx        = ctx,
            .worker_idx = i,
            .operations = 0,
            .checksum   = 0,
            .status     = BENCH_OK
        };
    }
    return BENCH_OK;
}

static void bench_ctx_deinit(bench_ctx_t *ctx)
{
    assert(ctx != NULL);
    pthread_barrier_destroy(&ctx->stop_barrier);
    pthread_barrier_destroy(&ctx->start_barrier);
    pthread_barrier_destroy(&ctx->ready_barrier);
}

static bench_status_t bench_run(bench_ctx_t *ctx, bench_report_t *out_report)
{
    assert(ctx != NULL);
    assert(out_report != NULL);

    uint64_t baseline_rss = 0;
    BENCH_TRY(bench_resident_bytes(&baseline_rss));
    BENCH_TRY(bench_spawn_workers(ctx));
    BENCH_TRY(bench_barrier_wait(&ctx->ready_barrier));

    uint64_t live_rss = 0;
    BENCH_TRY(bench_resident_bytes(&live_rss));

    uint64_t start_ns = 0;
    BENCH_TRY(bench_now_ns(&start_ns));
    uint64_t deadline = start_ns + ctx->cfg.duration_ms * (uint64_t)BENCH_NS_PER_MS;
    atomic_store_explicit(&ctx->deadline_ns, deadline, memory_order_release);

    BENCH_TRY(bench_barrier_wait(&ctx->start_barrier));
    BENCH_TRY(bench_barrier_wait(&ctx->stop_barrier));

    uint64_t end_ns = 0;
    BENCH_TRY(bench_now_ns(&end_ns));
    BENCH_TRY(bench_join_workers(ctx, out_report));

    struct rusage usage = { 0 };
    if (getrusage(RUSAGE_SELF, &usage) != 0)
        return BENCH_ERR_RUSAGE;

    out_report->elapsed_ns = end_ns > start_ns ? end_ns - start_ns : 1;
    out_report->live_requested_bytes = atomic_load_explicit(
        &ctx->live_requested_bytes, memory_order_acquire);
    out_report->live_rss_delta_bytes = live_rss > baseline_rss ? live_rss - baseline_rss : 0;
    out_report->peak_rss_kib = usage.ru_maxrss;
    return BENCH_OK;
}

static bench_status_t bench_spawn_workers(bench_ctx_t *ctx)
{
    assert(ctx != NULL);
    for (size_t i = 0; i < ctx->cfg.thread_count; ++i) {
        if (pthread_create(&ctx->threads[i], NULL, bench_worker_entry, &ctx->workers[i]) != 0)
            return BENCH_ERR_THREAD;
    }
    return BENCH_OK;
}

static bench_status_t bench_join_workers(bench_ctx_t *ctx, bench_report_t *out_report)
{
    assert(ctx != NULL);
    assert(out_report != NULL);

    bench_status_t first_error = BENCH_OK;
    uint64_t total_ops = 0;
    uint64_t total_sum = 0;
    for (size_t i = 0; i < ctx->cfg.thread_count; ++i) {
        if (pthread_join(ctx->threads[i], NULL) != 0 && first_error == BENCH_OK)
            first_error = BENCH_ERR_THREAD;
        if (ctx->workers[i].status != BENCH_OK && first_error == BENCH_OK)
            first_error = ctx->workers[i].status;
        total_ops += ctx->workers[i].operations;
        total_sum ^= ctx->workers[i].checksum;
    }
    out_report->operations = total_ops;
    out_report->checksum = total_sum;
    return first_error;
}

static void *bench_worker_entry(void *arg)
{
    bench_worker_state_t *state = (bench_worker_state_t *)arg;
    assert(state != NULL);
    assert(state->ctx != NULL);

    bench_pin_worker_cpu(state->worker_idx, state->ctx->cfg.pin_cpus);
    bench_workload_id_t workload = state->ctx->cfg.workload;
    assert(workload < BENCH_WORKLOAD_COUNT);
    state->status = BENCH_WORKLOADS[workload].run_fn(state);
    return NULL;
}

static bench_status_t bench_run_small_churn(bench_worker_state_t *state)
{
    assert(state != NULL);
    bench_ctx_t *ctx = state->ctx;
    uint8_t *slots[BENCH_LIVE_SLOTS] = { 0 };
    bench_status_t status = bench_sync_start(ctx, bench_prefill_small(state, slots));

    uint64_t deadline = atomic_load_explicit(&ctx->deadline_ns, memory_order_acquire);
    size_t ops = 0;
    for (size_t batch = 0; status == BENCH_OK && batch < BENCH_MAX_BATCHES; ++batch) {
        status = bench_small_churn_batch(slots, &ops, &state->checksum, state->worker_idx);
        uint64_t now = 0;
        if (status == BENCH_OK && (bench_now_ns(&now) != BENCH_OK || now >= deadline))
            break;
    }

    bench_status_t stop_status = bench_barrier_wait(&ctx->stop_barrier);
    bench_free_slots(slots, BENCH_LIVE_SLOTS);
    state->operations = (uint64_t)ops;
    return status != BENCH_OK ? status : stop_status;
}

static bench_status_t bench_prefill_small(bench_worker_state_t *state, uint8_t **slots)
{
    assert(state != NULL);
    assert(slots != NULL);

    size_t requested = 0;
    for (size_t i = 0; i < BENCH_LIVE_SLOTS; ++i) {
        size_t size = bench_small_size(i, state->worker_idx);
        slots[i] = malloc(size);
        if (slots[i] == NULL)
            return BENCH_ERR_ALLOC;
        state->checksum += bench_touch_pages(slots[i], size, (uint8_t)i);
        requested += size;
    }
    atomic_fetch_add_explicit(&state->ctx->live_requested_bytes, requested, memory_order_release);
    return BENCH_OK;
}

static bench_status_t bench_small_churn_batch(uint8_t **slots, size_t *out_ops,
                                              uint64_t *out_sum, size_t worker_idx)
{
    assert(slots != NULL);
    assert(out_ops != NULL);
    assert(out_sum != NULL);

    size_t base = *out_ops;
    uint64_t sum = *out_sum;
    for (size_t step = 0; step < BENCH_SMALL_BATCH_OPS; ++step) {
        size_t iter = base + step;
        size_t slot_idx = iter % BENCH_LIVE_SLOTS;
        free(slots[slot_idx]);
        size_t size = bench_small_size(iter, worker_idx);
        uint8_t *ptr = malloc(size);
        if (ptr == NULL) {
            slots[slot_idx] = NULL;
            return BENCH_ERR_ALLOC;
        }
        slots[slot_idx] = ptr;
        ptr[0] = (uint8_t)iter;
        ptr[size - 1] = (uint8_t)worker_idx;
        sum += (uint64_t)ptr[0] + (uint64_t)ptr[size - 1];
    }
    *out_ops = base + BENCH_SMALL_BATCH_OPS;
    *out_sum = sum;
    return BENCH_OK;
}

static bench_status_t bench_run_mixed_sizes(bench_worker_state_t *state)
{
    assert(state != NULL);
    bench_ctx_t *ctx = state->ctx;
    uint8_t *slots[BENCH_MIXED_SLOTS] = { 0 };
    bench_status_t status = bench_sync_start(ctx, bench_prefill_mixed(state, slots));

    uint64_t deadline = atomic_load_explicit(&ctx->deadline_ns, memory_order_acquire);
    size_t ops = 0;
    for (size_t batch = 0; status == BENCH_OK && batch < BENCH_MAX_BATCHES; ++batch) {
        status = bench_mixed_batch(slots, &ops, &state->checksum, state->worker_idx);
        uint64_t now = 0;
        if (status == BENCH_OK && (bench_now_ns(&now) != BENCH_OK || now >= deadline))
            break;
    }

    bench_status_t stop_status = bench_barrier_wait(&ctx->stop_barrier);
    bench_free_slots(slots, BENCH_MIXED_SLOTS);
    state->operations = (uint64_t)ops;
    return status != BENCH_OK ? status : stop_status;
}

static bench_status_t bench_prefill_mixed(bench_worker_state_t *state, uint8_t **slots)
{
    assert(state != NULL);
    assert(slots != NULL);

    size_t requested = 0;
    for (size_t i = 0; i < BENCH_MIXED_SLOTS; ++i) {
        size_t size = BENCH_MIXED_CLASSES[(i + state->worker_idx) % BENCH_MIXED_CLASS_COUNT];
        slots[i] = malloc(size);
        if (slots[i] == NULL)
            return BENCH_ERR_ALLOC;
        state->checksum += bench_touch_pages(slots[i], size, (uint8_t)i);
        requested += size;
    }
    atomic_fetch_add_explicit(&state->ctx->live_requested_bytes, requested, memory_order_release);
    return BENCH_OK;
}

static bench_status_t bench_mixed_batch(uint8_t **slots, size_t *out_ops,
                                        uint64_t *out_sum, size_t worker_idx)
{
    assert(slots != NULL);
    assert(out_ops != NULL);
    assert(out_sum != NULL);

    size_t base = *out_ops;
    uint64_t sum = *out_sum;
    for (size_t step = 0; step < BENCH_SMALL_BATCH_OPS; ++step) {
        size_t iter = base + step;
        size_t slot_idx = iter % BENCH_MIXED_SLOTS;
        free(slots[slot_idx]);
        size_t size = BENCH_MIXED_CLASSES[(iter + worker_idx) % BENCH_MIXED_CLASS_COUNT];
        uint8_t *ptr = malloc(size);
        if (ptr == NULL) {
            slots[slot_idx] = NULL;
            return BENCH_ERR_ALLOC;
        }
        slots[slot_idx] = ptr;
        ptr[0] = (uint8_t)iter;
        ptr[size - 1] = (uint8_t)worker_idx;
        sum += (uint64_t)ptr[0] + (uint64_t)ptr[size - 1];
    }
    *out_ops = base + BENCH_SMALL_BATCH_OPS;
    *out_sum = sum;
    return BENCH_OK;
}

static bench_status_t bench_run_cra(bench_worker_state_t *state)
{
    assert(state != NULL);
    bench_ctx_t *ctx = state->ctx;
    uint8_t *slots[BENCH_CRA_SLOTS] = { 0 };
    bench_status_t status = bench_sync_start(ctx, bench_prefill_cra(state, slots));

    uint64_t deadline = atomic_load_explicit(&ctx->deadline_ns, memory_order_acquire);
    size_t ops = 0;
    for (size_t batch = 0; status == BENCH_OK && batch < BENCH_MAX_BATCHES; ++batch) {
        status = bench_cra_batch(slots, &ops, &state->checksum, state->worker_idx);
        uint64_t now = 0;
        if (status == BENCH_OK && (bench_now_ns(&now) != BENCH_OK || now >= deadline))
            break;
    }

    bench_status_t stop_status = bench_barrier_wait(&ctx->stop_barrier);
    bench_free_slots(slots, BENCH_CRA_SLOTS);
    state->operations = (uint64_t)ops;
    return status != BENCH_OK ? status : stop_status;
}

static bench_status_t bench_prefill_cra(bench_worker_state_t *state, uint8_t **slots)
{
    assert(state != NULL);
    assert(slots != NULL);

    size_t requested = 0;
    for (size_t i = 0; i < BENCH_CRA_SLOTS; ++i) {
        slots[i] = calloc(1, BENCH_CRA_BASE_BYTES);
        if (slots[i] == NULL)
            return BENCH_ERR_ALLOC;
        slots[i][0] = BENCH_SENTINEL_BYTE;
        requested += BENCH_CRA_BASE_BYTES;
    }
    atomic_fetch_add_explicit(&state->ctx->live_requested_bytes, requested, memory_order_release);
    return BENCH_OK;
}

static bench_status_t bench_cra_batch(uint8_t **slots, size_t *out_ops,
                                      uint64_t *out_sum, size_t worker_idx)
{
    assert(slots != NULL);
    assert(out_ops != NULL);
    assert(out_sum != NULL);

    size_t base = *out_ops;
    for (size_t step = 0; step < BENCH_SMALL_BATCH_OPS; ++step) {
        size_t iter = base + step;
        uint8_t **slot = &slots[iter % BENCH_CRA_SLOTS];
        size_t kind = iter % BENCH_CRA_KINDS;
        bench_status_t status = BENCH_OK;
        if (kind == 0)
            status = bench_cra_calloc(slot, out_sum, iter, worker_idx);
        else if (kind == 1)
            status = bench_cra_realloc(slot, out_sum, iter, worker_idx);
        else
            status = bench_cra_aligned(slot, out_sum, iter, worker_idx);
        if (status != BENCH_OK)
            return status;
    }
    *out_ops = base + BENCH_SMALL_BATCH_OPS;
    return BENCH_OK;
}

static bench_status_t bench_cra_calloc(uint8_t **slot, uint64_t *out_sum,
                                       size_t iter, size_t worker_idx)
{
    assert(slot != NULL);
    assert(out_sum != NULL);
    free(*slot);
    *slot = NULL;

    size_t size = BENCH_CRA_BASE_BYTES *
        (1U + ((iter + worker_idx) % BENCH_CRA_CALLOC_STEPS));
    uint8_t *ptr = calloc(1, size);
    if (ptr == NULL)
        return BENCH_ERR_ALLOC;
    if (ptr[0] != 0 || ptr[size - 1] != 0) {
        free(ptr);
        return BENCH_ERR_VERIFY;
    }
    ptr[0] = (uint8_t)iter;
    ptr[size - 1] = BENCH_SENTINEL_BYTE;
    *slot = ptr;
    *out_sum += (uint64_t)ptr[0];
    return BENCH_OK;
}

static bench_status_t bench_cra_realloc(uint8_t **slot, uint64_t *out_sum,
                                        size_t iter, size_t worker_idx)
{
    assert(slot != NULL);
    assert(out_sum != NULL);
    free(*slot);
    *slot = NULL;

    size_t initial = BENCH_CRA_BASE_BYTES *
        (1U + ((iter + worker_idx) % BENCH_CRA_REALLOC_STEPS));
    uint8_t *ptr = malloc(initial);
    if (ptr == NULL)
        return BENCH_ERR_ALLOC;
    ptr[0] = BENCH_SENTINEL_BYTE;

    size_t grown = initial * BENCH_CRA_GROW_FACTOR;
    uint8_t *next = realloc(ptr, grown);
    if (next == NULL) {
        free(ptr);
        return BENCH_ERR_ALLOC;
    }
    if (next[0] != BENCH_SENTINEL_BYTE) {
        free(next);
        return BENCH_ERR_VERIFY;
    }
    next[grown - 1] = (uint8_t)iter;
    *slot = next;
    *out_sum += (uint64_t)next[grown - 1];
    return BENCH_OK;
}

static bench_status_t bench_cra_aligned(uint8_t **slot, uint64_t *out_sum,
                                        size_t iter, size_t worker_idx)
{
    assert(slot != NULL);
    assert(out_sum != NULL);
    free(*slot);
    *slot = NULL;

    size_t align = BENCH_CRA_ALIGNMENTS[(iter + worker_idx) % BENCH_CRA_ALIGN_COUNT];
    void *aligned = NULL;
    if (posix_memalign(&aligned, align, align) != 0 || aligned == NULL)
        return BENCH_ERR_ALLOC;
    if (((uintptr_t)aligned % align) != 0) {
        free(aligned);
        return BENCH_ERR_VERIFY;
    }
    uint8_t *bytes = (uint8_t *)aligned;
    bytes[0] = (uint8_t)iter;
    bytes[align - 1] = BENCH_SENTINEL_BYTE;
    *slot = bytes;
    *out_sum += (uint64_t)bytes[0];
    return BENCH_OK;
}

static bench_status_t bench_run_cross_thread(bench_worker_state_t *state)
{
    assert(state != NULL);
    bench_ctx_t *ctx = state->ctx;
    size_t out_idx = state->worker_idx;
    size_t in_idx = (state->worker_idx + ctx->cfg.thread_count - 1U) % ctx->cfg.thread_count;
    bench_ring_t *out_ring = &ctx->rings[out_idx];
    bench_ring_t *in_ring = &ctx->rings[in_idx];

    atomic_fetch_add_explicit(&ctx->live_requested_bytes,
                              BENCH_RING_SLOTS * BENCH_CROSS_BYTES, memory_order_release);
    bench_status_t status = bench_sync_start(ctx, BENCH_OK);

    uint64_t deadline = atomic_load_explicit(&ctx->deadline_ns, memory_order_acquire);
    size_t iter = 0;
    for (size_t batch = 0; status == BENCH_OK && batch < BENCH_MAX_BATCHES; ++batch) {
        status = bench_cross_batch(out_ring, in_ring, state, &iter);
        uint64_t now = 0;
        if (status == BENCH_OK && (bench_now_ns(&now) != BENCH_OK || now >= deadline))
            break;
    }

    atomic_fetch_add_explicit(&ctx->producers_done, 1, memory_order_release);
    bench_status_t drain_status = bench_cross_drain(ctx, in_ring, &state->checksum);
    bench_status_t stop_status = bench_barrier_wait(&ctx->stop_barrier);
    if (status != BENCH_OK)
        return status;
    return drain_status != BENCH_OK ? drain_status : stop_status;
}

static bench_status_t bench_cross_batch(bench_ring_t *out_ring, bench_ring_t *in_ring,
                                        bench_worker_state_t *state, size_t *out_iter)
{
    assert(out_ring != NULL);
    assert(in_ring != NULL);
    assert(state != NULL);
    assert(out_iter != NULL);

    size_t iter = *out_iter;
    for (size_t step = 0; step < BENCH_SMALL_BATCH_OPS; ++step) {
        bench_status_t status = bench_cross_step(out_ring, in_ring, state, iter);
        if (status != BENCH_OK)
            return status;
        iter += 1;
    }
    *out_iter = iter;
    return BENCH_OK;
}

static bench_status_t bench_cross_step(bench_ring_t *out_ring, bench_ring_t *in_ring,
                                       bench_worker_state_t *state, size_t iter)
{
    assert(out_ring != NULL);
    assert(in_ring != NULL);
    assert(state != NULL);

    size_t head = atomic_load_explicit(&out_ring->head, memory_order_relaxed);
    size_t tail = atomic_load_explicit(&out_ring->tail, memory_order_acquire);
    if ((head - tail) < BENCH_RING_SLOTS) {
        size_t size = BENCH_CROSS_BYTES +
            ((iter * BENCH_SMALL_STRIDE + state->worker_idx * BENCH_THREAD_STRIDE) %
             BENCH_CROSS_SPAN_BYTES);
        uint8_t *ptr = malloc(size);
        if (ptr == NULL)
            return BENCH_ERR_ALLOC;
        ptr[0] = (uint8_t)iter;
        ptr[size - 1] = BENCH_SENTINEL_BYTE;
        out_ring->entries[head & BENCH_RING_MASK] = ptr;
        atomic_store_explicit(&out_ring->head, head + 1, memory_order_release);
        state->operations += 1;
    }

    size_t in_tail = atomic_load_explicit(&in_ring->tail, memory_order_relaxed);
    size_t in_head = atomic_load_explicit(&in_ring->head, memory_order_acquire);
    if (in_tail < in_head) {
        uint8_t *ptr = (uint8_t *)in_ring->entries[in_tail & BENCH_RING_MASK];
        atomic_store_explicit(&in_ring->tail, in_tail + 1, memory_order_release);
        state->checksum += (uint64_t)ptr[0];
        free(ptr);
    }
    return BENCH_OK;
}

static bench_status_t bench_cross_drain(bench_ctx_t *ctx, bench_ring_t *in_ring,
                                        uint64_t *out_sum)
{
    assert(ctx != NULL);
    assert(in_ring != NULL);
    assert(out_sum != NULL);

    for (size_t spin = 0; spin < BENCH_MAX_DRAIN_ITERS; ++spin) {
        size_t in_tail = atomic_load_explicit(&in_ring->tail, memory_order_relaxed);
        size_t in_head = atomic_load_explicit(&in_ring->head, memory_order_acquire);
        if (in_tail < in_head) {
            uint8_t *ptr = (uint8_t *)in_ring->entries[in_tail & BENCH_RING_MASK];
            atomic_store_explicit(&in_ring->tail, in_tail + 1, memory_order_release);
            *out_sum += (uint64_t)ptr[0];
            free(ptr);
            continue;
        }
        size_t done = atomic_load_explicit(&ctx->producers_done, memory_order_acquire);
        if (done >= ctx->cfg.thread_count)
            return BENCH_OK;
        sched_yield();
    }
    return BENCH_ERR_SYNC;
}

static bench_status_t bench_run_large_reclaim(bench_worker_state_t *state)
{
    assert(state != NULL);
    bench_ctx_t *ctx = state->ctx;
    uint8_t *slots[BENCH_LARGE_SLOTS] = { 0 };
    bench_status_t status = bench_sync_start(ctx, bench_prefill_large(state, slots));

    uint64_t deadline = atomic_load_explicit(&ctx->deadline_ns, memory_order_acquire);
    size_t ops = 0;
    for (size_t batch = 0; status == BENCH_OK && batch < BENCH_MAX_BATCHES; ++batch) {
        status = bench_large_batch(slots, &ops, &state->checksum, state->worker_idx);
        uint64_t now = 0;
        if (status == BENCH_OK && (bench_now_ns(&now) != BENCH_OK || now >= deadline))
            break;
    }

    bench_status_t stop_status = bench_barrier_wait(&ctx->stop_barrier);
    bench_free_slots(slots, BENCH_LARGE_SLOTS);
    state->operations = (uint64_t)ops;
    return status != BENCH_OK ? status : stop_status;
}

static bench_status_t bench_prefill_large(bench_worker_state_t *state, uint8_t **slots)
{
    assert(state != NULL);
    assert(slots != NULL);

    size_t requested = 0;
    for (size_t i = 0; i < BENCH_LARGE_SLOTS; ++i) {
        size_t size = BENCH_LARGE_CLASSES[(i + state->worker_idx) % BENCH_LARGE_CLASS_COUNT];
        slots[i] = malloc(size);
        if (slots[i] == NULL)
            return BENCH_ERR_ALLOC;
        state->checksum += bench_touch_pages(slots[i], size, (uint8_t)i);
        requested += size;
    }
    atomic_fetch_add_explicit(&state->ctx->live_requested_bytes, requested, memory_order_release);
    return BENCH_OK;
}

static bench_status_t bench_large_batch(uint8_t **slots, size_t *out_ops,
                                        uint64_t *out_sum, size_t worker_idx)
{
    assert(slots != NULL);
    assert(out_ops != NULL);
    assert(out_sum != NULL);

    size_t base = *out_ops;
    uint64_t sum = *out_sum;
    for (size_t step = 0; step < BENCH_LARGE_BATCH_OPS; ++step) {
        size_t iter = base + step;
        size_t slot_idx = iter % BENCH_LARGE_SLOTS;
        free(slots[slot_idx]);
        size_t size = BENCH_LARGE_CLASSES[(iter + worker_idx) % BENCH_LARGE_CLASS_COUNT];
        uint8_t *ptr = malloc(size);
        if (ptr == NULL) {
            slots[slot_idx] = NULL;
            return BENCH_ERR_ALLOC;
        }
        slots[slot_idx] = ptr;
        sum += bench_touch_pages(ptr, size, (uint8_t)iter);
    }
    *out_ops = base + BENCH_LARGE_BATCH_OPS;
    *out_sum = sum;
    return BENCH_OK;
}

static void bench_free_slots(uint8_t **slots, size_t count)
{
    assert(slots != NULL);
    for (size_t i = 0; i < count; ++i) {
        free(slots[i]);
        slots[i] = NULL;
    }
}

static void bench_print_report(const bench_cfg_t *cfg, const bench_report_t *report)
{
    assert(cfg != NULL);
    assert(report != NULL);

    double elapsed = (double)report->elapsed_ns;
    double ops = (double)report->operations;
    double ops_per_sec = ops * (double)BENCH_NS_PER_SEC / elapsed;
    double latency_ns = ops > 0.0 ? elapsed / ops : 0.0;
    double frag = report->live_requested_bytes == 0
        ? 0.0
        : (double)report->live_rss_delta_bytes / (double)report->live_requested_bytes;

    printf("workload=%s threads=%zu duration_ms=%llu operations=%llu elapsed_ns=%llu "
           "ops_per_second=%.2f latency_ns=%.2f peak_rss_kib=%ld "
           "live_requested_bytes=%llu live_rss_delta_bytes=%llu "
           "fragmentation_ratio=%.4f checksum=%llu\n",
           BENCH_WORKLOADS[cfg->workload].name,
           cfg->thread_count,
           (unsigned long long)cfg->duration_ms,
           (unsigned long long)report->operations,
           (unsigned long long)report->elapsed_ns,
           ops_per_sec,
           latency_ns,
           report->peak_rss_kib,
           (unsigned long long)report->live_requested_bytes,
           (unsigned long long)report->live_rss_delta_bytes,
           frag,
           (unsigned long long)report->checksum);
}
