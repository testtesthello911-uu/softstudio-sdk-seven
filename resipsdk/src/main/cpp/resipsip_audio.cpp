// Audio chain + codecs for the reSIProcate AAR (feature-add).
// See resipsip_audio.h for the design. All third-party headers are
// included only under their feature #ifdef, so an OFF build compiles
// this file to (almost) nothing.
#include "resipsip_audio.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef RESIPSIP_WITH_ADDITIVE_VOICE
#include "modules/audio_processing/include/audio_processing.h"
#include "speex/speex_preprocess.h"
#include "speex/speex_resampler.h"
/* spandsp.h (umbrella) FIRST: it defines SPAN_DECLARE via telephony.h.
   spandsp/plc.h and spandsp/g722.h use SPAN_DECLARE but do NOT include
   it themselves — including them directly fails in C++ with
   "expected constructor, destructor, or type conversion before 'plc_rx'"
   (CircleCI job #39). */
#include "spandsp.h"
#include "spandsp/plc.h"
#endif
#ifdef RESIPSIP_WITH_RNNOISE
#include "rnnoise.h"
#endif
#ifdef RESIPSIP_WITH_G722
#include "spandsp.h"	/* see above: defines SPAN_DECLARE for g722.h */
#include "spandsp/g722.h"
#endif
#ifdef RESIPSIP_WITH_AMR_NB
#include "opencore-amrnb/interf_enc.h"
#include "opencore-amrnb/interf_dec.h"
#endif
#ifdef RESIPSIP_WITH_G729
extern "C" {
#include "bcg729/encoder.h"
#include "bcg729/decoder.h"
}
#endif

// ------------------------------------------------------------------ G.711
// Standard Sun/ITU-T G.711 conversion (no tables: segment search + the
// inverse exponent/mantissa formula). ulaw bias 0x84, clip 32635.
#ifdef RESIPSIP_WITH_G711
static int16_t ulaw2linear(uint8_t u)
{
    int t;
    u = (uint8_t)~u;
    t = ((u & 0x0f) << 3) + 0x84;
    t <<= (u & 0x70) >> 4;
    return (int16_t)((u & 0x80) ? (0x84 - t) : (t - 0x84));
}

static int16_t alaw2linear(uint8_t a)
{
    int t, seg;
    a ^= 0x55;
    t = (a & 0x0f) << 4;
    seg = (a & 0x70) >> 4;
    if (seg) t = (t + 0x100) << (seg - 1);
    else t += 8;
    return (int16_t)((a & 0x80) ? t : -t);
}

static uint8_t linear2ulaw(int16_t pcm)
{
    int mask, seg, uval;
    if (pcm < 0) { pcm = -pcm; mask = 0x80; } else mask = 0;
    if (pcm > 32635) pcm = 32635;
    pcm += 0x84;
    if (pcm < 0x100) seg = 0;
    else if (pcm < 0x200) seg = 1;
    else if (pcm < 0x400) seg = 2;
    else if (pcm < 0x800) seg = 3;
    else if (pcm < 0x1000) seg = 4;
    else if (pcm < 0x2000) seg = 5;
    else if (pcm < 0x4000) seg = 6;
    else seg = 7;
    if (seg >= 1) uval = (pcm >> (seg + 3)) & 0x0f;
    else uval = (pcm >> 4) & 0x0f;
    return (uint8_t)~(mask | (seg << 4) | uval);
}

static uint8_t linear2alaw(int16_t pcm)
{
    int mask, seg, aval;
    if (pcm >= 0) mask = 0x80;
    else { mask = 0; pcm = -pcm - 1; if (pcm < 0) pcm = 0; }
    if (pcm < 256) seg = 0;
    else if (pcm < 512) seg = 1;
    else if (pcm < 1024) seg = 2;
    else if (pcm < 2048) seg = 3;
    else if (pcm < 4096) seg = 4;
    else if (pcm < 8192) seg = 5;
    else if (pcm < 16384) seg = 6;
    else seg = 7;
    if (seg >= 1) aval = (pcm >> (seg + 3)) & 0x0f;
    else aval = (pcm >> 4) & 0x0f;
    return (uint8_t)((mask | (seg << 4) | aval) ^ 0x55);
}

