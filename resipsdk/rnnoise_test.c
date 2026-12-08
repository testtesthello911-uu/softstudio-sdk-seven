// Host test for RNNoise (48 kHz mono, 10 ms frames). Compile with
//   -DRESIPSIP_WITH_RNNOISE=1
// and link resipsip_audio.cpp + librnnoise.a + -lm -lpthread -lstdc++.
// Exit 0 = ALL PASSED, 1 = any FAILED. Prints measured numbers.
//
// Methodology (BareSip v2's proven pattern — do NOT "simplify" it):
// 1 s of 48 kHz mono: 0.5 s sine (440 Hz) + white noise, then 0.5 s
// noise only. Each 10 ms frame (480 samples) goes through
// resip_rnnoise_process. Metrics (skip first 5 frames, filter warm-up):
//   - noise-only region: output RMS must drop a lot vs input
//     (require >= 8 dB).
//   - sine region: output RMS must stay within 0.5x..1.5x of input
//     (speech/tone is preserved, not muted).
// Why not pure noise from frame 0: RNNoise's noise tracker adapts to
// stationary noise when it NEVER sees speech — measured locally:
// pure loud noise gives 44.8 dB on frame 0, decaying to ~1 dB by
// frame 45 (the model absorbs the noise into its background estimate).
// With speech first (the real call scenario: someone speaks, then
// pauses), the same wrapper + same library gives 22.6 dB on the
// noise-only region. A pure-noise-forever test measures that
// adaptation quirk, not whether the integration works.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "resipsip_audio.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

#define SR 48000
#define FRAMES 100          /* 100 x 10 ms = 1 s */
#define FSZ 480

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

static double rms(const int16_t* p, int n)
{
    double s = 0;
    for (int i = 0; i < n; i++) s += (double)p[i] * p[i];
    return sqrt(s / n);
}

int main(void)
{
    printf("=== resip RNNoise test ===\n");

    void* rn = resip_rnnoise_new();
    CHECK(rn != NULL, "rnnoise create");
    if (!rn) return 1;

    int16_t in[FSZ], out[FSZ];
    double in_sine = 0, out_sine = 0, in_noise = 0, out_noise = 0;
    int f, i;
    unsigned seed = 12345;
    srand(seed);
    for (f = 0; f < FRAMES; f++) {
        int sine_part = (f < 50);
        for (i = 0; i < FSZ; i++) {
            float noise = ((float)rand() / RAND_MAX * 2 - 1) * 0.15f * 32768.0f;
            float s = sine_part
                ? 0.5f * 32768.0f * sinf(2 * 3.14159265f * 440 * (f * FSZ + i) / SR)
                : 0.0f;
            float v = s + noise;
            if (v > 32767.0f) v = 32767.0f;
            else if (v < -32768.0f) v = -32768.0f;
            in[i] = (int16_t)v;
        }
        memcpy(out, in, sizeof out);
        int rc = resip_rnnoise_process(rn, out);
        if (rc != 0) { printf("FAIL: rnnoise process rc=%d (frame %d)\n", rc, f); failures++; break; }
        /* Skip the first 5 frames (filter warm-up) in the metrics. */
        if (f >= 5) {
            if (sine_part) {
                in_sine += rms(in, FSZ);
                out_sine += rms(out, FSZ);
            } else {
                in_noise += rms(in, FSZ);
                out_noise += rms(out, FSZ);
            }
        }
    }
    printf("  noise-only in RMS %.1f -> out RMS %.1f (reduction %.1f dB)\n",
           in_noise, out_noise, 20.0 * log10(in_noise / (out_noise + 1e-9)));
    CHECK(20.0 * log10(in_noise / (out_noise + 1e-9)) >= 8.0,
          "RNNoise reduces noise by %.1f dB (>= 8 dB)",
          20.0 * log10(in_noise / (out_noise + 1e-9)));
    double sine_ratio = out_sine / (in_sine + 1e-9);
    printf("  sine in RMS %.1f -> out RMS %.1f (ratio %.2f)\n", in_sine, out_sine, sine_ratio);
    CHECK(sine_ratio >= 0.5 && sine_ratio <= 1.5,
          "RNNoise keeps speech (ratio %.2f, 0.5..1.5)", sine_ratio);

    resip_rnnoise_free(rn);
    printf(failures ? "RNNOISE: %d FAILED\n" : "RNNOISE: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
