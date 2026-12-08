// Audio chain + codecs for the reSIProcate AAR (feature-add).
//
// What this is: the AAR has NO media path (GStreamer is not built), so the
// voice chain lives here, in the JNI, on plain PCM frames — the same shape
// as the BareSip additive-voice chain:
//   capture -> WebRTC AEC (+ AGC1 adaptive-digital) -> SpeexDSP NS + VAD
//           -> PLC records good frames (SpanDSP) -> out
//   lost frames -> SpanDSP PLC fill-in
//   resampling -> SpeexDSP resampler
//   RNNoise -> librnnoise, 48 kHz mono 10 ms frames only (other rates pass
//              through untouched, BareSip v2 ainoise pattern)
//   codecs -> G.711 (pure code), G.722 (SpanDSP), AMR-NB (opencore-amr),
//             G.729 (bcg729); Opus stays where it was (resipsip_jni.cpp).
//
// Every feature is #ifdef-gated so an OFF build has no trace of it:
//   RESIPSIP_WITH_ADDITIVE_VOICE, RESIPSIP_WITH_RNNOISE,
//   RESIPSIP_WITH_G711, RESIPSIP_WITH_G722, RESIPSIP_WITH_AMR_NB,
//   RESIPSIP_WITH_G729, RESIPSIP_WITH_VAD.
// The host tests (additive_voice_test.c, rnnoise_test.c, codec_test.c,
// vad_test.c) compile this file with the same defines.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- Additive voice chain (one 10 ms frame per call) -------------------
// sample_rate: 8000 or 16000 = full chain (AEC + AGC + NS + VAD + PLC);
// 32000/48000 = WebRTC AEC + AGC only (Speex preprocess is 8/16 kHz here).
// Returns NULL on failure (unsupported rate, APM create failure).
void* resip_audio_chain_new(int sample_rate);
// capture: 10 ms of PCM (80 @8k, 160 @16k, 320 @32k, 480 @48k).
// render:  10 ms of speaker PCM, or NULL (AEC degrades, rest still runs).
// out:     processed capture PCM (same length). Returns 0 on success, <0 on error.
int resip_audio_chain_process(void* h, const int16_t* capture, const int16_t* render, int16_t* out);
// VAD of the last processed frame: 1 = speech, 0 = silence/noise.
int resip_audio_chain_vad(void* h);
// Samples per 10 ms frame for this chain (80 @8k, 160 @16k, ...).
int resip_audio_chain_frame_size(void* h);
// Generate concealment for lost frames: frames = number of 10 ms frames.
// out must hold frames*frame_size samples. Returns 0 on success.
int resip_audio_plc_fillin(void* h, int16_t* out, int frames10ms);
void resip_audio_chain_free(void* h);

// --- Standalone VAD (RMS energy gate, eXosip pattern) -----------------
// Works at any sample rate, with no third-party dependency — unlike the
// chain VAD (Speex, 8/16 kHz only, `vad = 1` at 32/48 kHz). Default
// threshold 300 (RMS); 0 = any mic energy counts as speech.
void* resip_vad_new(void);
void resip_vad_set_threshold(void* h, int threshold);
int resip_vad_threshold(void* h);
// Feed PCM (any length); returns 1 = speech, 0 = silence/noise.
int resip_vad_feed(void* h, const int16_t* pcm, int n);
// VAD of the last fed frame: 1 = speech, 0 = silence/noise.
int resip_vad_is_voice(void* h);
void resip_vad_free(void* h);

// --- Resampler (SpeexDSP) ----------------------------------------------
void* resip_resampler_new(int in_rate, int out_rate);
// in_len input samples -> out samples written, returns count, <0 on error.
int resip_resample(void* h, const int16_t* in, int in_len, int16_t* out, int out_cap);
void resip_resampler_free(void* h);

// --- RNNoise (48 kHz mono, 480 samples per frame) ----------------------
void* resip_rnnoise_new(void);
// pcm: 480 int16 samples in/out (denoised in place). Returns 0 on success.
int resip_rnnoise_process(void* h, int16_t* pcm);
void resip_rnnoise_free(void* h);

// --- Codecs (stateless per call, like the existing opusEncode) ---------
// G.711: pcm = n int16 samples; returns bytes written (== n), <0 on error.
int resip_g711_ulaw_encode(const int16_t* pcm, int n, uint8_t* out);
int resip_g711_ulaw_decode(const uint8_t* data, int n, int16_t* out);
int resip_g711_alaw_encode(const int16_t* pcm, int n, uint8_t* out);
int resip_g711_alaw_decode(const uint8_t* data, int n, int16_t* out);
// G.722: 16 kHz PCM, n = 160 samples (10 ms) -> 80 bytes; returns bytes.
int resip_g722_encode(const int16_t* pcm, int n, uint8_t* out);
int resip_g722_decode(const uint8_t* data, int n, int16_t* out);
// AMR-NB (MR122): 8 kHz PCM, n = 160 samples -> 32 bytes; returns bytes.
int resip_amr_encode(const int16_t* pcm, int n, uint8_t* out);
int resip_amr_decode(const uint8_t* data, int n, int16_t* out);
// G.729: 8 kHz PCM, n = 80 samples (10 ms) -> 10 bytes; returns bytes.
int resip_g729_encode(const int16_t* pcm, int n, uint8_t* out);
int resip_g729_decode(const uint8_t* data, int n, int16_t* out);

// --- Stateful codecs (persistent state across frames) -----------------
// G.722 (ADPCM adaptation), AMR-NB and G.729 (CELP state) MUST keep
// their state across frames: a fresh state per frame decodes G.729 to
// near-silence (proven: single-frame round-trip MSE 72729329 —
// Doubango's own g729_debug shows the identical number) and injects
// an adaptation transient into every G.722/AMR frame. The RTP engine
// holds these states for the life of the call (like OpusEncoder);
// the host codec test uses them over 100 frames with warm-up discard
// and lag-compensated MSE (codecs have algorithmic delay: G.722 QMF
// ~22 samples, G.729 ~130 samples, AMR ~15 ms). G.711 is stateless
// (pure code) and needs no state. The one-shot functions above stay
// as a thin utility API (JNI single-frame calls); they are NOT used
// by the engine or the test.
void* resip_g722_enc_new(void);
void resip_g722_enc_free(void* h);
int resip_g722_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out);
void* resip_g722_dec_new(void);
void resip_g722_dec_free(void* h);
int resip_g722_decode_st(void* h, const uint8_t* data, int n, int16_t* out);
void* resip_amr_enc_new(void);
void resip_amr_enc_free(void* h);
int resip_amr_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out);
void* resip_amr_dec_new(void);
void resip_amr_dec_free(void* h);
int resip_amr_decode_st(void* h, const uint8_t* data, int n, int16_t* out);
void* resip_g729_enc_new(void);
void resip_g729_enc_free(void* h);
int resip_g729_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out);
void* resip_g729_dec_new(void);
void resip_g729_dec_free(void* h);
int resip_g729_decode_st(void* h, const uint8_t* data, int n, int16_t* out);

#ifdef __cplusplus
}
#endif
