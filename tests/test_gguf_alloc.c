/* tests/test_gguf_alloc.c -- what gguf_open asks the allocator for before it
 * has read a single record. Audit 2026-11-12, E-028 item 12.
 *
 * A GGUF header states how many metadata pairs and tensor records follow, and
 * the loader sized both arrays from those two numbers up front. The only check
 * on them is that the rest of the file could hold that many records at their
 * smallest (13 bytes a pair, 24 a tensor), and an in-memory record is several
 * times that, so a header claiming the most the file allows had the loader
 * ask for about 5.5 times the file's size in pairs -- and then fail at the
 * very first record, which never existed. The arrays now grow as records are
 * read, so what is asked for follows what is actually there.
 *
 * ▶ HOW IT IS SEEN: this binary is linked with the allocator WRAPPED
 * (-Wl,--wrap=..., the Makefile's rule for this file), so every call the
 * library objects make to calloc / realloc / malloc passes through the
 * counters below on its way to the real one. The largest single request made
 * during the open is the number under test; nothing about the allocator's
 * own bookkeeping, the OS or overcommit is involved.
 */
#include "common.h"

#include "gguf.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "test.h"

void* __real_calloc(size_t n, size_t size);
void* __real_realloc(void* p, size_t size);
void* __real_malloc(size_t size);

static size_t g_largest; /* the biggest single request since the last reset */

static void note(size_t bytes) {
    if (bytes > g_largest) g_largest = bytes;
}

void* __wrap_calloc(size_t n, size_t size) {
    note(size && n > SIZE_MAX / size ? SIZE_MAX : n * size);
    return __real_calloc(n, size);
}
void* __wrap_realloc(void* p, size_t size) {
    note(size);
    return __real_realloc(p, size);
}
void* __wrap_malloc(size_t size) {
    note(size);
    return __real_malloc(size);
}

#define HOSTILE_BYTES ((size_t)4 << 20) /* 4 MiB */

static void put_u32(unsigned char* p, u32 v) {
    for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}
static void put_u64(unsigned char* p, u64 v) {
    for (int i = 0; i < 8; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* Writes a 4 MiB GGUF whose header claims as many pairs (or tensors) as the
 * file could hold at their smallest, and whose FIRST record states a length
 * longer than the file, so the open fails on reading it. Returns the path. */
static const char* write_hostile(const char* name, int claim_tensors) {
    static char path[512];
    const char* dir = getenv("TEMP");
    if (!dir || !*dir) dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = "/tmp";
    snprintf(path, sizeof path, "%s/%s", dir, name);

    unsigned char* b = (unsigned char*)__real_calloc(1, HOSTILE_BYTES);
    if (!b) return NULL;
    memcpy(b, "GGUF", 4);
    put_u32(b + 4, 3);
    u64 rest = HOSTILE_BYTES - 24;
    put_u64(b + 8, claim_tensors ? rest / 24 : 0);  /* tensor_count */
    put_u64(b + 16, claim_tensors ? 0 : rest / 13); /* metadata_kv_count */
    /* The first record's length field (a pair's key, or a tensor's name):
     * far past the end of the file. */
    put_u64(b + 24, (u64)1 << 40);

    FILE* f = fopen(path, "wb");
    size_t w = f ? fwrite(b, 1, HOSTILE_BYTES, f) : 0;
    if (f) fclose(f);
    free(b);
    return w == HOSTILE_BYTES ? path : NULL;
}

/* Opens `path` under a trap (the open must fail) and returns the largest
 * single allocation it asked for. */
static size_t largest_request_opening(const char* path, int* trapped) {
    g_largest = 0;
    *trapped  = 0;
    StokeTrap trap;
    stoke_trap_push(&trap);
    if (STOKE_TRAP_ARMED(trap)) {
        GgufFile* f = gguf_open(path);
        stoke_trap_pop(&trap);
        gguf_close(f);
    } else {
        *trapped = 1;
    }
    return g_largest;
}

static void check(const char* name, int claim_tensors) {
    const char* path = write_hostile(name, claim_tensors);
    ASSERT_TRUE(path != NULL);
    if (!path) return;
    int    trapped;
    size_t got = largest_request_opening(path, &trapped);
    remove(path);
    ASSERT_TRUE(trapped); /* the first record cannot be read */
    /* A quarter of the file is a wide margin over anything a loader that
     * has read nothing yet should need; the up-front arrays asked for
     * several times the whole file. */
    if (got >= HOSTILE_BYTES / 4) {
        fprintf(stderr,
                "  %s: the open asked for %zu bytes at once, for a %zu-byte "
                "file it failed to read the first record of\n",
                name, got, HOSTILE_BYTES);
    }
    ASSERT_TRUE(got < HOSTILE_BYTES / 4);
}

TEST(a_hostile_pair_count_is_not_allocated_before_the_pairs_are_read) {
    check("stoke_test_hostile_kv_count.gguf", 0);
}

TEST(a_hostile_tensor_count_is_not_allocated_before_the_tensors_are_read) {
    check("stoke_test_hostile_tensor_count.gguf", 1);
}

/* The wrap must be live, or both tests above pass against any loader: an
 * open of a real file asks for SOMETHING, and only a counting allocator
 * can have seen it. */
TEST(the_allocator_wrap_is_live) {
    int    trapped;
    size_t got = largest_request_opening("tests/data/valid_minimal.gguf", &trapped);
    ASSERT_TRUE(!trapped);
    ASSERT_TRUE(got > 0);
}
