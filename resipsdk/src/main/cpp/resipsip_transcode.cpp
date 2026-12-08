// G.711 <-> Opus transcoding for the reSIProcate AAR (round 2).
// See resipsip_transcode.h. Same honest scope as oSIP/Sofia
// (media/transcode.c): codec-level only, the engine stays single-codec
// per call.
//
// Pipeline: G.711 (8 kHz, 160 bytes = 20 ms) -> PCM 8 kHz -> SpeexDSP
// resample to 16 kHz (320 samples) -> Opus encode (VOIP, 32000 bps,
// FEC on, loss 10%). Reverse: Opus decode (16 kHz, 320 samples) ->
// resample to 8 kHz (160 samples) -> G.711 encode.
//
// Opus runs at 16 kHz (see the header): at 48 kHz the VOIP encoder
// measures corr 0.82 / MSE 0.36 on a narrowband sweep, at 16 kHz it
// measures corr 0.9956 / MSE 0.0088.
//
// The SpeexDSP resampler has filter latency, so each direction keeps a
// small accumulator: a call returns a full 20 ms frame once one is
// available, and 0 while it is still priming. The resamplers are
// primed with silence at creation, so in steady state every call
// returns a frame.
#include "resipsip_transcode.h"

#if defined(RESIPSIP_WITH_TRANSCODE) && defined(RESIPSIP_WITH_G711) && \
    defined(RESIPSIP_WITH_ADDITIVE_VOICE) && defined(RESIPSIP_WITH_OPUS)
#define RESIP_TRANSCODE_ENABLED 1
#endif

#ifdef RESIP_TRANSCODE_ENABLED
#include "resipsip_audio.h"

#include <opus/opus.h>

#include <stdlib.h>
#include <string.h>

#define RESIP_TC_FRAME16 320   /* 20 ms @ 16 kHz */
#define RESIP_TC_FRAME8 160    /* 20 ms @ 8 kHz */
#define RESIP_TC_ACC 640       /* accumulator: 2 frames @ 16 kHz */

struct ResipTranscode {
    int g711_type;  /* 0 = ulaw, 1 = alaw */
    OpusEncoder* enc;
    OpusDecoder* dec;
    void* rs_up;    /* 8 kHz -> 16 kHz */
    void* rs_down;  /* 16 kHz -> 8 kHz */
    int16_t up_acc[RESIP_TC_ACC];
    int up_n;
    int16_t down_acc[RESIP_TC_ACC];
    int down_n;
};

/* Feed silence through a resampler until it starts producing output
 * (absorbs the filter latency at creation, so the first real frame
 * already yields a full 20 ms frame). */
static void prime_resampler(void* rs, int frame_in)
{
    int16_t zeros[RESIP_TC_FRAME16];  /* 320 >= both frame sizes */
    int16_t out[RESIP_TC_ACC];
    int i;
    memset(zeros, 0, sizeof(zeros));
    for (i = 0; i < 20; i++)
    {
        int n = resip_resample(rs, zeros, frame_in, out, RESIP_TC_ACC);
        if (n > 0) break;
    }
}

void* resip_transcode_new(int g711_type)
{
    ResipTranscode* t = (ResipTranscode*)calloc(1, sizeof(*t));
    int err = 0;
    if (!t) return NULL;
    t->g711_type = (g711_type == RESIP_TRANSCODE_ALAW)
                       ? RESIP_TRANSCODE_ALAW
                       : RESIP_TRANSCODE_ULAW;
    t->enc = opus_encoder_create(16000, 1, OPUS_APPLICATION_VOIP, &err);
    if (!t->enc || err != OPUS_OK)
    {
        free(t);
        return NULL;
    }
    opus_encoder_ctl(t->enc, OPUS_SET_BITRATE(32000));
    opus_encoder_ctl(t->enc, OPUS_SET_COMPLEXITY(5));
    opus_encoder_ctl(t->enc, OPUS_SET_INBAND_FEC(1));
    opus_encoder_ctl(t->enc, OPUS_SET_PACKET_LOSS_PERC(10));
    t->dec = opus_decoder_create(16000, 1, &err);
    if (!t->dec || err != OPUS_OK)
    {
        opus_encoder_destroy(t->enc);
        free(t);
        return NULL;
    }
    t->rs_up = resip_resampler_new(8000, 16000);
    t->rs_down = resip_resampler_new(16000, 8000);
    if (!t->rs_up || !t->rs_down)
    {
        if (t->rs_up) resip_resampler_free(t->rs_up);
        if (t->rs_down) resip_resampler_free(t->rs_down);
        opus_decoder_destroy(t->dec);
        opus_encoder_destroy(t->enc);
        free(t);
        return NULL;
    }
    prime_resampler(t->rs_up, RESIP_TC_FRAME8);
    prime_resampler(t->rs_down, RESIP_TC_FRAME16);
    return t;
}