int resip_g711_ulaw_encode(const int16_t* pcm, int n, uint8_t* out)
{
    if (!pcm || !out || n <= 0) return -1;
    for (int i = 0; i < n; i++) out[i] = linear2ulaw(pcm[i]);
    return n;
}

int resip_g711_ulaw_decode(const uint8_t* data, int n, int16_t* out)
{
    if (!data || !out || n <= 0) return -1;
    for (int i = 0; i < n; i++) out[i] = ulaw2linear(data[i]);
    return n;
}

int resip_g711_alaw_encode(const int16_t* pcm, int n, uint8_t* out)
{
    if (!pcm || !out || n <= 0) return -1;
    for (int i = 0; i < n; i++) out[i] = linear2alaw(pcm[i]);
    return n;
}

int resip_g711_alaw_decode(const uint8_t* data, int n, int16_t* out)
{
    if (!data || !out || n <= 0) return -1;
    for (int i = 0; i < n; i++) out[i] = alaw2linear(data[i]);
    return n;
}
#endif  // RESIPSIP_WITH_G711

// ------------------------------------------------------- Standalone VAD
// RMS energy gate (eXosip pattern): no third-party dependency, works at
// any sample rate. The chain VAD (Speex) only runs at 8/16 kHz and
// reports `vad = 1` at 32/48 kHz; this VAD is the standalone answer for
// "is there speech on the mic right now" at any rate.
#ifdef RESIPSIP_WITH_VAD
struct ResipVad {
    int threshold;  // RMS; default 300, 0 = any energy counts
    int voice;      // last frame: 1 = speech, 0 = silence/noise
};

void* resip_vad_new(void)
{
    ResipVad* v = (ResipVad*)calloc(1, sizeof(*v));
    if (!v) return NULL;
    v->threshold = 300;
    v->voice = 0;
    return v;
}

void resip_vad_set_threshold(void* h, int threshold)
{
    ResipVad* v = (ResipVad*)h;
    if (!v) return;
    v->threshold = threshold < 0 ? 0 : threshold;
}

int resip_vad_threshold(void* h)
{
    ResipVad* v = (ResipVad*)h;
    return v ? v->threshold : 0;
}

int resip_vad_feed(void* h, const int16_t* pcm, int n)
{
    ResipVad* v = (ResipVad*)h;
    double sum = 0.0;
    int i;
    if (!v || !pcm || n <= 0) return 0;
    for (i = 0; i < n; i++)
    {
        double s = (double)pcm[i];
        sum += s * s;
    }
    {
        /* RMS, integer-rounded. A full-scale sine is ~23170; speech
         * at normal mic level is ~1000-8000; silence is < 100.
         * Pure digital silence (rms == 0) is always silence, even at
         * threshold 0 ("any mic energy counts"). */
        int rms = (int)(sqrt(sum / n) + 0.5);
        v->voice = (rms > 0 && rms >= v->threshold) ? 1 : 0;
    }
    return v->voice;
}

int resip_vad_is_voice(void* h)
{
    ResipVad* v = (ResipVad*)h;
    return v ? v->voice : 0;
}

void resip_vad_free(void* h)
{
    free(h);
}
#endif  // RESIPSIP_WITH_VAD

// ------------------------------------------------------- Additive voice chain
#ifdef RESIPSIP_WITH_ADDITIVE_VOICE
struct ResipAudioChain {
    int sample_rate;
    int frame_size;  // samples per 10 ms
    webrtc::AudioProcessing* apm;
    SpeexPreprocessState* pre;  // NULL unless 8/16 kHz
    plc_state_t* plc;
    int vad;  // last frame VAD (Speex), 1 = speech
};

