/* Host voice-quality test for the reSIProcate AAR phase (same test as the
 * pjsip-builder / belle-sip AARs — the codec under test is identical).
 * Standalone Opus 1.5.2 loopback test (no Android needed):
 *  - encodes 48 kHz mono frames at several bitrates, reports bytes per 20 ms frame
 *  - decodes them back, measures round-trip error
 *  - simulates 10% packet loss and compares in-band FEC recovery vs plain PLC
 * Prints the measured numbers and "ALL PASSED (0 failures)" on success.
 * Build: gcc -O2 -o voice_test_opus voice_test_opus.c -I<opus-src>/include -I<opus-build> <opus-build>/libopus.a -lm
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <opus.h>

#define SR 48000
#define FRAME 960            /* 20 ms at 48 kHz */
#define NFRAMES 100          /* 2 seconds of audio */
#define NTRIALS 8

static int failures = 0;
static int codec_lag = 0;  /* measured once on the clean round-trip decode */

static void gen_audio(float *pcm) {
    for (int i = 0; i < NFRAMES * FRAME; i++) {
        double t = (double)i / SR;
        double s = 0.6 * sin(2.0 * M_PI * 440.0 * t)
                 + 0.3 * sin(2.0 * M_PI * 880.0 * t + 1.0)
                 + 0.1 * sin(2.0 * M_PI * 123.0 * t + 2.0);
        pcm[i] = (float)s;
    }
}

static void f2s(const float *in, opus_int16 *out, int n) {
    for (int i = 0; i < n; i++) {
        float v = in[i];
        if (v > 1.0f) v = 1.0f;
        if (v < -1.0f) v = -1.0f;
        out[i] = (opus_int16)(v * 32767.0f);
    }
}

static void s2f(const opus_int16 *in, float *out, int n) {
    for (int i = 0; i < n; i++) out[i] = in[i] / 32767.0f;
}

static double err_energy(const float *a, const float *b, int n) {
    double e = 0.0;
    for (int i = 0; i < n; i++) {
        double d = (double)a[i] - (double)b[i];
        e += d * d;
    }
    return e;
}

/* Opus delays the decoded signal (encoder lookahead + resampling, ~38 ms
 * at 48 kHz for this signal). A sample-aligned comparison therefore measures
 * phase error, not codec quality. Find the lag by cross-correlation, then
 * compare the aligned signals. */
static int find_lag(const float *orig, const float *dec, int n) {
    double best = -1e30;
    int bestlag = 0;
    for (int L = 0; L <= 4000; L++) {
        double c = 0.0, e1 = 0.0, e2 = 0.0;
        for (int i = 4000; i < 20000 && i + L < n; i++) {
            c += (double)orig[i] * dec[i + L];
            e1 += (double)orig[i] * orig[i];
            e2 += (double)dec[i + L] * dec[i + L];
        }
        double nc = c / sqrt(e1 * e2);
        if (nc > best) { best = nc; bestlag = L; }
    }
    printf("codec delay (cross-correlation lag): %d samples (%.1f ms)\n",
           bestlag, bestlag * 1000.0 / SR);
    return bestlag;
}

