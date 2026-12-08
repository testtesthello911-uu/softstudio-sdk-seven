// vad_test.c — host unit test for the standalone VAD (round 2).
// RMS energy gate: silence -> 0, speech-level signal -> 1, threshold
// behaviour, any-rate operation. Pure code, no third-party deps.
// Exit 0 = ALL PASSED.
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "resipsip_audio.h"

static int failures = 0;
static void check(const char* what, int cond)
{
    printf("%s %s\n", cond ? "PASS" : "FAIL", what);
    if (!cond) ++failures;
}

static void fill_sine(int16_t* pcm, int n, int rate, double freq, double amp)
{
    for (int i = 0; i < n; i++)
    {
        double t = (double)i / rate;
        pcm[i] = (int16_t)(amp * sin(2.0 * M_PI * freq * t));
    }
}

int main(void)
{
    int16_t pcm[480];
    void* v = resip_vad_new();
    check("vad new", v != NULL);
    if (!v) return 1;
    check("vad default threshold 300", resip_vad_threshold(v) == 300);
    check("vad initially silent", resip_vad_is_voice(v) == 0);

    /* Silence (all zeros) -> 0 at any rate. */
    for (int i = 0; i < 480; i++) pcm[i] = 0;
    check("vad silence 8k", resip_vad_feed(v, pcm, 160) == 0);
    check("vad silence 48k", resip_vad_feed(v, pcm, 480) == 0);
    check("vad is_voice after silence", resip_vad_is_voice(v) == 0);

    /* Quiet noise (RMS ~50) -> 0 at the default threshold. */
    for (int i = 0; i < 160; i++) pcm[i] = (int16_t)((i % 7) - 3) * 20;
    check("vad quiet noise", resip_vad_feed(v, pcm, 160) == 0);

    /* Speech-level sine (amp 4000, RMS ~2828) -> 1. */
    fill_sine(pcm, 160, 8000, 440.0, 4000.0);
    check("vad speech 8k", resip_vad_feed(v, pcm, 160) == 1);
    check("vad is_voice after speech", resip_vad_is_voice(v) == 1);
    fill_sine(pcm, 480, 48000, 440.0, 4000.0);
    check("vad speech 48k", resip_vad_feed(v, pcm, 480) == 1);

    /* Threshold behaviour: raise the threshold above the signal RMS. */
    resip_vad_set_threshold(v, 5000);
    check("vad threshold set", resip_vad_threshold(v) == 5000);
    fill_sine(pcm, 160, 8000, 440.0, 4000.0);
    check("vad below high threshold", resip_vad_feed(v, pcm, 160) == 0);
    /* Louder signal clears the high threshold. */
    fill_sine(pcm, 160, 8000, 440.0, 12000.0);
    check("vad above high threshold", resip_vad_feed(v, pcm, 160) == 1);

    /* Threshold 0 = any mic energy counts. */
    resip_vad_set_threshold(v, 0);
    for (int i = 0; i < 160; i++) pcm[i] = (int16_t)((i % 2) ? 1 : -1);
    check("vad threshold 0 any energy", resip_vad_feed(v, pcm, 160) == 1);
    for (int i = 0; i < 160; i++) pcm[i] = 0;
    check("vad threshold 0 pure silence", resip_vad_feed(v, pcm, 160) == 0);

    /* Negative threshold clamps to 0. */
    resip_vad_set_threshold(v, -5);
    check("vad negative threshold clamps", resip_vad_threshold(v) == 0);

    /* Null safety. */
    check("vad feed NULL safe", resip_vad_feed(NULL, pcm, 160) == 0);
    check("vad feed NULL pcm safe", resip_vad_feed(v, NULL, 160) == 0);
    check("vad feed zero len safe", resip_vad_feed(v, pcm, 0) == 0);

    resip_vad_free(v);
    resip_vad_free(NULL);  /* must not crash */
    check("vad free NULL safe", 1);

    if (failures == 0) printf("vad_test: ALL PASSED\n");
    else printf("vad_test: %d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