void* resip_audio_chain_new(int sample_rate)
{
    if (sample_rate != 8000 && sample_rate != 16000 &&
        sample_rate != 32000 && sample_rate != 48000) return NULL;
    ResipAudioChain* c = (ResipAudioChain*)calloc(1, sizeof(*c));
    if (!c) return NULL;
    c->sample_rate = sample_rate;
    c->frame_size = sample_rate / 100;
    c->apm = webrtc::AudioProcessingBuilder().Create();
    if (!c->apm) { free(c); return NULL; }
    webrtc::AudioProcessing::Config config;
    // TEST-ONLY isolation switch (attempt 12): RESIP_TEST_AEC_OFF=1
    // disables ONLY the echo canceller (+ residual echo detector) so
    // step 15 can tell whether the AEC double-talk suppressor is what
    // corrupts loopback correlation. AGC1, Speex NS/VAD, PLC and
    // RNNoise stay ON. Never set in production: unset = AEC on,
    // behaviour identical to before this change.
    bool aecOff = false;
    {
        const char* v = getenv("RESIP_TEST_AEC_OFF");
        aecOff = (v && v[0] == '1');
    }
    config.echo_canceller.enabled = !aecOff;
    config.echo_canceller.mobile_mode = false;
    config.gain_controller1.enabled = true;
    config.gain_controller1.mode =
        webrtc::AudioProcessing::Config::GainController1::kAdaptiveDigital;
    config.gain_controller1.target_level_dbfs = 3;
    config.gain_controller1.compression_gain_db = 9;
    config.gain_controller1.enable_limiter = true;
    config.gain_controller2.enabled = false;
    config.noise_suppression.enabled = false;  // Speex NS below, not double NS
    config.voice_detection.enabled = true;
    config.residual_echo_detector.enabled = !aecOff;
    c->apm->ApplyConfig(config);
    if (aecOff) fprintf(stderr, "[resip-audio] TEST: AEC echo canceller OFF (RESIP_TEST_AEC_OFF=1)\n");
    if (sample_rate == 8000 || sample_rate == 16000) {
        c->pre = speex_preprocess_state_init(c->frame_size, sample_rate);
        if (c->pre) {
            int on = 1, ns = -25;
            speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_DENOISE, &on);
            speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_NOISE_SUPPRESS, &ns);
            speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_VAD, &on);
            int agc = 0;  // AGC is WebRTC AGC1, not Speex AGC
            speex_preprocess_ctl(c->pre, SPEEX_PREPROCESS_SET_AGC, &agc);
        }
    }
    c->plc = plc_init(NULL);
    return c;
}

int resip_audio_chain_process(void* h, const int16_t* capture, const int16_t* render, int16_t* out)
{
    ResipAudioChain* c = (ResipAudioChain*)h;
    if (!c || !capture || !out) return -1;
    webrtc::StreamConfig in_cfg(c->sample_rate, 1);
    webrtc::StreamConfig out_cfg(c->sample_rate, 1);
    int16_t tmp[480];  // max frame (48 kHz)
    if (c->frame_size > 480) return -1;
    if (render) {
        int16_t ren_out[480];
        c->apm->ProcessReverseStream(render, in_cfg, out_cfg, ren_out);
    } else {
        /* No far-end reference: feed silence, do NOT skip the reverse
           stream. Skipping leaves a stale render buffer and the echo
           suppressor engaged: the APM then keeps a ~30-45 RMS residual
           on silence (Speex VAD never drops to 0) and suppresses later
           mic input to ~1% of its level (proven by host reproduction
           with WebRTC APM 1.3). The RTP engine already feeds zeros when
           its render queue is empty; NULL must mean the same here. */
        int16_t zeros[480] = {0};
        int16_t ren_out[480];
        c->apm->ProcessReverseStream(zeros, in_cfg, out_cfg, ren_out);
    }
    int err = c->apm->ProcessStream(capture, in_cfg, out_cfg, tmp);
    if (err != 0) return -2;
    if (c->pre) {
        // Speex NS + VAD, in place on the APM output.
        memcpy(out, tmp, c->frame_size * sizeof(int16_t));
        c->vad = speex_preprocess_run(c->pre, out);
    } else {
        memcpy(out, tmp, c->frame_size * sizeof(int16_t));
        c->vad = 1;  // no Speex VAD at 32/48 kHz: assume speech
    }
    if (c->plc) plc_rx(c->plc, out, c->frame_size);
    return 0;
}

int resip_audio_chain_vad(void* h)
{
    ResipAudioChain* c = (ResipAudioChain*)h;
    return c ? c->vad : 0;
}

int resip_audio_chain_frame_size(void* h)
{
    ResipAudioChain* c = (ResipAudioChain*)h;
    return c ? c->frame_size : 0;
}