int main(void) {
    int err;
    printf("opus version: %s\n", opus_get_version_string());

    float *orig = malloc(sizeof(float) * NFRAMES * FRAME);
    opus_int16 *in16 = malloc(sizeof(opus_int16) * NFRAMES * FRAME);
    float *dec = malloc(sizeof(float) * NFRAMES * FRAME);
    opus_int16 *out16 = malloc(sizeof(opus_int16) * FRAME);
    unsigned char *pkts = malloc(NFRAMES * 4000);
    int *lens = malloc(sizeof(int) * NFRAMES);
    if (!orig || !in16 || !dec || !out16 || !pkts || !lens) { printf("FAILED: malloc\n"); return 1; }
    gen_audio(orig);
    f2s(orig, in16, NFRAMES * FRAME);

    /* ---- bitrate profiles: bytes per 20 ms frame ---- */
    struct { const char *name; int bps; } prof[] = {
        {"low", 16000}, {"normal", 24000}, {"high", 40000},
        {"best", 64000}, {"auto(start)", 48000}, {"fixed8k", 8000},
    };
    printf("bytes per 20 ms:");
    for (size_t p = 0; p < sizeof(prof) / sizeof(prof[0]); p++) {
        OpusEncoder *enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
        if (err != OPUS_OK) { printf(" FAILED: encoder create (%s)\n", opus_strerror(err)); failures++; continue; }
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(prof[p].bps));
        opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
        long total = 0;
        for (int f = 0; f < NFRAMES; f++) {
            int n = opus_encode(enc, in16 + f * FRAME, FRAME, pkts + f * 4000, 4000);
            if (n < 0) { printf(" FAILED: encode (%s)\n", opus_strerror(n)); failures++; break; }
            lens[f] = n;
            total += n;
        }
        printf(" %s %ld", prof[p].name, total / NFRAMES);
        opus_encoder_destroy(enc);
    }
    /* best capped to 20k bitrate */
    {
        OpusEncoder *enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(20000));
        long total = 0;
        for (int f = 0; f < NFRAMES; f++) {
            int n = opus_encode(enc, in16 + f * FRAME, FRAME, pkts + f * 4000, 4000);
            if (n < 0) { failures++; break; }
            total += n;
        }
        printf(" best capped to 20k %ld\n", total / NFRAMES);
        opus_encoder_destroy(enc);
    }

    /* ---- round-trip decode check at 48 kbit/s ---- */
    {
        OpusEncoder *enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
        opus_encoder_ctl(enc, OPUS_SET_BITRATE(48000));
        for (int f = 0; f < NFRAMES; f++)
            lens[f] = opus_encode(enc, in16 + f * FRAME, FRAME, pkts + f * 4000, 4000);
        opus_encoder_destroy(enc);
        OpusDecoder *d = opus_decoder_create(SR, 1, &err);
        for (int f = 0; f < NFRAMES; f++) {
            int n = opus_decode(d, pkts + f * 4000, lens[f], out16, FRAME, 0);
            if (n != FRAME) { printf("FAILED: decode frame %d returned %d\n", f, n); failures++; break; }
            s2f(out16, dec + f * FRAME, FRAME);
        }
        opus_decoder_destroy(d);
        int lag = find_lag(orig, dec, NFRAMES * FRAME);
        codec_lag = lag;  /* same encoder/decoder settings in every trial: one lag fits all */
        int n = NFRAMES * FRAME - lag;
        double e = 0.0;
        for (int i = 0; i < n; i++) {
            double dd = (double)orig[i] - (double)dec[i + lag];
            e += dd * dd;
        }
        e /= n;
        printf("round-trip mean squared error per sample (delay-aligned): %.6f\n", e);
        if (e > 0.05) { printf("FAILED: round-trip error too high\n"); failures++; }
    }

    /* ---- packet loss: FEC vs plain PLC, 8 deterministic trials ---- */
    {
        int fec_better = 0;
        double fec_e = 0.0, plc_e = 0.0;
        for (int t = 0; t < NTRIALS; t++) {
            OpusEncoder *enc = opus_encoder_create(SR, 1, OPUS_APPLICATION_VOIP, &err);
            opus_encoder_ctl(enc, OPUS_SET_BITRATE(48000));
            opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
            opus_encoder_ctl(enc, OPUS_SET_PACKET_LOSS_PERC(10));
            for (int f = 0; f < NFRAMES; f++)
                lens[f] = opus_encode(enc, in16 + f * FRAME, FRAME, pkts + f * 4000, 4000);
            opus_encoder_destroy(enc);

            /* loss pattern: every 10th frame, offset by trial */
            float *rec_fec = calloc(NFRAMES * FRAME, sizeof(float));
            float *rec_plc = calloc(NFRAMES * FRAME, sizeof(float));
            OpusDecoder *df = opus_decoder_create(SR, 1, &err);
            OpusDecoder *dp = opus_decoder_create(SR, 1, &err);
            for (int f = 0; f < NFRAMES; f++) {
                int lost = ((f + t) % 10 == 0) && f + 1 < NFRAMES;
                if (lost) {
                    /* FEC: recover frame f from the FEC data in frame f+1 */
                    int n = opus_decode(df, pkts + (f + 1) * 4000, lens[f + 1], out16, FRAME, 1);
                    if (n == FRAME) s2f(out16, rec_fec + f * FRAME, FRAME);
                    /* PLC: decode with no data */
                    n = opus_decode(dp, NULL, 0, out16, FRAME, 0);
                    if (n == FRAME) s2f(out16, rec_plc + f * FRAME, FRAME);
                    /* advance both decoders past f+1 normally next iteration: skip it */
                    f++;
                    int n2 = opus_decode(df, pkts + f * 4000, lens[f], out16, FRAME, 0);
                    if (n2 == FRAME) s2f(out16, rec_fec + f * FRAME, FRAME);
                    n2 = opus_decode(dp, pkts + f * 4000, lens[f], out16, FRAME, 0);
                    if (n2 == FRAME) s2f(out16, rec_plc + f * FRAME, FRAME);
                } else {
                    int n = opus_decode(df, pkts + f * 4000, lens[f], out16, FRAME, 0);
                    if (n == FRAME) s2f(out16, rec_fec + f * FRAME, FRAME);
                    n = opus_decode(dp, pkts + f * 4000, lens[f], out16, FRAME, 0);
                    if (n == FRAME) s2f(out16, rec_plc + f * FRAME, FRAME);
                }
            }
            double ef = 0.0, ep = 0.0;
            {
                /* Use the lag measured on the clean round-trip decode: the
                 * codec delay does not change with the loss pattern, and
                 * re-measuring it on a lossy decode is unstable. */
                int lag = codec_lag;
                int n = NFRAMES * FRAME - lag;
                for (int i = 0; i < n; i++) {
                    double df = (double)orig[i] - (double)rec_fec[i + lag];
                    double dp = (double)orig[i] - (double)rec_plc[i + lag];
                    ef += df * df;
                    ep += dp * dp;
                }
            }
            fec_e += ef; plc_e += ep;
            if (ef < ep) fec_better++;
            opus_decoder_destroy(df);
            opus_decoder_destroy(dp);
            free(rec_fec); free(rec_plc);
        }
        printf("lost-frame error energy: FEC %.2e  plain PLC %.2e  (FEC better in %d of %d)\n",
               fec_e, plc_e, fec_better, NTRIALS);
        if (fec_better < NTRIALS / 2) { printf("FAILED: FEC not better than PLC in most trials\n"); failures++; }
    }

    if (failures == 0) printf("ALL PASSED (0 failures)\n");
    else printf("FAILED (%d failures)\n", failures);
    return failures ? 1 : 0;
}
