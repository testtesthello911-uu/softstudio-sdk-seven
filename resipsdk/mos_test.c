// mos_test.c — host unit test for resipsip_mos.c (Wave 2, W2 §5/§7 T8).
// E-model MOS: clean > 4.0, bad < 3.0, SDK 6 cross-checks (5% loss +
// RTT 50 ms -> ~3.83, 10% -> ~3.32, BEST JB target 30 ms), profile
// ordering (BEST >= HIGH >= MEDIUM >= LOW at the same loss), clamps,
// formatStats string. Expected values computed from the formula in
// resipsip_mos.h (verified by hand in Python before writing the test:
// clean 4.38, 5%/30ms 3.83, 10%/30ms 3.32, bad 30%/300ms 1.76).
// Pure C, no deps. Exit 0 = ALL PASSED.
#include <math.h>
#include <stdio.h>
#include <string.h>

#include "resipsip_mos.h"

static int failures = 0;
static void check(const char* what, int cond)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

static int near(double got, double want, double tol)
{
    return fabs(got - want) <= tol;
}

int main(void)
{
    double clean, mos5, mos10, bad, m;

    clean = resip_mos_estimate(0.0, 40.0, 50.0);
    printf("mos clean (0%%, jb 40, rtt 50) = %.2f (target >= 4.30)\n", clean);
    check("mos clean > 4.0", clean > 4.0);
    check("mos clean >= 4.30 target", clean >= 4.30);
    check("mos clean ~4.38", near(clean, 4.38, 0.02));

    /* SDK 6 cross-checks (BEST JB target 30 ms, RTT 50 ms). */
    mos5 = resip_mos_estimate(5.0, 30.0, 50.0);
    printf("mos 5%% loss (jb 30, rtt 50) = %.2f (SDK6 3.83, target >= 3.80)\n", mos5);
    check("mos 5% ~3.83 +-0.05", near(mos5, 3.83, 0.05));
    check("mos 5% >= 3.80 target", mos5 >= 3.80);
    mos10 = resip_mos_estimate(10.0, 30.0, 50.0);
    printf("mos 10%% loss (jb 30, rtt 50) = %.2f (SDK6 3.32, target >= 3.30)\n", mos10);
    check("mos 10% ~3.32 +-0.05", near(mos10, 3.32, 0.05));
    check("mos 10% >= 3.30 target", mos10 >= 3.30);

    bad = resip_mos_estimate(30.0, 60.0, 300.0);
    printf("mos bad (30%%, jb 60, rtt 300) = %.2f\n", bad);
    check("mos bad < 3.0", bad < 3.0);
    check("mos bad ~1.76", near(bad, 1.76, 0.05));
    check("mos worst ~1.0", resip_mos_estimate(50.0, 60.0, 500.0) < 1.5);

    /* Ordering: more loss / more delay / deeper buffer = worse MOS. */
    check("mos ordering loss", resip_mos_estimate(0, 40, 50) > resip_mos_estimate(5, 40, 50) &&
                               resip_mos_estimate(5, 40, 50) > resip_mos_estimate(10, 40, 50));
    check("mos ordering rtt", resip_mos_estimate(5, 40, 50) > resip_mos_estimate(5, 40, 300));
    /* Profile ordering at the same loss (JB target LOW 60 / MEDIUM 50
     * / HIGH 40 / BEST 30): BEST >= HIGH >= MEDIUM >= LOW. */
    {
        double lo = resip_mos_estimate(5.0, 60.0, 50.0);
        double me = resip_mos_estimate(5.0, 50.0, 50.0);
        double hi = resip_mos_estimate(5.0, 40.0, 50.0);
        double be = resip_mos_estimate(5.0, 30.0, 50.0);
        printf("mos 5%% profile LOW=%.2f MED=%.2f HIGH=%.2f BEST=%.2f\n", lo, me, hi, be);
        check("mos profile ordering 5%", be >= hi && hi >= me && me >= lo);
        lo = resip_mos_estimate(10.0, 60.0, 50.0);
        me = resip_mos_estimate(10.0, 50.0, 50.0);
        hi = resip_mos_estimate(10.0, 40.0, 50.0);
        be = resip_mos_estimate(10.0, 30.0, 50.0);
        check("mos profile ordering 10%", be >= hi && hi >= me && me >= lo);
    }

    /* Unknown RTT (-1) is treated as 50 ms. */
    m = resip_mos_estimate(0.0, 40.0, -1.0);
    check("mos unknown rtt == rtt 50", near(m, clean, 0.001));
    /* Clamps: MOS never leaves 1.0..4.5, even for absurd inputs. */
    check("mos clamp top", resip_mos_estimate(0, 0, 0) <= 4.5);
    check("mos clamp bottom", resip_mos_estimate(100, 200, 2000) >= 1.0);
    check("mos negative loss treated as 0",
          near(resip_mos_estimate(-5, 40, 50), clean, 0.001));
    check("mos negative jitter treated as 0",
          near(resip_mos_estimate(0, -10, 50), resip_mos_estimate(0, 0, 50), 0.001));

    /* formatStats string shape (JainMos.formatStats parity). */
    {
        char buf[128];
        check("mos format ok", resip_mos_format(5, 100, 40.0, 50.0, buf, sizeof(buf)) == 0);
        printf("mos format: %s\n", buf);
        check("mos format loss=5", strstr(buf, "loss=5;") != NULL);
        check("mos format mos=3.82", strstr(buf, "mos=3.82") != NULL);
        check("mos format no expected -> loss 0",
              resip_mos_format(0, 0, 40.0, 50.0, buf, sizeof(buf)) == 0 &&
              strstr(buf, "mos=4.38") != NULL);
        check("mos format NULL fails", resip_mos_format(0, 0, 40, 50, NULL, 0) != 0);
        check("mos format unknown rtt printed -1",
              resip_mos_format(0, 100, 40.0, -1.0, buf, sizeof(buf)) == 0 &&
              strstr(buf, "rtt=-1.0") != NULL);
    }

    if (failures == 0) printf("mos_test: ALL PASSED\n");
    else printf("mos_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
