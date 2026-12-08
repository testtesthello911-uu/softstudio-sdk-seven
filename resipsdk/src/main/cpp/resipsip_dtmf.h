// DTMF as RFC 2833 / RFC 4733 telephone-events (SDK 7 Wave 2, W2 §4).
//
// Fresh C code written for this SDK, following the *behaviour pattern*
// of SDK 6's JainDtmf.java (payload layout, default duration, end x3
// redundancy, fire-once on the end bit) — not copied from it, and not
// from BareSip or PJSIP. Pure C, no dependencies, host-testable
// standalone. The RTP send/receive wiring lives in resipsip_rtp.cpp;
// this file only owns the packet logic + the send/receive state
// machines, so the engine stays thin.
//
// Wire format (4-byte payload): event code (0-9, '*'=10, '#'=11,
// A-D=12-15), volume/end byte (volume 10, end bit 0x80), duration
// 16-bit in 8 kHz timestamp units (ms * 8).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RESIP_DTMF_PT 101
#define RESIP_DTMF_DEFAULT_DURATION_MS 250
#define RESIP_DTMF_END_REDUNDANCY 3
#define RESIP_DTMF_TICK_MS 20

/* Event code for a digit; -1 when the char is not a DTMF digit. */
int resip_dtmf_event_code(char digit);
/* Digit for an event code; '?' when invalid (16..255). */
char resip_dtmf_digit_for_event(int event);
/* 1 when the char is a sendable DTMF digit. */
int resip_dtmf_is_digit(char digit);

/* Build one 4-byte telephone-event payload. Returns 0 on success,
 * -1 when the digit is invalid or out is NULL. duration_ms is
 * converted to 8 kHz units (ms * 8); end sets the 0x80 bit. */
int resip_dtmf_build_payload(char digit, int end, int duration_ms,
                             uint8_t out4[4]);
/* Parse a telephone-event payload; the digit, or '?' (NULL / short
 * payload / event code 16..255). */
char resip_dtmf_parse_payload(const uint8_t* pl, int len);
/* 1 when the payload has the end bit set (0 for NULL / short). */
int resip_dtmf_is_end(const uint8_t* pl, int len);
/* Duration in ms carried by a payload (0 when unparseable). */
int resip_dtmf_duration_ms(const uint8_t* pl, int len);

/* --- Sender state machine (one digit at a time) -------------------- */
/* The engine calls resip_dtmf_sender_next() once per 20 ms send tick
 * while a tone is active. It emits: start (duration 0) -> update
 * packets with growing duration -> end packets x3 (redundancy), then
 * the tone is done. Audio packets keep flowing on the same tick —
 * DTMF never pauses audio. */
typedef struct {
    char digit;
    int duration_ms;
    int elapsed_ms;
    int end_sent;
    int active;
    int ts_base_set;  /* engine sets the 8 kHz ts base on first packet */
} resip_dtmf_sender_t;

void resip_dtmf_sender_init(resip_dtmf_sender_t* s);
/* Queue one digit (duration_ms <= 0 means the 250 ms default).
 * Returns 0 on success, -1 on an invalid digit / NULL sender. */
int resip_dtmf_sender_start(resip_dtmf_sender_t* s, char digit,
                            int duration_ms);
/* Build the next packet for this tick. Returns 1 and fills out4 +
 * *duration_ms_out (ms, for the RTP timestamp) + *is_end_out when a
 * packet is due, 0 when the tone is finished / no tone active. */
int resip_dtmf_sender_next(resip_dtmf_sender_t* s, uint8_t out4[4],
                           int* duration_ms_out, int* is_end_out);

/* --- Receiver state machine (fire once per tone) ------------------- */
/* End packets arrive x3, so the receiver must fire exactly once per
 * tone. Rule: a non-end packet (re)arms the tone; an end packet fires
 * only when armed. A repeated digit ("11") therefore fires twice
 * (tone 2's start re-arms), while one tone's three end packets fire
 * once. An end packet for a different digit than the last fired one
 * also fires (no start seen — some senders skip updates). */
typedef struct {
    char last_digit;
    int armed;  /* 1 = an end packet for last_digit may still fire */
} resip_dtmf_rx_t;

void resip_dtmf_rx_init(resip_dtmf_rx_t* s);
/* Feed one received telephone-event payload. Returns 1 and writes
 * the digit to *digit_out when this packet fires a digit, 0
 * otherwise (start/update, duplicate end, invalid payload). */
int resip_dtmf_rx_feed(resip_dtmf_rx_t* s, const uint8_t* pl, int len,
                       char* digit_out);

#ifdef __cplusplus
}
#endif
