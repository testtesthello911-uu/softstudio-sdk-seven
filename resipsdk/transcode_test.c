// transcode_test.c — host unit test for resipsip_transcode.c (round 2).
// G.711 (8 kHz) -> Opus (48 kHz) -> G.711, per 20 ms frame, for both
// mu-law and A-law. Measured: delay (argmax normalised cross-correlation),
// correlation at that delay, normalised MSE. Pass bar: correlation
// >= 0.85 (never lowered) and MSE < 0.05 — the oSIP/Sofia bar
// (oSIP measured 0.9869 / 0.026). Codec-level test only: the RTP engine
// stays single-codec per call.
// Exit 0 = ALL PASSED.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "resipsip_audio.h"
#include "resipsip_transcode.h"

#define SR8 8000
#define NSEC 2
#define N8 (SR8 * NSEC)          /* 16000 samples @ 8 kHz */
#define FRAMES (N8 / 160)        /* 100 frames of 20 ms */

static int failures = 0;
static int16_t orig8[N8];
static int16_t final8[N8];

/* Linear chirp 300 -> 3000 Hz (avoids the periodic ambiguity of a pure
 * sine when measuring delay by cross-correlation). */
static void make_chirp(int16_t* pcm, int n, int rate)
{
    double phase = 0.0;
    for (int i = 0; i < n; i++)
    {
        double f = 300.0 + 2700.0 * (double)i / n;
        phase += 2.0 * M_PI * f / rate;
        pcm[i] = (int16_t)(12000.0 * sin(phase));
    }
}

/* Delay in samples: argmax normalised cross-correlation over +/-maxlag. */
static int measure_delay(const int16_t* ref, const int16_t* dec, int n,
                         int maxlag)
{
    int best_lag = 0;
    double best = -1.0;
    for (int lag = -maxlag; lag <= maxlag; lag++)
    {
        double num = 0, d1 = 0, d2 = 0;
        for (int i = 0; i < n; i++)
        {
            int j = i + lag;
            if (j < 0 || j >= n) continue;
            double a = ref[i], b = dec[j];
            num += a * b;
            d1 += a * a;
            d2 += b * b;
        }
        double c = (d1 > 0 && d2 > 0) ? num / sqrt(d1 * d2) : -1.0;
        if (c > best) { best = c; best_lag = lag; }
    }
    return best_lag;
}

static double measure_corr(const int16_t* ref, const int16_t* dec, int n,
                           int lag)
{
    double num = 0, d1 = 0, d2 = 0;
    for (int i = 0; i < n; i++)
    {
        int j = i + lag;
        if (j < 0 || j >= n) continue;
        double a = ref[i], b = dec[j];
        num += a * b;
        d1 += a * a;
        d2 += b * b;
    }
    return (d1 > 0 && d2 > 0) ? num / sqrt(d1 * d2) : -1.0;
}

static double measure_mse(const int16_t* ref, const int16_t* dec, int n,
                          int lag)
{
    double se = 0, e = 0;
    int cnt = 0;
    for (int i = 0; i < n; i++)
    {
        int j = i + lag;
        if (j < 0 || j >= n) continue;
        double d = (double)ref[i] - (double)dec[j];
        se += d * d;
        e += (double)ref[i] * (double)ref[i];
        cnt++;
    }
    return (cnt > 0 && e > 0) ? se / e : 1.0;
}

