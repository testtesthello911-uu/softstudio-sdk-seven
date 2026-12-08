// RTCP feedback helpers for the reSIProcate AAR (round 2).
//
// Pure C, no sockets, no dependencies — the RTP engine (resipsip_rtp.cpp)
// owns the transport (reflow RTCP Flow) and calls these to build/parse
// packets. The NACK build/parse is adapted from the oSIP advance
// (media/rtcp.c: rtcp_build_nack/rtcp_parse_nack), including the
// uint16_t BLP wraparound fix (oSIP bug #2: the BLP bit was computed
// from the raw int difference, which goes negative across the
// 65535->0 wrap). The adaptive-Opus ladder follows oSIP's oc_adapt
// (media/opuscodec.c:82): level-based with hysteresis — drop fast on a
// bad line, rise only after 2 consecutive clean evaluations.
//
// Gating: everything here is under RESIPSIP_WITH_RTCP_FB. The engine
// compiles this file only when that option is on; the host rtcp_test.c
// compiles it directly with -DRESIPSIP_WITH_RTCP_FB=1.
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RESIP_RTCP_SR 200
#define RESIP_RTCP_RR 201
#define RESIP_RTCP_SDES 202
#define RESIP_RTCP_BYE 203
#define RESIP_RTCP_FB 205        /* RFC 4585 RTCP feedback (Generic NACK, FMT=1) */
#define RESIP_RTCP_FB_NACK_FMT 1

/* Build a Generic NACK (RFC 4585, PT=205, FMT=1). seqs = missing RTP
 * sequence numbers (count n, sorted ascending, span <= 17 per PID/BLP
 * pair; up to 4 pairs = 64 missing seqs). Returns the packet length
 * (12 + 4 * pairs) or -1 when the buffer is too small / n == 0. */
int resip_rtcp_build_nack(uint8_t* buf, int cap, uint32_t ssrc_sender,
                          uint32_t ssrc_media, const uint16_t* seqs, int n);

/* Parse a Generic NACK packet. Writes the missing sequence numbers into
 * seqs[] (max n entries, in ascending order) and the two SSRCs.
 * Returns the number of seqs written, or -1 when the packet is not a
 * Generic NACK (wrong PT/FMT/version, too short). */
int resip_rtcp_parse_nack(const uint8_t* b, int len, uint32_t* ssrc_sender,
                          uint32_t* ssrc_media, uint16_t* seqs, int n);

/* Is this buffer an RTCP packet at all (version 2, PT 200..207, length
 * sane)? 1 = yes, 0 = no. (RTP packets have PT < 128 in the second byte
 * with the marker bit; RTCP PTs are 200+.) */
int resip_rtcp_is_rtcp(const uint8_t* b, int len);

/* Parse an RTCP Receiver Report (or Sender Report) compound packet and
 * find the report block for my_ssrc. On success fills fraction_lost
 * (0..255), jitter (RTP clock units), lsr/dlsr (for RTT) and returns 0.
 * Returns -1 when the data is not an RR/SR or has no block for my_ssrc.
 * Any out pointer may be NULL. */
int resip_rtcp_parse_rr(const uint8_t* b, int len, uint32_t my_ssrc,
                        uint8_t* fraction_lost, uint32_t* jitter,
                        uint32_t* lsr, uint32_t* dlsr);

/* --- Adaptive Opus bitrate (oSIP oc_adapt pattern) ------------------ */
/* Levels: 0=16000, 1=24000, 2=32000, 3=48000 bps. Start level 2. */
#define RESIP_OPUS_LEVELS 4
extern const int resip_opus_bitrates[RESIP_OPUS_LEVELS];

typedef struct {
    int level;       /* 0..3 */
    int good;        /* consecutive clean evaluations */
    int loss_perc;   /* OPUS_SET_PACKET_LOSS_PERC value, 2..30 */
} resip_opus_adapt_t;

void resip_opus_adapt_init(resip_opus_adapt_t* s);
/* loss_pct: 0..100 (<0 = unknown, keep loss_perc); rtt_ms: <0 = unknown.
 * fresh: 1 = a new 1 s evaluation (the caller evaluates once per second).
 * Returns 1 when the bitrate or loss_perc changed (caller applies via
 * opus_encoder_ctl), 0 when nothing changed. */
int resip_opus_adapt(resip_opus_adapt_t* s, double loss_pct, double rtt_ms,
                     int fresh);
int resip_opus_adapt_bitrate(const resip_opus_adapt_t* s);

/* --- RTX retransmit cache (RFC 4585 retransmission buffer) ---------- */
/* 64 slots (the RFC 4585 minimum), keyed by 16-bit sequence number.
 * A slot is valid only when its stored seq equals the requested seq,
 * so wrap-around and stale entries (64 packets old) can never alias.
 * The cache is single-threaded by design: the RTP engine's worker
 * thread is the only writer (send path) and the only reader (RTCP
 * drain) — no lock is needed. */
#define RESIP_RTX_SLOTS 64
#define RESIP_RTX_MAXPL 1500

typedef struct {
    uint16_t seq;
    uint32_t ts;
    int len;  /* 0 = slot empty */
    uint8_t data[RESIP_RTX_MAXPL];
} resip_rtx_slot_t;

typedef struct {
    resip_rtx_slot_t slot[RESIP_RTX_SLOTS];
} resip_rtx_t;

void resip_rtx_init(resip_rtx_t* c);
void resip_rtx_store(resip_rtx_t* c, uint16_t seq, uint32_t ts,
                     const uint8_t* pl, int len);
/* Fetch a cached packet: writes the payload to out (cap bytes) and the
 * RTP timestamp to *ts. Returns the payload length, or -1 when the seq
 * is not cached (too old, never sent, or evicted). */
int resip_rtx_fetch(const resip_rtx_t* c, uint16_t seq, uint32_t* ts,
                    uint8_t* out, int cap);

#ifdef __cplusplus
}
#endif
