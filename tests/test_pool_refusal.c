/* tests/test_pool_refusal.c -- 2026-11-25 audit, G-01.
 *
 * A pool refusal must not leave the pool's lifecycle mutex locked. Gemini's
 * 0ad36d5 made pool_acquire() take g_life_mu and pool_start_locked() fatal()
 * under it (n_threads > 1024, a failed pthread_create); under a trap the
 * longjmp skipped the unlock, so the NEXT stoke_open / stoke_close /
 * pool_threads() blocked forever.
 *
 * Each case does the refusal, then asks the pool for something from ANOTHER
 * thread and waits a bounded time for it to return: a deadlock is a failed
 * check, not a hung test run.
 */
#include "common.h"

#include "pool.h"
#include "stoke.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
static void sleep_ms(unsigned ms) { Sleep(ms); }
#else
#include <time.h>
static void sleep_ms(unsigned ms) {
    struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
    nanosleep(&ts, NULL);
}
#endif

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

static atomic_int g_returned;

static void* open_again(void* arg) {
    (void)arg;
    stoke_open_opts o;
    memset(&o, 0, sizeof o);
    o.size      = sizeof o;
    o.n_threads = 2;
    stoke_engine* e = stoke_open("tests/data/no-such-model-file.gguf", &o);
    if (e) stoke_close(e);
    atomic_store(&g_returned, 1);
    return NULL;
}

static void* threads_again(void* arg) {
    (void)arg;
    (void)pool_threads();
    atomic_store(&g_returned, 1);
    return NULL;
}

/* Runs `fn` on its own thread; true if it returned within ~10 s. */
static bool returns_in_time(void* (*fn)(void*)) {
    atomic_store(&g_returned, 0);
    pthread_t t;
    if (pthread_create(&t, NULL, fn, NULL) != 0) return false;
    for (int i = 0; i < 200 && !atomic_load(&g_returned); i++) sleep_ms(50);
    if (!atomic_load(&g_returned)) return false; /* left blocked: exit ends it */
    pthread_join(t, NULL);
    return true;
}

int main(void) {
    /* 1. Through the ABI, the way an embedder reaches it. */
    stoke_open_opts o;
    memset(&o, 0, sizeof o);
    o.size      = sizeof o;
    o.n_threads = 2000;
    stoke_engine* e = stoke_open("tests/data/no-such-model-file.gguf", &o);
    ok("stoke_open refuses n_threads 2000", e == NULL);
    ok("the message names n_threads", strstr(stoke_last_error(), "n_threads") != NULL);
    if (e) stoke_close(e);
    ok("a second stoke_open on another thread returns (no lock left held)",
       returns_in_time(open_again));
    if (failures) {
        printf("test_pool_refusal: %d/%d checks passed\n", checks - failures, checks);
        return 1; /* the pool may be wedged: case 2 would only hang again */
    }

    /* 2. The pool itself, past stoke_open's own check: a refused acquire under
     * a trap must leave the lock free and the refcount untouched. */
    StokeTrap trap;
    stoke_trap_push(&trap);
    if (STOKE_TRAP_ARMED(trap)) {
        pool_acquire(POOL_MAX_THREADS + 1u);
        stoke_trap_pop(&trap);
        ok("pool_acquire(1025) should have trapped", false);
    } else {
        ok("pool_acquire(1025) trapped", true);
        ok("its message names the count", strstr(stoke_errmsg, "1025") != NULL);
    }
    ok("pool_threads() on another thread returns after the refusal",
       returns_in_time(threads_again));
    ok("the refused acquire left no pool running", pool_threads() == 1u);
    pool_acquire(2);
    ok("a valid acquire afterwards starts the pool", pool_threads() == 2u);
    pool_release();
    ok("and its release stops it", pool_threads() == 1u);

    printf("test_pool_refusal: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
