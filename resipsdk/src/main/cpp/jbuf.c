/* Adaptive jitter buffer for encoded RTP frames — vendored from the
 * eXosip/SipTalk sipsdk in this same repo (sip-libraries/eXosip/
 * sipsdk/src/main/cpp/media/jbuf.{h,c}), written for the eXosip
 * feature-add. Copied verbatim except for this note; the code is plain
 * C with no dependencies, so it compiles as-is in the reSIProcate AAR.
 * Used by the RTP media engine (resipsip_rtp.cpp): packets go in with
 * jb_put() (RTP thread), one frame per playout tick comes out with
 * jb_pop(); JB_LOST tells the caller to conceal (PLC / Opus FEC). */
#include "jbuf.h"
#include <string.h>
#include <stdlib.h>
#include <math.h>

#define DEF_FRAME_MS 20
#define SHRINK_EVERY_MS 2000.0     /* reduce the target by one frame at most this often */
#define SDIFF(a, b) ((int32_t) ((uint32_t) (a) - (uint32_t) (b)))   /* wrap-safe sequence compare */
#define CATCHUP_FRAMES 4           /* depth above target + this many frames: skip one frame per pop */
#define STALL_POPS 10              /* consecutive empty pops (200 ms) that count as a real stall: re-prebuffer */

/* TEST-ONLY (attempt 13): RESIP_TEST_JB_FIXED=1 freezes the jitter-buffer
 * target at its initial value (adapt() becomes a no-op). Lets a CI run
 * isolate "JB adaptation" from "poll/tick drift" without a code change.
 * Unset = normal adaptive behaviour. Follows the RESIP_TEST_AEC_OFF
 * precedent in resipsip_audio.cpp. */
static int g_jb_fixed = -1;

static int clampi(int v, int lo, int hi) { return v < lo ? lo : v > hi ? hi : v; }

void jb_init(jbuf_t *j, int clock_rate, int min_ms, int max_ms) {
    memset(j, 0, sizeof *j);
    j->clock_rate = clock_rate > 0 ? clock_rate : 8000;
    j->frame_ms = DEF_FRAME_MS;
    jb_set_range(j, min_ms, max_ms);
    j->target_ms = j->min_ms;
    if (g_jb_fixed < 0) {
        const char* v = getenv("RESIP_TEST_JB_FIXED");
        g_jb_fixed = (v && v[0] == '1') ? 1 : 0;
    }
}

void jb_set_range(jbuf_t *j, int min_ms, int max_ms) {
    if (min_ms < 0) min_ms = 0;
    if (max_ms < min_ms) max_ms = min_ms;
    if (max_ms > (JB_SLOTS - 8) * 10) max_ms = (JB_SLOTS - 8) * 10;      /* never more than the ring can hold (at 10 ms frames) */
    if (min_ms > max_ms) min_ms = max_ms;
    j->min_ms = min_ms; j->max_ms = max_ms;
    j->target_ms = clampi(j->target_ms, min_ms, max_ms);
}

void jb_set_frame_ms(jbuf_t *j, int ms) {
    if (ms <= 0) { j->frame_fixed = 0; return; }
    j->frame_ms = clampi(ms, 10, 80); j->frame_fixed = 1;
}

void jb_reset(jbuf_t *j) {
    memset(j->slot, 0, sizeof j->slot);
    j->init = 0; j->playing = 0; j->have_prev = 0; j->jitter_ms = 0; j->last_skip = j->no_learn = 0;
    j->next_seq = j->hi_seq = j->last_ts = 0; j->empty_runs = 0;
    j->target_ms = clampi(j->target_ms, j->min_ms, j->max_ms);
}

static int frames_for(const jbuf_t *j, int ms) { return (ms + j->frame_ms - 1) / j->frame_ms; }

int jb_depth_frames(const jbuf_t *j) {
    return (j->init && SDIFF(j->hi_seq, j->next_seq) >= 0) ? SDIFF(j->hi_seq, j->next_seq) + 1 : 0;
}