static int g711_decode(ResipTranscode* t, const uint8_t* g711, int n,
                       int16_t* pcm)
{
    if (t->g711_type == RESIP_TRANSCODE_ALAW)
        return resip_g711_alaw_decode(g711, n, pcm);
    return resip_g711_ulaw_decode(g711, n, pcm);
}

static int g711_encode(ResipTranscode* t, const int16_t* pcm, int n,
                       uint8_t* out)
{
    if (t->g711_type == RESIP_TRANSCODE_ALAW)
        return resip_g711_alaw_encode(pcm, n, out);
    return resip_g711_ulaw_encode(pcm, n, out);
}

int resip_transcode_g711_to_opus(void* h, const uint8_t* g711, int g711_len,
                                 uint8_t* opus_out, int opus_cap)
{
    ResipTranscode* t = (ResipTranscode*)h;
    int16_t pcm8[RESIP_TC_FRAME8];
    int16_t pcm16[RESIP_TC_ACC];
    int n, out_len;
    if (!t || !g711 || !opus_out || g711_len != RESIP_TC_FRAME8 ||
        opus_cap <= 0)
        return -1;
    if (g711_decode(t, g711, g711_len, pcm8) < 0) return -1;
    n = resip_resample(t->rs_up, pcm8, RESIP_TC_FRAME8, pcm16, RESIP_TC_ACC);
    if (n < 0) return -1;
    if (n > 0)
    {
        if (t->up_n + n > RESIP_TC_ACC) return -1;  /* should not happen */
        memcpy(t->up_acc + t->up_n, pcm16, (size_t)n * sizeof(int16_t));
        t->up_n += n;
    }
    if (t->up_n < RESIP_TC_FRAME16) return 0;  /* still priming */
    out_len = opus_encode(t->enc, t->up_acc, RESIP_TC_FRAME16, opus_out,
                          (opus_int32)opus_cap);
    if (out_len < 0) return -1;
    /* Shift the leftover (< one frame) to the front. */
    t->up_n -= RESIP_TC_FRAME16;
    if (t->up_n > 0)
        memmove(t->up_acc, t->up_acc + RESIP_TC_FRAME16,
                (size_t)t->up_n * sizeof(int16_t));
    return out_len;
}

int resip_transcode_opus_to_g711(void* h, const uint8_t* opus, int opus_len,
                                 uint8_t* g711_out, int g711_cap)
{
    ResipTranscode* t = (ResipTranscode*)h;
    int16_t pcm16[RESIP_TC_FRAME16];
    int16_t pcm8[RESIP_TC_ACC];
    int n, out_len;
    if (!t || !opus || !g711_out || opus_len <= 0 || g711_cap < RESIP_TC_FRAME8)
        return -1;
    n = opus_decode(t->dec, opus, opus_len, pcm16, RESIP_TC_FRAME16, 0);
    if (n < 0) return -1;
    if (n > 0)
    {
        int m = resip_resample(t->rs_down, pcm16, n, pcm8, RESIP_TC_ACC);
        if (m < 0) return -1;
        if (t->down_n + m > RESIP_TC_ACC) return -1;  /* should not happen */
        memcpy(t->down_acc + t->down_n, pcm8, (size_t)m * sizeof(int16_t));
        t->down_n += m;
    }
    if (t->down_n < RESIP_TC_FRAME8) return 0;  /* still priming */
    out_len = g711_encode(t, t->down_acc, RESIP_TC_FRAME8, g711_out);
    if (out_len < 0) return -1;
    t->down_n -= RESIP_TC_FRAME8;
    if (t->down_n > 0)
        memmove(t->down_acc, t->down_acc + RESIP_TC_FRAME8,
                (size_t)t->down_n * sizeof(int16_t));
    return out_len;
}

void resip_transcode_free(void* h)
{
    ResipTranscode* t = (ResipTranscode*)h;
    if (!t) return;
    if (t->rs_up) resip_resampler_free(t->rs_up);
    if (t->rs_down) resip_resampler_free(t->rs_down);
    if (t->dec) opus_decoder_destroy(t->dec);
    if (t->enc) opus_encoder_destroy(t->enc);
    free(t);
}

#else /* feature not built: stubs so linking never breaks */

void* resip_transcode_new(int g711_type)
{
    (void)g711_type;
    return NULL;
}

int resip_transcode_g711_to_opus(void* h, const uint8_t* g711, int g711_len,
                                 uint8_t* opus_out, int opus_cap)
{
    (void)h;
    (void)g711;
    (void)g711_len;
    (void)opus_out;
    (void)opus_cap;
    return -1;
}

int resip_transcode_opus_to_g711(void* h, const uint8_t* opus, int opus_len,
                                 uint8_t* g711_out, int g711_cap)
{
    (void)h;
    (void)opus;
    (void)opus_len;
    (void)g711_out;
    (void)g711_cap;
    return -1;
}

void resip_transcode_free(void* h) { (void)h; }

#endif /* RESIP_TRANSCODE_ENABLED */