int resip_audio_plc_fillin(void* h, int16_t* out, int frames10ms)
{
    ResipAudioChain* c = (ResipAudioChain*)h;
    if (!c || !out || !c->plc || frames10ms <= 0) return -1;
    for (int i = 0; i < frames10ms; i++) {
        /* SpanDSP plc_fillin() returns the number of samples filled
           (== len) on success, NOT 0 — checking != 0 always failed. */
        if (plc_fillin(c->plc, out + i * c->frame_size, c->frame_size) != c->frame_size) return -2;
    }
    return 0;
}

void resip_audio_chain_free(void* h)
{
    ResipAudioChain* c = (ResipAudioChain*)h;
    if (!c) return;
    delete c->apm;
    if (c->pre) speex_preprocess_state_destroy(c->pre);
    if (c->plc) plc_free(c->plc);
    free(c);
}

// ------------------------------------------------------------- Resampler
struct ResipResampler {
    SpeexResamplerState* st;
};

void* resip_resampler_new(int in_rate, int out_rate)
{
    if (in_rate <= 0 || out_rate <= 0) return NULL;
    ResipResampler* r = (ResipResampler*)calloc(1, sizeof(*r));
    if (!r) return NULL;
    int err = 0;
    r->st = speex_resampler_init(1, in_rate, out_rate, 5, &err);
    if (!r->st || err != RESAMPLER_ERR_SUCCESS) { free(r); return NULL; }
    return r;
}

int resip_resample(void* h, const int16_t* in, int in_len, int16_t* out, int out_cap)
{
    ResipResampler* r = (ResipResampler*)h;
    if (!r || !in || !out || in_len <= 0 || out_cap <= 0) return -1;
    spx_uint32_t in_n = (spx_uint32_t)in_len, out_n = (spx_uint32_t)out_cap;
    int rc = speex_resampler_process_int(r->st, 0, in, &in_n, out, &out_n);
    if (rc != RESAMPLER_ERR_SUCCESS) return -2;
    return (int)out_n;
}

void resip_resampler_free(void* h)
{
    ResipResampler* r = (ResipResampler*)h;
    if (!r) return;
    if (r->st) speex_resampler_destroy(r->st);
    free(r);
}
#endif  // RESIPSIP_WITH_ADDITIVE_VOICE

// ------------------------------------------------------------------ RNNoise
#ifdef RESIPSIP_WITH_RNNOISE
void* resip_rnnoise_new(void)
{
    return (void*)rnnoise_create(NULL);  // NULL = default model
}

int resip_rnnoise_process(void* h, int16_t* pcm)
{
    DenoiseState* st = (DenoiseState*)h;
    if (!st || !pcm) return -1;
    float in[480], out[480];
    /* RNNoise takes float samples in INT16 scale (the demo passes short
     * values straight through as floats — NOT [-1, 1]). Dividing by
     * 32768 makes the signal ~30 dB too quiet and the model leaves it
     * almost untouched (measured 0.1 dB reduction on CI job #129 step 11
     * and in a local repro with identical numbers). */
    for (int i = 0; i < 480; i++) in[i] = (float)pcm[i];
    rnnoise_process_frame(st, out, in);
    for (int i = 0; i < 480; i++) {
        float v = out[i];
        if (v > 32767.0f) v = 32767.0f;
        if (v < -32768.0f) v = -32768.0f;
        pcm[i] = (int16_t)v;
    }
    return 0;
}

void resip_rnnoise_free(void* h)
{
    if (h) rnnoise_destroy((DenoiseState*)h);
}
#endif  // RESIPSIP_WITH_RNNOISE

