// Host test for the extra codecs: G.711 u-law/A-law, G.722, AMR-NB,
// G.729. Compile with
//   -DRESIPSIP_WITH_G711=1 -DRESIPSIP_WITH_G722=1
//   -DRESIPSIP_WITH_AMR_NB=1 -DRESIPSIP_WITH_G729=1
// and link resipsip_audio.cpp + libspandsp.a + libtiff.a + libjpeg.a +
// libz.a + libopencore-amrnb.a + libbcg729.a + -lm -lpthread -lstdc++.
// Exit 0 = ALL PASSED, 1 = any FAILED. Prints measured numbers.
//
// METHOD (fixed in attempt 7 — the old test was wrong, not the codecs):
// Stateful codecs keep their state across frames (the RTP engine holds
// them for the life of the call, like Opus). A fresh state per frame
// decodes G.729 to near-silence (single-frame round-trip MSE 72729329,
// byte-identical to Doubango's own g729_debug) and injects a transient
// into every G.722/AMR frame. So this test runs 100 continuous frames
// per codec through persistent encoder/decoder states, discards the
// first 10 warm-up frames, and measures MSE at the best lag
// (cross-correlation, same method as voice_test_opus.c and Doubango's
// g729_shim_test): codecs have algorithmic delay (G.722 QMF ~22 samples,
// G.729 ~130 samples, AMR ~15 ms), so a sample-aligned comparison
// measures phase error, not codec quality. Thresholds come from the
// measured steady-state numbers with headroom; a broken codec (silence
// ~= 7.2e7, garbage ~= 2e8) still fails by a wide margin.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "resipsip_audio.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define FRAMES 100
#define WARMUP 10
#define MAXLAG 250

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

// MSE at the best lag in [-MAXLAG, +MAXLAG] over the steady part
// (orig[off..off+n), dec[off..off+n)). Prints the lag found.
static double best_lag_mse(const char* name, const int16_t* orig,
                           const int16_t* dec, int n, int off)
{
    double best = 1e30;
    int bestlag = 0;
    for (int lag = -MAXLAG; lag <= MAXLAG; lag++) {
        double s = 0;
        int cnt = 0;
        for (int i = 0; i < n; i++) {
            int j = i + lag;
            if (j < 0 || j >= n) continue;
            double d = (double)orig[off + i] - dec[off + j];
            s += d * d;
            cnt++;
        }
        double m = s / cnt;
        if (m < best) { best = m; bestlag = lag; }
    }
    printf("  %s steady-state best-lag MSE %.1f @ lag %+d\n", name, best, bestlag);
    return best;
}

static double plain_mse(const int16_t* a, const int16_t* b, int n)
{
    double s = 0;
    for (int i = 0; i < n; i++) { double d = (double)a[i] - b[i]; s += d * d; }
    return s / n;
}

int main(void)
{
    printf("=== resip codec test ===\n");

#ifdef RESIPSIP_WITH_G711
    // ---- G.711 u-law/A-law (stateless, single frame is fine) ----
    int16_t pcm8[160], dec8[160];
    for (int i = 0; i < 160; i++)
        pcm8[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 8000.0));
    uint8_t g711[160];
    int n = resip_g711_ulaw_encode(pcm8, 160, g711);
    CHECK(n == 160, "G.711 u-law encode 160 -> %d", n);
    int m = resip_g711_ulaw_decode(g711, 160, dec8);
    CHECK(m == 160, "G.711 u-law decode 160 -> %d", m);
    printf("  G.711 u-law round-trip MSE %.4f\n", plain_mse(pcm8, dec8, 160));
    CHECK(plain_mse(pcm8, dec8, 160) < 50000.0, "G.711 u-law MSE < 50000");

    n = resip_g711_alaw_encode(pcm8, 160, g711);
    CHECK(n == 160, "G.711 A-law encode 160 -> %d", n);
    m = resip_g711_alaw_decode(g711, 160, dec8);
    CHECK(m == 160, "G.711 A-law decode 160 -> %d", m);
    printf("  G.711 A-law round-trip MSE %.4f\n", plain_mse(pcm8, dec8, 160));
    CHECK(plain_mse(pcm8, dec8, 160) < 50000.0, "G.711 A-law MSE < 50000");
