/* Adaptive jitter buffer for encoded RTP frames — vendored from the
 * eXosip/SipTalk sipsdk in this same repo (sip-libraries/eXosip/
 * sipsdk/src/main/cpp/media/jbuf.{h,c}), written for the eXosip
 * feature-add. Copied verbatim except for this note; the code is plain
 * C with no dependencies, so it compiles as-is in the reSIProcate AAR.
 * Used by the RTP media engine (resipsip_rtp.cpp): packets go in with
 * jb_put() (RTP thread), one frame per playout tick comes out with
 * jb_pop(); JB_LOST tells the caller to conceal (PLC / Opus FEC). */
#ifndef SIPSDK_JBUF_H
#define SIPSDK_JBUF_H
/* Part 3 / step 1: adaptive jitter buffer for encoded RTP frames.
 *
 * Packets go in with jb_put() (RTP thread), one frame per playout tick comes out with jb_pop()
 * (device thread).  Output is in sequence order: reordered packets are fixed, duplicates and
 * late packets are dropped, a missing packet is reported as JB_LOST so that the caller can
 * conceal it (step 2: PLC).  The target delay follows the measured network jitter:
 * it grows at once and shrinks slowly.  No locking here: the owner serialises access.
 * Time is passed in (ms, monotonic) so the code can be tested without a clock. */
#include <stdint.h>

/* Plain C: when included from C++ (resipsip_rtp.cpp), the jb_* symbols
 * must keep C linkage, or the C++ compiler mangles them and the linker
 * cannot find the definitions from jbuf.c (compiled as C by CMake).
 * The host test did not hit this because g++ compiles both as C++. */
#ifdef __cplusplus
extern "C" {
#endif

#define JB_SLOTS 64                 /* ring of packets, indexed by extended sequence number */
#define JB_MAXPL 640                /* largest payload kept (80 ms of G.711) */

enum { JB_EMPTY = 0, JB_FRAME = 1, JB_LOST = 2 };

typedef struct {
    int used, skip; uint32_t seq; uint32_t ts; int marker, len;   /* skip: not audio (telephone-event), only keeps the numbering */
    uint8_t data[JB_MAXPL];
} jb_slot_t;

typedef struct {
    uint32_t received, late, dup, bad;     /* packets: accepted / arrived after their turn / duplicates / too big */
    uint32_t lost;                         /* JB_LOST reported to the caller */
    uint32_t skipped;                      /* frames dropped to catch up after a burst */
    uint32_t underruns;                    /* buffer ran dry (JB_EMPTY while playing) */
    uint32_t resyncs;                      /* sequence jumps / SSRC changes that restarted the buffer */
    uint32_t ev_skipped;                   /* non-audio (DTMF event) sequence numbers passed over without a loss report */
    int target_ms, depth_ms, frame_ms;
    double jitter_ms;
} jb_stats_t;

typedef struct {
    jb_slot_t slot[JB_SLOTS];
    int init, playing;
    int clock_rate;                        /* RTP clock of the stream (8000 for G.711 / G.722, 48000 Opus) */
    int frame_ms, frame_fixed;             /* packet duration, learnt from timestamps unless fixed */
    int min_ms, max_ms, target_ms;
    uint32_t next_seq, hi_seq, last_ts;    /* next to play / highest received (extended) / ts of last put */
    int have_prev; double prev_transit, jitter_ms, last_arrival;
    double last_lower_ms;                  /* when the target was last reduced */
    int last_skip, no_learn;               /* a skipped number was the last thing played / the next put follows one */
    int empty_runs;                        /* consecutive JB_EMPTY pops while playing (sustained stall detector) */
    jb_stats_t st;
} jbuf_t;

void jb_init(jbuf_t *j, int clock_rate, int min_ms, int max_ms);   /* also used for a new call */
void jb_set_range(jbuf_t *j, int min_ms, int max_ms);
void jb_set_frame_ms(jbuf_t *j, int ms);       /* 0 = learn from the stream (default 20) */
void jb_reset(jbuf_t *j);                      /* drop all packets, keep configuration and statistics */
/* a sequence number used by a non-audio packet (RFC 4733 event) of the same stream: it is passed over silently when its
 * turn comes, no JB_LOST, no underrun penalty. 1 = noted, 0 = ignored (before the first audio packet, late, too far). */
int  jb_skip(jbuf_t *j, uint16_t seq, uint32_t ts);
int  jb_put(jbuf_t *j, double now_ms, uint16_t seq, uint32_t ts, int marker, const uint8_t *pl, int len);   /* 1 stored, 0 dropped */
/* returns JB_FRAME (payload copied to out, *len set, *ts = rtp timestamp), JB_LOST or JB_EMPTY */
int  jb_pop(jbuf_t *j, double now_ms, uint8_t *out, int *len, uint32_t *ts);
/* right after JB_LOST: the audio frame that follows the lost one, if it has arrived (Opus in-band FEC lives in it). 1 = *pl / *len set, 0 = not there */
int  jb_peek(const jbuf_t *j, const uint8_t **pl, int *len);
int  jb_depth_frames(const jbuf_t *j);
void jb_stats(const jbuf_t *j, jb_stats_t *out);

#ifdef __cplusplus
}  /* extern "C" */
#endif
#endif
