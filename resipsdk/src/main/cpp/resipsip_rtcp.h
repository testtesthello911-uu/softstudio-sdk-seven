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

/* --- RTCP Sender Report (RFC 3550 §6.4.1) + RTT --------------------- */
/* NTP wall clock now (NTP epoch = Unix epoch + 2208988800 s).
 * Writes the 64-bit NTP timestamp as msw (seconds) / lsw (fraction). */
void resip_ntp_now(uint32_t* msw, uint32_t* lsw);

/* One RTCP report block (the 24 bytes after the sender SSRC in an
 * RR, or after the 20-byte sender info in an SR). */
typedef struct {
    uint32_t ssrc;
    uint8_t fraction;
    int32_t cum_lost;
    uint32_t ext_seq;
    uint32_t jitter;
    uint32_t lsr;
    uint32_t dlsr;
} resip_rtcp_report_block_t;

/* Build a Sender Report: header + sender SSRC + sender info (NTP
 * timestamp, RTP timestamp, sender packet/octet counts) + optionally
 * one report block (rb != NULL, RC=1). Returns the packet length
 * (28 without, 52 with a report block) or -1 when the buffer is too
 * small. The engine sends SR (not RR) every 5 s — we are a sender,
 * and only SR carries the NTP timestamp the peer needs to fill its
 * RR's LSR/DLSR, which is what makes our RTT measurable. */
int resip_rtcp_build_sr(uint8_t* buf, int cap, uint32_t ssrc,
                        uint32_t ntp_msw, uint32_t ntp_lsw, uint32_t rtp_ts,
                        uint32_t pkt_count, uint32_t octet_count,
                        const resip_rtcp_report_block_t* rb);

/* Parse an SR compound packet and read the sender-info NTP timestamp
 * of the first SR sub-packet (plus its sender SSRC). Returns 0 on
 * success, -1 when there is no SR. Any out pointer may be NULL.
 * The engine stores the peer's SR NTP so its own SR/RR report block
 * can carry the matching LSR/DLSR. */
int resip_rtcp_parse_sr_sender(const uint8_t* b, int len,
                               uint32_t* ssrc_sender, uint32_t* ntp_msw,
                               uint32_t* ntp_lsw);

/* RTT from an incoming RR/SR report block (RFC 3550 §6.4.1):
 * RTT = (now - LSR) - DLSR, all in NTP 1/65536 s units. now is our
 * current NTP time (resip_ntp_now); lsr/dlsr come from parse_rr.
 * Returns the RTT in ms, or -1 when it cannot be computed (LSR 0 =
 * the peer never saw our SR, negative / absurd delay). */
int resip_rtcp_rtt_ms(uint32_t now_msw, uint32_t now_lsw, uint32_t lsr,
                      uint32_t dlsr);

/* --- Adaptive Opus bitrate (oSIP oc_adapt pattern) ------------------ */
/* Legacy levels: 0=16000, 1=24000, 2=32000, 3=48000 bps. Start level 2. */
#define RESIP_OPUS_LEVELS 4
extern const int resip_opus_bitrates[RESIP_OPUS_LEVELS];

/* Wave 2 profiles (W2 §2.1, SDK 6 ladder): the top tier and the
 * jitter-buffer target depend on the profile. */
#define RESIP_OPUS_PROFILE_LOW 0
#define RESIP_OPUS_PROFILE_MEDIUM 1
#define RESIP_OPUS_PROFILE_HIGH 2
#define RESIP_OPUS_PROFILE_BEST 3
#define RESIP_OPUS_PROFILES 4
extern const int resip_opus_profile_bitrates[RESIP_OPUS_PROFILES][RESIP_OPUS_LEVELS];
extern const int resip_opus_profile_jb_target_ms[RESIP_OPUS_PROFILES];
/* JB target (ms) for a profile; -1 for an invalid profile. */
int resip_opus_profile_jb_target(int profile);

typedef struct {
    int level;       /* 0..3 */
    int good;        /* consecutive clean evaluations */
    int loss_perc;   /* OPUS_SET_PACKET_LOSS_PERC value, 2..30 */
    int profile;     /* -1 = legacy ladder, 0..3 = profile ladder */
} resip_opus_adapt_t;

void resip_opus_adapt_init(resip_opus_adapt_t* s);
/* Profile init: ladder = the profile's table, start level = the
 * ladder step closest to 32000 bps (the old fixed rate), loss 10%.
 * An invalid profile falls back to resip_opus_adapt_init(). */
void resip_opus_adapt_init_profile(resip_opus_adapt_t* s, int profile);
/* loss_pct: 0..100 (<0 = unknown, keep loss_perc, no level change);
 * rtt_ms: <0 = unknown; jitter_ms: jitter-buffer target/depth in ms
 * (<0 = unknown). fresh: 1 = a new 1 s evaluation (the caller
 * evaluates once per second; an RR arrival is also one evaluation
 * on the same state). Drop fast on a bad line (-2 at loss >= 10% or
 * RTT > 800 ms; -1 at loss >= 3%, RTT > 500 ms, or jitter > 30 ms),
 * rise only after 2 consecutive clean evaluations (loss < 1% and
 * jitter <= 30 ms). Returns 1 when the bitrate or loss_perc changed
 * (caller applies via opus_encoder_ctl), 0 when nothing changed. */
int resip_opus_adapt(resip_opus_adapt_t* s, double loss_pct, double rtt_ms,
                     double jitter_ms, int fresh);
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