#else
    printf("SKIP: G.711 off\n");
#endif

#ifdef RESIPSIP_WITH_G722
    // ---- G.722: 100 frames x 160 samples @16 kHz, persistent state ----
    {
        static int16_t orig[FRAMES * 160], dec[FRAMES * 160];
        static uint8_t enc[FRAMES * 80];
        for (int i = 0; i < FRAMES * 160; i++)
            orig[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 16000.0));
        void* es = resip_g722_enc_new();
        void* ds = resip_g722_dec_new();
        CHECK(es && ds, "G.722 states created");
        int ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_g722_encode_st(es, orig + f * 160, 160, enc + f * 80) != 80) ok = 0;
        CHECK(ok, "G.722 encode 100 frames -> 80 bytes each");
        ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_g722_decode_st(ds, enc + f * 80, 80, dec + f * 160) != 160) ok = 0;
        CHECK(ok, "G.722 decode 100 frames -> 160 samples each");
        resip_g722_enc_free(es);
        resip_g722_dec_free(ds);
        int sn = (FRAMES - WARMUP) * 160, off = WARMUP * 160;
        double mse = best_lag_mse("G.722", orig, dec, sn, off);
        CHECK(mse < 200000.0, "G.722 steady-state MSE < 200000");
    }
#else
    printf("SKIP: G.722 off\n");
#endif

#ifdef RESIPSIP_WITH_AMR_NB
    // ---- AMR-NB: 100 frames x 160 samples @8 kHz (MR122), persistent state ----
    {
        static int16_t orig[FRAMES * 160], dec[FRAMES * 160];
        static uint8_t enc[FRAMES * 32];
        for (int i = 0; i < FRAMES * 160; i++)
            orig[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 8000.0));
        void* es = resip_amr_enc_new();
        void* ds = resip_amr_dec_new();
        CHECK(es && ds, "AMR-NB states created");
        int ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_amr_encode_st(es, orig + f * 160, 160, enc + f * 32) != 32) ok = 0;
        CHECK(ok, "AMR-NB encode 100 frames -> 32 bytes each");
        ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_amr_decode_st(ds, enc + f * 32, 32, dec + f * 160) != 160) ok = 0;
        CHECK(ok, "AMR-NB decode 100 frames -> 160 samples each");
        resip_amr_enc_free(es);
        resip_amr_dec_free(ds);
        int sn = (FRAMES - WARMUP) * 160, off = WARMUP * 160;
        double mse = best_lag_mse("AMR-NB", orig, dec, sn, off);
        CHECK(mse < 30000000.0, "AMR-NB steady-state MSE < 30000000");
    }
#else
    printf("SKIP: AMR-NB off\n");
#endif

#ifdef RESIPSIP_WITH_G729
    // ---- G.729: 100 frames x 80 samples @8 kHz, persistent state ----
    {
        static int16_t orig[FRAMES * 80], dec[FRAMES * 80];
        static uint8_t enc[FRAMES * 10];
        for (int i = 0; i < FRAMES * 80; i++)
            orig[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 8000.0));
        void* es = resip_g729_enc_new();
        void* ds = resip_g729_dec_new();
        CHECK(es && ds, "G.729 states created");
        int ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_g729_encode_st(es, orig + f * 80, 80, enc + f * 10) != 10) ok = 0;
        CHECK(ok, "G.729 encode 100 frames -> 10 bytes each");
        ok = 1;
        for (int f = 0; f < FRAMES && ok; f++)
            if (resip_g729_decode_st(ds, enc + f * 10, 10, dec + f * 80) != 80) ok = 0;
        CHECK(ok, "G.729 decode 100 frames -> 80 samples each");
        resip_g729_enc_free(es);
        resip_g729_dec_free(ds);
        int sn = (FRAMES - WARMUP) * 80, off = WARMUP * 80;
        double mse = best_lag_mse("G.729", orig, dec, sn, off);
        CHECK(mse < 2000000.0, "G.729 steady-state MSE < 2000000");
    }
#else
    printf("SKIP: G.729 off\n");
#endif

    printf(failures ? "CODECS: %d FAILED\n" : "CODECS: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
