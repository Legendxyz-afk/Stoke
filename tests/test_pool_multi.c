/* tests/test_pool_multi.c -- audit E-009:
 *   Two threads dispatching pool_for_rows concurrently must be serialized
 *   without corrupting g_job or hanging; pool_acquire/pool_release refcount
 *   must keep the pool alive until the last engine closes.
 */
#include "common.h"

#include "pool.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

#define N_ROWS 4096u
#define N_ITERS 200u

typedef struct {
    u32* buf;
    u32  delta;
} WorkCtx;

static void add_delta(void* ctx, u64 s, u64 e) {
    WorkCtx* w = (WorkCtx*)ctx;
    for (u64 i = s; i < e; i++) w->buf[i] += w->delta;
}

static void* worker_dispatch(void* p) {
    WorkCtx* w = (WorkCtx*)p;
    for (u32 it = 0; it < N_ITERS; it++) {
        pool_for_rows(N_ROWS, add_delta, w);
    }
    return NULL;
}

int main(void) {
    pool_start(4);

    static u32 buf_a[N_ROWS];
    static u32 buf_b[N_ROWS];
    memset(buf_a, 0, sizeof buf_a);
    memset(buf_b, 0, sizeof buf_b);

    WorkCtx wa = {buf_a, 1u};
    WorkCtx wb = {buf_b, 2u};

    pthread_t t1, t2;
    pthread_create(&t1, NULL, worker_dispatch, &wa);
    pthread_create(&t2, NULL, worker_dispatch, &wb);
    pthread_join(t1, NULL);
    pthread_join(t2, NULL);

    u32 bad_a = 0, bad_b = 0;
    for (u32 i = 0; i < N_ROWS; i++) {
        if (buf_a[i] != N_ITERS * 1u) bad_a++;
        if (buf_b[i] != N_ITERS * 2u) bad_b++;
    }
    ok("concurrent pool_for_rows A exact", bad_a == 0u);
    ok("concurrent pool_for_rows B exact", bad_b == 0u);

    pool_stop();

    /* Refcount lifecycle (pool_acquire / pool_release). */
    pool_acquire(4);
    ok("first acquire starts 4 threads", pool_threads() == 4u);
    pool_acquire(2);
    ok("second acquire keeps 4 threads without tearing down", pool_threads() == 4u);
    pool_release();
    ok("first release keeps pool alive at 4 threads", pool_threads() == 4u);
    pool_release();
    ok("last release stops pool (threads == 1)", pool_threads() == 1u);

    printf("test_pool_multi: %d/%d checks passed (bad_a=%u bad_b=%u)\n",
           checks - failures, checks, bad_a, bad_b);
    return failures ? 1 : 0;
}
