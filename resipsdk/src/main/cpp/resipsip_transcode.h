// G.711 <-> Opus transcoding for the reSIProcate AAR (round 2).
//
// One 20 ms frame at a time: G.711 8 kHz (160 bytes) <-> Opus 16 kHz
// packet, via the SpeexDSP resampler (resipsip_audio.cpp) and libopus
// directly. Same honest scope as the oSIP/Sofia transcode module
// (media/transcode.c): this is a CODEC-LEVEL utility for bridging a
// G.711 leg to an Opus leg (a gateway / mixed-PT bridge). The RTP
// engine itself stays single-codec per call — in-call mixed-PT packets
// are still dropped, exactly as in oSIP/Sofia.
//
// Opus runs at 16 kHz (not 48 kHz): G.711 is narrowband (300-3400 Hz),
// so 16 kHz wideband more than covers it, and Opus at 48 kHz in VOIP
// mode at 32 kbps measures corr 0.82 / MSE 0.36 on a narrowband sweep
// (the codec spreads bits over the full 20 kHz band), while Opus at
// 16 kHz measures corr 0.9956 / MSE 0.0088 — the oSIP choice
// (opus_encoder_create(16000, ...) in media/opuscodec.c:37).
//
// Gating: RESIPSIP_WITH_TRANSCODE. Requires G.711 + Opus + the
// additive-voice resampler (CMakeLists.txt FATAL_ERRORs otherwise).
// The host transcode_test.c compiles this file with the same defines.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RESIP_TRANSCODE_ULAW 0  /* G.711 mu-law (PCMU, PT 0) */
#define RESIP_TRANSCODE_ALAW 1  /* G.711 A-law (PCMA, PT 8) */

/* Create a transcoder for one G.711 flavour. Returns NULL on error
 * (opus create failed / resampler create failed / feature not built). */
void* resip_transcode_new(int g711_type);

/* G.711 8 kHz -> Opus 16 kHz. g711_len must be 160 (20 ms). Writes one
 * Opus packet (20 ms @ 16 kHz) to opus_out and returns its length.
 * Returns 0 when the resampler is still priming (no full frame yet —
 * feed the next 20 ms frame); -1 on error. In steady state every call
 * returns a packet. */
int resip_transcode_g711_to_opus(void* h, const uint8_t* g711, int g711_len,
                                 uint8_t* opus_out, int opus_cap);

/* Opus 16 kHz packet -> G.711 8 kHz. Writes 160 bytes (20 ms) to
 * g711_out and returns 160. Returns 0 when the resampler is still
 * priming; -1 on error. In steady state every call returns 160. */
int resip_transcode_opus_to_g711(void* h, const uint8_t* opus, int opus_len,
                                 uint8_t* g711_out, int g711_cap);

void resip_transcode_free(void* h);

#ifdef __cplusplus
}
#endif
