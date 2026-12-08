// RTP media engine for the reSIProcate AAR (feature-add).
//
// What this is: the AAR had signalling + SDP + ICE/STUN/TURN (reflow)
// but NO media path — no RTP send/receive, no jitter buffer, no call
// audio. This engine is the missing piece, built on what is already in
// the tree (no GStreamer, no new library):
//   transport  reflow FlowManager + MediaStream + Flow (UDP, STUN,
//              TURN modes) — the proven upstream pattern is
//              reflow/test/testFlowManager.cxx (two FlowManagers on
//              127.0.0.1 exchanging RTP, plain + SDES-SRTP + DTLS-SRTP).
//   RTP        12-byte header build/parse here (seq/ts/SSRC/marker,
//              CSRC + extension lengths honoured).
//   jitter     eXosip/SipTalk jbuf.c (vendored, adaptive, JB_LOST for
//              concealment, jb_peek for Opus in-band FEC).
//   codecs     Opus (libopus, 48 kHz) + G.711/G.722/AMR-NB/G.729 via
//              resipsip_audio.h — one 20 ms packet per RTP tick.
//   voice      the additive-voice chain (WebRTC AEC + AGC, SpeexDSP
//              NS/VAD, SpanDSP PLC) on the capture path, RNNoise
//              (48 kHz only) after it; PLC fill-in on JB_LOST.
//   RTCP       minimal Receiver Report every 5 s on the RTCP flow
//              (fraction lost / cumulative lost / jitter from jbuf).
//
// Call flow (the app drives it; the DUM InviteHandler in
// resipsip_watch.cpp is the natural trigger):
//   1. flowManagerNew() -> fm. rtpEngineNew(fm, localPort, stun...) ->
//      engine. rtpEngineLocalPort() gives the bound port for the SDP
//      offer (0 until the MediaStream is ready).
//   2. On 200 OK (or on an incoming INVITE's SDP): rtpEngineStart()
//      with the remote ip/port + payload type (+ SDES keys or DTLS
//      fingerprint when the SDP negotiates them).
//   3. During the call the app pushes mic PCM with rtpEnginePushMic()
//      and pulls decoded PCM with rtpEnginePollPlayout() (both at
//      rtpEngineSampleRate()). Each received RTP packet also feeds the
//      hangup watcher (pass the watch handle to rtpEngineStart) so the
//      silence probe is driven by real RTP, not by the app.
//   4. BYE / hangup: rtpEngineStop(), then rtpEngineDestroy() when
//      the MediaStream is no longer needed (before flowManagerDestroy).
//
// Security modes (set before start):
//   plain RTP (default), SDES-SRTP (rtpEngineSrtpKeys, 30-byte keys:
//   16-byte key + 14-byte salt, suite AES_CM_128_HMAC_SHA1_80), or
//   DTLS-SRTP (rtpEngineDtlsSetup once per FlowManager +
//   rtpEngineStartDtls with the remote fingerprint; the active side
//   starts the client handshake). DTLS needs the reflow DTLS factory
//   (USE_DTLS) — the same code upstream's testFlowManager exercises.
//
// Honest limits (v1):
//   - Audio only. No video, no conference (same as the rest of the AAR).
//   - Full ICE candidate exchange is NOT wired: the engine uses the
//     Flow's NAT mode (NoNatTraversal = direct UDP, StunBindDiscovery
//     = STUN reflexive address for the SDP, TurnAllocation = TURN relay
//     address for the SDP — choose it with resip_rtp_engine_new_turn,
//     read the relay address with resip_rtp_engine_local_address).
//     A TURN allocation is only proven against a real TURN server
//     (no TURN server runs in CI); the allocation path itself is the
//     upstream reflow TurnAllocation mode, exercised by the host test
//     only as a negative (unreachable server -> engine reports error,
//     never a fake ready).
//   - DTLS-SRTP is host-proven by rtp_engine_test.c (same pattern as
//     upstream testFlowManager); a real interop call still needs the
//     user's phone test.
//   - AEC render reference is the most recent decoded far-end frame;
//     exact acoustic-delay compensation is the app's job.
//
// Gating: everything here is under RESIPSIP_WITH_RTP_ENGINE. The
// engine requires Opus + reflow + additive voice at build time
// (CMake fails loudly otherwise); OFF builds have no trace of it.
#pragma once

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Payload types the engine speaks (Opus PT is the negotiated 111;
// AMR-NB has no static PT — 97 is the conventional dynamic one).
#define RESIP_RTP_PT_PCMU   0
#define RESIP_RTP_PT_PCMA   8
#define RESIP_RTP_PT_G722   9
#define RESIP_RTP_PT_G729   18
#define RESIP_RTP_PT_AMR_NB 97
#define RESIP_RTP_PT_TELEPHONE_EVENT 101
#define RESIP_RTP_PT_OPUS   111

// Adaptive-Opus profiles (Wave 2 §2.1, SDK 6 ladder): LOW 12-32k /
// JB 60 ms, MEDIUM 12-40k / 50 ms, HIGH 12-64k / 40 ms, BEST
// 20-96k / 30 ms. Default profile is HIGH.
#define RESIP_RTP_PROFILE_LOW    0
#define RESIP_RTP_PROFILE_MEDIUM 1
#define RESIP_RTP_PROFILE_HIGH   2
#define RESIP_RTP_PROFILE_BEST   3

// SDES-SRTP suite (only one in v1).
#define RESIP_SRTP_AES_CM_128_HMAC_SHA1_80 1
// SDES key length: 16-byte master key + 14-byte master salt.
#define RESIP_SRTP_KEY_LEN 30

typedef struct resip_rtp_engine resip_rtp_engine_t;

// Create the engine. flow_manager: handle from flowManagerNew() — it
// must outlive the engine. local_port: UDP port to bind (0 = the OS
// picks one; read it back with resip_rtp_engine_local_port()).
// stun_server: NULL = NoNatTraversal (direct UDP); otherwise the STUN
// server hostname for StunBindDiscovery mode (stun_port, 0 = 3478).
// Returns NULL on failure (no FlowManager, MediaStream creation failed).
resip_rtp_engine_t* resip_rtp_engine_new(void* flow_manager, int local_port,
                                         const char* stun_server, int stun_port);
// TURN variant (fake-hunt Phase 2, F3): create the engine with a TURN
// allocation (reflow TurnAllocation) on turn_server (turn_port 0 =
// 3478) with turn_user/turn_pass credentials (NULL = anonymous). The
// relay tuple is then what getSessionTuple() returns — read it with
// resip_rtp_engine_local_address()/local_port() and carry it as the
// SDP c= line. Returns NULL on failure. NOTE: the allocation happens
// at creation (createStream), so TURN must be chosen here, not set
// later — there is no set-turn-after-create.
resip_rtp_engine_t* resip_rtp_engine_new_turn(void* flow_manager, int local_port,
                                              const char* turn_server, int turn_port,
                                              const char* turn_user, const char* turn_pass);
// Bound local RTP port (0 until the MediaStream reports ready).
int resip_rtp_engine_local_port(resip_rtp_engine_t* e);
// Local address of the RTP flow as the SDP c= line must carry it:
// the direct address (NoNatTraversal), the STUN reflexive address
// (StunBindDiscovery) or the TURN relay address (TurnAllocation).
// Writes the dotted-quad into buf (NUL-terminated); returns 0 on
// success, <0 when no address is known yet.
int resip_rtp_engine_local_address(resip_rtp_engine_t* e, char* buf, int cap);
// This engine's SSRC (random at creation; the value the peer sees in
// our RTP/RTCP). Useful for tests that craft RTCP (NACK/RR) for us.
uint32_t resip_rtp_engine_ssrc(resip_rtp_engine_t* e);
// 1 when the MediaStream is ready, 0 while it is still setting up,
// <0 when it errored.
int resip_rtp_engine_ready(resip_rtp_engine_t* e);

// Start media to remote_ip:remote_port with the given payload type.
// watch_handle: hangup-watch handle or NULL — every received RTP
// packet feeds resip_watch_rtp_seen() on it, so the watcher's silence
// probe runs on real RTP. Returns 0 on success, <0 on error
// (unknown payload type, codec compiled out, not ready).
int resip_rtp_engine_start(resip_rtp_engine_t* e, const char* remote_ip,
                           int remote_port, int payload_type, void* watch_handle);
// Stop sending/receiving (keeps the MediaStream; start() may be
// called again with a new remote).
void resip_rtp_engine_stop(resip_rtp_engine_t* e);
void resip_rtp_engine_destroy(resip_rtp_engine_t* e);

// SDES-SRTP keys (call before start; both directions). key_in is the
// key the peer uses to send to us, key_out the key we use to send.
// Suite: RESIP_SRTP_AES_CM_128_HMAC_SHA1_80. Returns 0 on success.
int resip_rtp_engine_srtp_keys(resip_rtp_engine_t* e, int suite,
                               const uint8_t* key_in, int key_in_len,
                               const uint8_t* key_out, int key_out_len);

// DTLS-SRTP: initialise the DTLS factory once per FlowManager
// (cert_aor like "sip:user@example.com"; creates a self-signed cert).
// Returns 0 on success.
int resip_rtp_engine_dtls_setup(void* flow_manager, const char* cert_aor);
// This side's certificate fingerprint (hex, for the SDP
// a=fingerprint line). Returns 0 on success.
int resip_rtp_engine_my_fingerprint(void* flow_manager, char* buf, int cap);
// Start DTLS-SRTP media: like start(), plus the remote fingerprint
// (hex, from the peer's SDP) and the role — active_side 1 = this side
// is the DTLS client (a=setup:active), 0 = server (a=setup:passive).
// Returns 0 on success, <0 on error.
int resip_rtp_engine_start_dtls(resip_rtp_engine_t* e, const char* remote_ip,
                                int remote_port, int payload_type, void* watch_handle,
                                const char* remote_fingerprint, int active_side);

// App PCM rate for push/pull (48000 Opus, 16000 G.722, 8000 others);
// 0 when the engine is not started.
int resip_rtp_engine_sample_rate(resip_rtp_engine_t* e);
// Push mic PCM (n samples at the engine rate). Returns 0 on success,
// <0 when not started, -2 when the mic ring is full (samples dropped).
int resip_rtp_engine_push_mic(resip_rtp_engine_t* e, const int16_t* pcm, int n);
// Pull up to n decoded samples (at the engine rate). Returns the
// number of samples written (0 when nothing is ready yet).
int resip_rtp_engine_poll_playout(resip_rtp_engine_t* e, int16_t* pcm, int n);
// One-line stats into buf: "sent=.. recv=.. lost=.. jitter=..ms
// delay=..ms underruns=.. ... opusbr=.. rtt=.. mos=.. dropped_pt=..".
// rtt is the last measured RTT in ms (-1 = unknown); mos is the last
// E-model MOS (-1.00 = not computed yet); dropped_pt counts received
// RTP packets whose payload type matched neither the call codec nor
// telephone-event. Always NUL-terminated.
void resip_rtp_engine_stats(resip_rtp_engine_t* e, char* buf, int cap);

// --- Wave 2: adaptive Opus v2 + DTMF + MOS (W2 §2/§4/§5) ----------
// Set the Opus profile (RESIP_RTP_PROFILE_*). The ladder + JB target
// change together; mid-call the ladder restarts at the profile's
// start level (change it in silence, like SDK 6's switchGate).
// Returns 0 on success, <0 on a bad profile / NULL engine.
int resip_rtp_engine_set_profile(resip_rtp_engine_t* e, int profile);
// Last measured RTT in ms from the peer RR's LSR/DLSR (RFC 3550
// §6.4.1), -1 = unknown yet (no SR/RR exchange with LSR so far).
int resip_rtp_engine_rtt_ms(resip_rtp_engine_t* e);
// Last E-model MOS (1.0..4.5), recomputed at most every 2 s from
// the loss window + JB target + RTT; -1 = not computed yet.
double resip_rtp_engine_mos(resip_rtp_engine_t* e);
// RTCP quality string: "loss=<n>;jitter=<ms>;rtt=<ms>;mos=<x.xx>"
// (same shape as ResipMos.formatStats). Returns 0 on success.
int resip_rtp_engine_quality(resip_rtp_engine_t* e, char* buf, int cap);

// Send one DTMF digit as RFC 2833 telephone-events (PT 101):
// start -> update -> end x3, on the audio stream's SSRC/seq series,
// audio keeps flowing. duration_ms <= 0 = 250 ms default. Returns
// 0 on success, -1 NULL engine, -2 invalid digit, -3 engine not
// started, -4 another digit is still queued behind the current one.
int resip_rtp_engine_send_dtmf(resip_rtp_engine_t* e, char digit,
                               int duration_ms);
// Poll a received DTMF digit (fires once per tone, on the end bit):
// the digit, or 0 when none has arrived.
char resip_rtp_engine_poll_dtmf(resip_rtp_engine_t* e);
// Telephone-event payload type (default 101, negotiable 96..127).
// Returns 0 on success, <0 on a bad PT / NULL engine.
int resip_rtp_engine_set_dtmf_pt(resip_rtp_engine_t* e, int pt);

#ifdef __cplusplus
}
#endif
