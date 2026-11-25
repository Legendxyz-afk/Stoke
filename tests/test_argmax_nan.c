/* tests/test_argmax_nan.c -- audit E-034:
 *   argmax_avx2 must return the identical index to scalar argmax when a NaN
 *   sits anywhere in the array, including past index 0 followed by non-NaNs.
 */
#include "common.h"

#include "kernels/kernels.h"
#include "kernels/simd.h"

#include <math.h>
#include <stdbool.h>
#include <stdio.h>

static int checks = 0, failures = 0;

static void ok(const char* what, bool cond) {
    checks++;
    if (!cond) { failures++; printf("  FAIL: %s\n", what); }
}

int main(void) {
    /* The twin may only be CALLED where the dispatcher would call it
     * (simd.h: "CALLERS MUST CHECK kernels_cpu_has_avx_vnni()"); elsewhere it
     * is an illegal instruction, not a failed check. Refused loudly, as
     * test_simd does, rather than skipped: a box that cannot run this cannot
     * vouch for E-034 either (2026-11-25 audit, G-16). */
    if (!kernels_cpu_has_avx_vnni()) {
        printf("test_argmax_nan: FAIL -- this CPU has no AVX-VNNI, so "
               "argmax_avx2 is never dispatched here and cannot be tested\n");
        return 1;
    }

    /* Case 1: max at 8, NaN in same lane at 16, non-NaN at 24. */
    {
        f32 a[32];
        for (int i = 0; i < 32; i++) a[i] = 1.0f;
        a[8]  = 5.0f;
        a[16] = NAN;
        u32 s = argmax(a, 32);
        u32 v = argmax_avx2(a, 32);
        ok("NaN in lane 0 after max matches scalar (8)", s == 8u && v == s);
    }

    /* Case 2: NaN at index 0 -> 0 on both. */
    {
        f32 a[32];
        for (int i = 0; i < 32; i++) a[i] = 1.0f;
        a[0] = NAN;
        a[9] = 5.0f;
        u32 s = argmax(a, 32);
        u32 v = argmax_avx2(a, 32);
        ok("leading NaN matches scalar (0)", s == 0u && v == s);
    }

    /* Case 3: NaN in tail (>= n - (n % 8)). */
    {
        f32 a[35];
        for (int i = 0; i < 35; i++) a[i] = 1.0f;
        a[5]  = 5.0f;
        a[33] = NAN;
        u32 s = argmax(a, 35);
        u32 v = argmax_avx2(a, 35);
        ok("tail NaN matches scalar (5)", s == 5u && v == s);
    }

    printf("test_argmax_nan: %d/%d checks passed\n", checks - failures, checks);
    return failures ? 1 : 0;
}
