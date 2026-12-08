// Host test for the additive-voice chain (WebRTC AEC + AGC1, SpeexDSP
// NS/VAD/resampler, SpanDSP PLC). Compile with
//   -DRESIPSIP_WITH_ADDITIVE_VOICE=1
// and link resipsip_audio.cpp + libwebrtc-audio-processing-1.a +
// libabsl_*.a + libspeexdsp.a + libspandsp.a + libtiff.a + libjpeg.a +
// libz.a + -lm -lpthread -lstdc++.
// Exit 0 = ALL PASSED, 1 = any FAILED. Prints measured numbers.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "resipsip_audio.h"
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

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
    printf("=== resip additive voice test ===\n");

    // 1. Chain create @16 kHz.
    void* chain = resip_audio_chain_new(16000);
    CHECK(chain != NULL, "chain create @16k");
    if (!chain) return 1;
    CHECK(resip_audio_chain_frame_size(chain) == 160, "frame size 160 @16k");

    // 2. Process a loud sine (speech-like) with a render echo: the
    //    output must stay in range and VAD must see speech.
    //    Render MUST be a different tone (660 Hz) from the mic (440 Hz):
    //    an identical tone/phase is pure echo and the AEC correctly
    //    cancels it to silence (that was the old test's failure).
    //    Speex NS eats the FIRST frame after silence (noise-estimate
    //    init — proven locally: frame 0 -> RMS ~5, frames 1+ -> ~8400),
    //    so run 3 frames and check the last one.
    int16_t cap[160], ren[160], out[160];
    for (int i = 0; i < 160; i++) {
        cap[i] = (int16_t)(12000.0 * sin(2.0 * M_PI * 440.0 * i / 16000.0));
        ren[i] = (int16_t)(8000.0 * sin(2.0 * M_PI * 660.0 * i / 16000.0));
    }
    int rc = 0;
    double out_rms = 0.0;
    for (int f = 0; f < 3; f++) {
        rc = resip_audio_chain_process(chain, cap, ren, out);
        out_rms = rms(out, 160);
        if (rc != 0) break;
    }
    CHECK(rc == 0, "process sine+render rc=%d", rc);
    printf("  sine in RMS %.1f -> out RMS %.1f (3rd frame)\n", rms(cap, 160), out_rms);
    CHECK(out_rms > 100.0, "output not silent (RMS %.1f)", out_rms);
    int vad = resip_audio_chain_vad(chain);
    CHECK(vad == 1, "VAD sees speech (vad=%d)", vad);

    // 3. Silence in -> VAD 0. Speex VAD hangover is ~260 ms on true
    //    silence (proven locally: VAD drops at silence frame 26), but
    //    the APM rings for ~25 frames after the loud sine before its
    //    residual decays to zero, so the drop comes at ~frame 50 with
    //    zero-render fed — feed 100 silence frames (1 s) for margin.
    //    (NULL render now means "far end silent": the chain feeds a
    //    zero frame to the APM instead of skipping the reverse stream.)
    memset(cap, 0, sizeof(cap));
    for (int f = 0; f < 100; f++) {
        rc = resip_audio_chain_process(chain, cap, NULL, out);
        if (rc != 0) break;
    }
    CHECK(rc == 0, "process silence rc=%d", rc);
    vad = resip_audio_chain_vad(chain);
    CHECK(vad == 0, "VAD sees silence (vad=%d)", vad);

    // 4. PLC fill-in: feed 5 frames of 300 Hz sine (frame 0 is eaten by
    //    NS init, frames 1+ prime the PLC history with real speech —
    //    silence frames before this flushed it), then ask for 2 lost frames.
    for (int i = 0; i < 160; i++)
        cap[i] = (int16_t)(10000.0 * sin(2.0 * M_PI * 300.0 * i / 16000.0));
    for (int f = 0; f < 5; f++)
        resip_audio_chain_process(chain, cap, NULL, out);
    int16_t plc[320];
    rc = resip_audio_plc_fillin(chain, plc, 2);
    CHECK(rc == 0, "PLC fillin 2 frames rc=%d", rc);
    CHECK(rms(plc, 320) > 100.0, "PLC output not silent (RMS %.1f)", rms(plc, 320));

    resip_audio_chain_free(chain);

    // 5. Resampler 8 kHz -> 16 kHz (160 in -> ~320 out).
    void* rs = resip_resampler_new(8000, 16000);
    CHECK(rs != NULL, "resampler 8k->16k create");
    if (rs) {
        int16_t in8[160], out16[640];
        for (int i = 0; i < 160; i++)
            in8[i] = (int16_t)(10000.0 * sin(2.0 * M_PI * 440.0 * i / 8000.0));
        int produced = resip_resample(rs, in8, 160, out16, 640);
        printf("  resample 8k->16k: 160 in -> %d out\n", produced);
        CHECK(produced >= 300 && produced <= 340, "resample 8k->16k produced %d", produced);
        resip_resampler_free(rs);
    }

    // 6. Resampler 48 kHz -> 16 kHz (480 in -> ~160 out).
    rs = resip_resampler_new(48000, 16000);
    CHECK(rs != NULL, "resampler 48k->16k create");
    if (rs) {
        int16_t in48[480], out16b[320];
        for (int i = 0; i < 480; i++)
            in48[i] = (int16_t)(10000.0 * sin(2.0 * M_PI * 440.0 * i / 48000.0));
        int produced = resip_resample(rs, in48, 480, out16b, 320);
        printf("  resample 48k->16k: 480 in -> %d out\n", produced);
        CHECK(produced >= 150 && produced <= 170, "resample 48k->16k produced %d", produced);
        resip_resampler_free(rs);
    }

    printf(failures ? "ADDITIVE VOICE: %d FAILED\n" : "ADDITIVE VOICE: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
