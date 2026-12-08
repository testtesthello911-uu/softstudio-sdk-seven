// E-model MOS estimate — see resipsip_mos.h. Fresh code (SDK 7
// Wave 2); formula + clamps match SDK 6 JainMos.java so the two
// SDKs' MOS numbers are comparable. Only math.h is used.
#include "resipsip_mos.h"

#include <math.h>
#include <stdio.h>

double resip_mos_estimate(double loss_pct, double jitter_ms, double rtt_ms)
{
    double loss, jitter, rtt, d, id, ie_eff, r, mos;
    /* Unknown RTT is treated as 50 ms (the SDK 6 assumption). */
    loss = loss_pct < 0 ? 0 : loss_pct;
    jitter = jitter_ms < 0 ? 0 : jitter_ms;
    rtt = rtt_ms < 0 ? 50.0 : rtt_ms;
    /* One-way delay: half the RTT + the jitter-buffer depth. */
    d = rtt / 2.0 + jitter;
    id = 0.024 * d;
    if (d > 177.3) id += 0.11 * (d - 177.3);
    /* Equipment impairment from packet loss (Opus-like curve). */
    ie_eff = 30.0 * log(1.0 + 15.0 * loss / 100.0);
    r = 93.2 - id - ie_eff;
    if (r < 0) r = 0;
    if (r > 100) r = 100;
    mos = 1.0 + 0.035 * r + 7e-6 * r * (r - 60.0) * (100.0 - r);
    if (mos < 1.0) mos = 1.0;
    if (mos > 4.5) mos = 4.5;
    return mos;
}

int resip_mos_format(int64_t lost, int64_t expected, double jitter_ms,
                     double rtt_ms, char* buf, int cap)
{
    double loss_pct, mos;
    if (!buf || cap <= 0) return -1;
    loss_pct = expected > 0 ? 100.0 * (double)lost / (double)expected : 0;
    mos = resip_mos_estimate(loss_pct, jitter_ms, rtt_ms);
    snprintf(buf, (size_t)cap, "loss=%lld;jitter=%.1f;rtt=%.1f;mos=%.2f",
             (long long)lost, jitter_ms, rtt_ms, mos);
    return 0;
}