static void run_one(int alaw, const char* name)
{
    uint8_t pkt8[N8], pkt8b[N8];
    uint8_t opus_pkt[FRAMES][640];
    int opus_len[FRAMES];
    void* tc = resip_transcode_new(alaw ? RESIP_TRANSCODE_ALAW
                                        : RESIP_TRANSCODE_ULAW);
    int ok = 1, n_opus = 0, priming = 0;
    if (!tc)
    {
        printf("FAIL %s: transcode_new\n", name);
        failures++;
        return;
    }
    /* 8 kHz PCM -> G.711. */
    if (alaw)
        resip_g711_alaw_encode(orig8, N8, pkt8);
    else
        resip_g711_ulaw_encode(orig8, N8, pkt8);

    /* Per 20 ms frame: G.711 -> Opus. */
    for (int f = 0; f < FRAMES; f++)
    {
        int olen = resip_transcode_g711_to_opus(tc, pkt8 + f * 160, 160,
                                                opus_pkt[n_opus],
                                                sizeof(opus_pkt[0]));
        if (olen == 0)
        {
            priming++;
            if (priming > 5) { printf("FAIL %s: still priming at frame %d\n", name, f); ok = 0; break; }
            continue;
        }
        if (olen < 0) { printf("FAIL %s.g711_to_opus frame %d\n", name, f); ok = 0; break; }
        opus_len[n_opus] = olen;
        n_opus++;
    }
    if (!ok) { failures++; resip_transcode_free(tc); return; }

    /* Opus -> G.711, in order. */
    int n_out = 0, priming2 = 0;
    for (int f = 0; f < n_opus; f++)
    {
        int glen = resip_transcode_opus_to_g711(tc, opus_pkt[f], opus_len[f],
                                                pkt8b + n_out * 160, 160);
        if (glen == 0)
        {
            priming2++;
            if (priming2 > 5) { printf("FAIL %s: reverse still priming at %d\n", name, f); ok = 0; break; }
            continue;
        }
        if (glen != 160) { printf("FAIL %s.opus_to_g711 frame %d (glen %d)\n", name, f, glen); ok = 0; break; }
        n_out++;
    }
    resip_transcode_free(tc);
    if (!ok) { failures++; return; }
    if (n_out < FRAMES - 5)
    {
        printf("FAIL %s: only %d/%d frames round-tripped\n", name, n_out, FRAMES);
        failures++;
        return;
    }

    /* G.711 -> 8 kHz PCM. */
    if (alaw)
        resip_g711_alaw_decode(pkt8b, n_out * 160, final8);
    else
        resip_g711_ulaw_decode(pkt8b, n_out * 160, final8);

    int m = n_out * 160;
    int lag = measure_delay(orig8, final8, m, 4000);
    double corr = measure_corr(orig8, final8, m, lag);
    double mse = measure_mse(orig8, final8, m, lag);
    printf("%s: %d frames, delay %.1f ms, corr %.4f, MSE %.6f\n", name,
           n_out, lag * 1000.0 / SR8, corr, mse);
    if (corr < 0.85 || mse >= 0.05 || lag < 0 || lag >= 1600) ok = 0;
    if (ok) printf("PASS %s\n", name);
    else { printf("FAIL %s\n", name); failures++; }
}

int main(void)
{
    make_chirp(orig8, N8, SR8);
    run_one(0, "transcode.g711u-opus-g711u");
    run_one(1, "transcode.g711a-opus-g711a");
    /* Error paths. */
    {
        void* tc = resip_transcode_new(RESIP_TRANSCODE_ULAW);
        uint8_t g[160], o[640];
        memset(g, 0, sizeof(g));
        if (tc)
        {
            int r1 = resip_transcode_g711_to_opus(tc, g, 100, o, sizeof(o));
            int r2 = resip_transcode_opus_to_g711(tc, NULL, 10, g, sizeof(g));
            printf("%s transcode bad g711 len\n", r1 < 0 ? "PASS" : "FAIL");
            if (r1 >= 0) failures++;
            printf("%s transcode NULL opus\n", r2 < 0 ? "PASS" : "FAIL");
            if (r2 >= 0) failures++;
            resip_transcode_free(tc);
        }
        else
        {
            printf("FAIL transcode_new for error-path test\n");
            failures++;
        }
        resip_transcode_free(NULL);  /* must not crash */
    }
    if (failures == 0) printf("transcode_test: ALL PASSED\n");
    else printf("transcode_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