static void restart(jbuf_t *j, uint32_t seq) {
    memset(j->slot, 0, sizeof j->slot);
    j->init = 1; j->playing = 0; j->next_seq = j->hi_seq = seq; j->have_prev = 0; j->last_skip = j->no_learn = 0; j->empty_runs = 0;
}

/* wanted delay: one frame plus three times the jitter, in whole frames, inside [min, max] */
static void adapt(jbuf_t *j, double now_ms) {
    if (g_jb_fixed) return;  /* TEST-ONLY freeze (RESIP_TEST_JB_FIXED=1) */
    int want = frames_for(j, (int) ceil(j->frame_ms + 3.0 * j->jitter_ms)) * j->frame_ms;
    want = clampi(want, j->min_ms, j->max_ms);
    if (want > j->target_ms) { j->target_ms = want; j->last_lower_ms = now_ms; }
    else if (want < j->target_ms && now_ms - j->last_lower_ms >= SHRINK_EVERY_MS) {
        j->target_ms = clampi(j->target_ms - j->frame_ms, want > j->min_ms ? want : j->min_ms, j->max_ms);
        j->last_lower_ms = now_ms;
    }
}

int jb_put(jbuf_t *j, double now_ms, uint16_t seq16, uint32_t ts, int marker, const uint8_t *pl, int len) {
    uint32_t seq;
    jb_slot_t *s;
    if (len < 0 || len > JB_MAXPL) { j->st.bad++; return 0; }

    if (!j->init) { restart(j, seq16); seq = seq16; j->last_ts = ts; }
    else {
        int16_t d = (int16_t) (seq16 - (uint16_t) j->hi_seq);              /* signed distance to the highest seq */
        seq = j->hi_seq + (uint32_t) (int32_t) d;
        if (SDIFF(seq, j->next_seq) >= JB_SLOTS - 1 ||               /* too far ahead for the ring */
            SDIFF(j->next_seq, seq) > 3 * JB_SLOTS) {                /* far behind: remote restarted */
            j->st.resyncs++; restart(j, seq16); seq = seq16; j->last_ts = ts;
        }
    }

    if (SDIFF(seq, j->next_seq) < 0 && j->playing) { j->st.late++; return 0; }       /* its turn has passed */
    if (SDIFF(seq, j->next_seq) < 0) j->next_seq = seq;                              /* still prebuffering: accept earlier packet */

    s = &j->slot[seq % JB_SLOTS];
    if (s->used && s->seq == seq) { j->st.dup++; return 0; }

    /* learn packet duration from consecutive timestamps */
    if (!j->frame_fixed && !j->no_learn && SDIFF(seq, j->hi_seq) == 1 && ts != j->last_ts && !marker) {
        int ms = (int) lround((double) (uint32_t) (ts - j->last_ts) * 1000.0 / j->clock_rate);
        if (ms >= 10 && ms <= 80) j->frame_ms = ms;
    }
    /* RFC 3550 interarrival jitter, kept in ms */
    if (SDIFF(seq, j->hi_seq) >= 0) {
        double transit = now_ms - (double) ts * 1000.0 / j->clock_rate;
        if (j->have_prev && !marker) {
            double dv = fabs(transit - j->prev_transit);
            if (dv < 2000.0) j->jitter_ms += (dv - j->jitter_ms) / 16.0;   /* ignore talkspurt / clock jumps */
        }
        j->prev_transit = transit; j->have_prev = 1;
    }
    if (SDIFF(seq, j->hi_seq) > 0) { j->hi_seq = seq; j->last_ts = ts; }

    j->no_learn = 0;
    s->used = 1; s->skip = 0; s->seq = seq; s->ts = ts; s->marker = marker; s->len = len;
    if (len) memcpy(s->data, pl, (size_t) len);
    j->st.received++;
    adapt(j, now_ms);
    return 1;
}

