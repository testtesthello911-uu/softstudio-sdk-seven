// E-model MOS estimate (SDK 7 Wave 2, W2 §5).
//
// Fresh C code following the *formula* of SDK 6's JainMos.java
// (ITU-T G.107 simplified: R = 93.2 - Id - Ie-eff, MOS clamp
// 1.0..4.5) — same formula, same clamps, so SDK 6 and SDK 7 MOS
// numbers are comparable. Pure C (only math.h), no dependencies.
//
// Honest limit: this is an E-model *estimate* from RTCP loss /
// jitter-buffer depth / RTT — not a PESQ/POLQA lab MOS. The Ie-eff
// curve here is the Opus-like curve SDK 6 uses; codec-specific Ie
// values (ITU-T G.113 table, e.g. G.711/G.729) are Wave 3 work.
// The `jitter_ms` input is the jitter-buffer depth/target in ms
// (W2 §5.1: d = RTT/2 + jb target), not the RTCP interarrival
// jitter. An unknown RTT (rtt_ms < 0) is treated as 50 ms, the
// SDK 6 assumption, and documented wherever it is used.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* MOS estimate, 1.0..4.5, from loss percent (0..100), jitter-buffer
 * depth ms, and RTT ms (rtt_ms < 0 = unknown, treated as 50 ms). */
double resip_mos_estimate(double loss_pct, double jitter_ms, double rtt_ms);

/* Format RTCP stats the JainMos.formatStats way:
 * "loss=<n>;jitter=<x.x>;rtt=<x.x>;mos=<x.xx>". loss_pct is derived
 * from lost/expected (0 when expected <= 0). rtt_ms is printed as
 * passed (so -1 stays visible as "unknown") while the MOS itself
 * uses the 50 ms assumption for rtt_ms < 0. Returns 0 on success,
 * -1 on a NULL buffer / cap <= 0. */
int resip_mos_format(int64_t lost, int64_t expected, double jitter_ms,
                     double rtt_ms, char* buf, int cap);

#ifdef __cplusplus
}
#endif
