package com.softstudio.resipsip;

/**
 * E-model MOS estimate (SDK 7 Wave 2, W2 §5) — the Java mirror of
 * resipsip_mos.c: same formula, same clamps, so the app side and the
 * native side agree on the same RTCP stats. Usable without an engine
 * (feed it RTCP loss/jitter/RTT from anywhere).
 *
 * <p>Honest limit: this is an E-model <em>estimate</em> (ITU-T G.107
 * simplified), not a PESQ/POLQA lab MOS. The Ie-eff curve is the
 * Opus-like curve SDK 6's JainMos uses; codec-specific Ie values
 * (G.113 table) are Wave 3 work. The {@code jitterMs} input is the
 * jitter-buffer depth/target in ms (d = RTT/2 + jb target), not the
 * RTCP interarrival jitter. An unknown RTT (rttMs &lt; 0) is treated
 * as 50 ms, the SDK 6 assumption.
 */
public final class ResipMos {

    private ResipMos() {}

    /**
     * Estimates MOS from loss (percent), jitter-buffer depth (ms) and
     * RTT (ms). Perfect conditions give ~4.41; bad conditions ~1.95.
     * Result is clamped to 1.0..4.5.
     */
    public static double estimateMos(double lossPercent, double jitterMs, double rttMs) {
        double loss = Math.max(0, lossPercent);
        double jitter = Math.max(0, jitterMs);
        double rtt = rttMs < 0 ? 50.0 : Math.max(0, rttMs);
        // One-way delay: half the RTT + the jitter buffer depth.
        double d = rtt / 2.0 + jitter;
        double id = 0.024 * d;
        if (d > 177.3) id += 0.11 * (d - 177.3);
        // Equipment impairment from packet loss (Opus-like curve).
        double ieEff = 30.0 * Math.log(1.0 + 15.0 * loss / 100.0);
        double r = 93.2 - id - ieEff;
        if (r < 0) r = 0;
        if (r > 100) r = 100;
        double mos = 1.0 + 0.035 * r + 7e-6 * r * (r - 60.0) * (100.0 - r);
        if (mos < 1.0) mos = 1.0;
        if (mos > 4.5) mos = 4.5;
        return mos;
    }

    /** Formats RTCP stats as "loss=&lt;pkts&gt;;jitter=&lt;ms&gt;;rtt=&lt;ms&gt;;mos=&lt;x.xx&gt;". */
    public static String formatStats(long lostPackets, long totalExpected, double jitterMs, double rttMs) {
        double lossPct = totalExpected > 0 ? 100.0 * lostPackets / totalExpected : 0;
        double mos = estimateMos(lossPct, jitterMs, rttMs);
        return "loss=" + lostPackets + ";jitter=" + String.format("%.1f", jitterMs)
                + ";rtt=" + String.format("%.1f", rttMs)
                + ";mos=" + String.format("%.2f", mos);
    }
}