int jb_skip(jbuf_t *j, uint16_t seq16, uint32_t ts) {
    uint32_t seq;
    jb_slot_t *s;
    int16_t d;
    if (!j->init) return 0;
    d = (int16_t) (seq16 - (uint16_t) j->hi_seq);
    seq = j->hi_seq + (uint32_t) (int32_t) d;
    if (SDIFF(seq, j->next_seq) < 0 || SDIFF(seq, j->next_seq) >= JB_SLOTS - 1) return 0;
    s = &j->slot[seq % JB_SLOTS];
    if (s->used && s->seq == seq) return 0;
    s->used = 1; s->skip = 1; s->seq = seq; s->ts = ts; s->marker = 0; s->len = 0;
    if (SDIFF(seq, j->hi_seq) > 0) j->hi_seq = seq;
    j->no_learn = 1;                                          /* the next audio timestamp jumps over the event */
    return 1;
}

int jb_pop(jbuf_t *j, double now_ms, uint8_t *out, int *len, uint32_t *ts) {
    jb_slot_t *s;
    (void) now_ms;
    *len = 0;
    if (!j->init) return JB_EMPTY;

    while (SDIFF(j->hi_seq, j->next_seq) >= 0) {             /* event numbers take no playout time */
        s = &j->slot[j->next_seq % JB_SLOTS];
        if (s->used && s->seq == j->next_seq && s->skip) { s->used = 0; s->skip = 0; j->next_seq++; j->st.ev_skipped++; j->last_skip = 1; }
        else break;
    }
    if (!j->playing) {                                      /* prebuffering */
        if (jb_depth_frames(j) * j->frame_ms < j->target_ms || jb_depth_frames(j) == 0) return JB_EMPTY;
        j->playing = 1;
    }
    if (SDIFF(j->next_seq, j->hi_seq) > 0) {                          /* nothing left: underrun */
        if (!j->last_skip) {                                  /* a pause after a DTMF event is not a network underrun */
            /* A brief underrun (scheduling noise, a late packet) must NOT
             * reset the playout delay: stay playing and emit silence for
             * this tick. Resetting to prebuffering AND growing the target
             * on every underrun ratchets the delay up a frame per
             * underrun and steps the end-to-end lag mid-call (attempt 12:
             * lag 53 -> 113 ms in one second). Only a sustained stall
             * (STALL_POPS consecutive empty pops = 200 ms with no packets
             * at all) re-prebuffers, at the CURRENT target (no growth).
             * The target still follows measured jitter via adapt(). */
            if (j->empty_runs == 0) j->st.underruns++;
            j->empty_runs++;
            if (j->empty_runs >= STALL_POPS) {
                j->playing = 0;
                j->empty_runs = 0;
            }
        }
        return JB_EMPTY;
    }
    /* catch up after a burst: drop the oldest frames until depth is near the target again */
    while (jb_depth_frames(j) > frames_for(j, j->target_ms) + CATCHUP_FRAMES) {
        s = &j->slot[j->next_seq % JB_SLOTS];
        if (s->used && s->seq == j->next_seq) { s->used = 0; s->skip = 0; }
        j->next_seq++; j->st.skipped++;
    }
    s = &j->slot[j->next_seq % JB_SLOTS];
    if (s->used && s->seq == j->next_seq) {
        *len = s->len; if (s->len) memcpy(out, s->data, (size_t) s->len);
        if (ts) *ts = s->ts;
        s->used = 0; j->next_seq++; j->last_skip = 0; j->empty_runs = 0;
        return JB_FRAME;
    }
    j->next_seq++; j->st.lost++; j->empty_runs = 0;             /* later packets exist, this one never came */
    return JB_LOST;
}

int jb_peek(const jbuf_t *j, const uint8_t **pl, int *len) {
    const jb_slot_t *s;
    if (!j->init) return 0;
    s = &j->slot[j->next_seq % JB_SLOTS];
    if (!s->used || s->seq != j->next_seq || s->skip || s->len <= 0) return 0;
    *pl = s->data; *len = s->len;
    return 1;
}

void jb_stats(const jbuf_t *j, jb_stats_t *out) {
    *out = j->st;
    out->target_ms = j->target_ms; out->frame_ms = j->frame_ms;
    out->depth_ms = jb_depth_frames(j) * j->frame_ms;
    out->jitter_ms = j->jitter_ms;
}