// --------------------------------------------------------------------- G.722
#ifdef RESIPSIP_WITH_G722
void* resip_g722_enc_new(void)
{
    return g722_encode_init(NULL, 64000, 0);
}
void resip_g722_enc_free(void* h)
{
    if (h) g722_encode_free((g722_encode_state_t*)h);
}
int resip_g722_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out)
{
    if (!h || !pcm || !out || n <= 0) return -1;
    return g722_encode((g722_encode_state_t*)h, out, pcm, n);
}
void* resip_g722_dec_new(void)
{
    return g722_decode_init(NULL, 64000, 0);
}
void resip_g722_dec_free(void* h)
{
    if (h) g722_decode_free((g722_decode_state_t*)h);
}
int resip_g722_decode_st(void* h, const uint8_t* data, int n, int16_t* out)
{
    if (!h || !data || !out || n <= 0) return -1;
    return g722_decode((g722_decode_state_t*)h, out, data, n);
}
int resip_g722_encode(const int16_t* pcm, int n, uint8_t* out)
{
    void* h = resip_g722_enc_new();
    if (!h) return -2;
    int bytes = resip_g722_encode_st(h, pcm, n, out);
    resip_g722_enc_free(h);
    return bytes;
}
int resip_g722_decode(const uint8_t* data, int n, int16_t* out)
{
    void* h = resip_g722_dec_new();
    if (!h) return -2;
    int samples = resip_g722_decode_st(h, data, n, out);
    resip_g722_dec_free(h);
    return samples;
}
#endif  // RESIPSIP_WITH_G722

// -------------------------------------------------------------------- AMR-NB
#ifdef RESIPSIP_WITH_AMR_NB
void* resip_amr_enc_new(void)
{
    return Encoder_Interface_init(0);
}
void resip_amr_enc_free(void* h)
{
    if (h) Encoder_Interface_exit(h);
}
int resip_amr_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out)
{
    if (!h || !pcm || !out || n != 160) return -1;  // one 20 ms frame @8 kHz
    return Encoder_Interface_Encode(h, MR122, pcm, out, 0);
}
void* resip_amr_dec_new(void)
{
    return Decoder_Interface_init();
}
void resip_amr_dec_free(void* h)
{
    if (h) Decoder_Interface_exit(h);
}
int resip_amr_decode_st(void* h, const uint8_t* data, int n, int16_t* out)
{
    if (!h || !data || !out || n <= 0) return -1;
    Decoder_Interface_Decode(h, data, out, 0);
    return 160;
}
int resip_amr_encode(const int16_t* pcm, int n, uint8_t* out)
{
    void* h = resip_amr_enc_new();
    if (!h) return -2;
    int bytes = resip_amr_encode_st(h, pcm, n, out);
    resip_amr_enc_free(h);
    return bytes;
}
int resip_amr_decode(const uint8_t* data, int n, int16_t* out)
{
    void* h = resip_amr_dec_new();
    if (!h) return -2;
    int samples = resip_amr_decode_st(h, data, n, out);
    resip_amr_dec_free(h);
    return samples;
}
#endif  // RESIPSIP_WITH_AMR_NB

// --------------------------------------------------------------------- G.729
#ifdef RESIPSIP_WITH_G729
void* resip_g729_enc_new(void)
{
    return initBcg729EncoderChannel(0);
}
void resip_g729_enc_free(void* h)
{
    if (h) closeBcg729EncoderChannel((bcg729EncoderChannelContextStruct*)h);
}
int resip_g729_encode_st(void* h, const int16_t* pcm, int n, uint8_t* out)
{
    if (!h || !pcm || !out || n != 80) return -1;  // one 10 ms frame @8 kHz
    uint8_t len = 0;
    bcg729Encoder((bcg729EncoderChannelContextStruct*)h, pcm, out, &len);
    return (int)len;  // 10 bytes
}
void* resip_g729_dec_new(void)
{
    return initBcg729DecoderChannel();
}
void resip_g729_dec_free(void* h)
{
    if (h) closeBcg729DecoderChannel((bcg729DecoderChannelContextStruct*)h);
}
int resip_g729_decode_st(void* h, const uint8_t* data, int n, int16_t* out)
{
    if (!h || !data || !out || n != 10) return -1;
    bcg729Decoder((bcg729DecoderChannelContextStruct*)h, data, (uint8_t)n, 0, 0, 0, out);
    return 80;
}
int resip_g729_encode(const int16_t* pcm, int n, uint8_t* out)
{
    void* h = resip_g729_enc_new();
    if (!h) return -2;
    int bytes = resip_g729_encode_st(h, pcm, n, out);
    resip_g729_enc_free(h);
    return bytes;
}
int resip_g729_decode(const uint8_t* data, int n, int16_t* out)
{
    void* h = resip_g729_dec_new();
    if (!h) return -2;
    int samples = resip_g729_decode_st(h, data, n, out);
    resip_g729_dec_free(h);
    return samples;
}
#endif  // RESIPSIP_WITH_G729
