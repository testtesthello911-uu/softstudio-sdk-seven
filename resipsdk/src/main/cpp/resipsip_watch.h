// DUM wrapper + realtime hangup watcher + SIP MESSAGE chat + call layer
// (REGISTER / INVITE send-answer-hangup) for the reSIProcate AAR.
//
// Honest scope:
//  - Transport (fake-hunt Phase 2, F1): the JNI owns a SipStack the app
//    created (stackNew) AND adds a transport to it (stackAddTransport:
//    UDP/TCP/TLS — see resipsip_stack.h). Without a transport the stack
//    binds no socket and no SIP flows; with one, DUM signalling works.
//  - DUM: the JNI owns a DialogUsageManager on that stack. Profile
//    default session time comes from dumNew(sessionSecs) — and from
//    hangupWatchStart(refreshMs) since Phase 2 (H3: refreshMs is applied
//    to the profile, so dialogs created after the watcher starts get
//    Session-Expires = refreshMs/1000 s). Effective interval is
//    max(90, sessionSecs): RFC 4028 Min-SE is 90 s and resip clamps
//    anything lower, so a 20 s setting refreshes at ~45 s, not ~10 s.
//    The STACK sends the re-INVITE refresh (RFC 4028) and terminates
//    the dialog when the peer does not answer — the watcher reports
//    that via onTerminated, and a re-INVITE on a live dialog is
//    answered in onOffer with the offered SDP.
//  - Call layer (Phase 2, F1): REGISTER via resip_dum_register
//    (ClientRegistrationHandler: REGISTER_OK / REGISTER_FAIL /
//    REGISTER_REMOVED), INVITE via resip_dum_call (returns the dialog's
//    Call-ID), answer via resip_dum_answer_call (provideAnswer +
//    accept(200)), hangup via resip_dum_hangup_call (handle->end()),
//    reject via resip_dum_reject_call. Digest 401/407 is answered by
//    the DUM's ClientAuthManager once a credential is set
//    (resip_dum_set_credential).
//  - Watcher thread (250 ms tick): (1) peer-ended dialog —
//    InviteHandler::onTerminated sets a flag (RemoteBye/RemoteCancel/
//    Timeout) and the watcher emits CALL_PEER_GONE then CALL_CLOSED;
//    the watcher never drains the DUM event queue (that raced the
//    app's dumPollEvent pump for the "BYE ..." event); (2) silence
//    probe — the app feeds RTP activity with resip_watch_rtp_seen();
//    if no packet arrives for quietMs (default 3.5 s) the watcher
//    emits CALL_PEER_GONE then CALL_CLOSED. The silence clock starts
//    at watcher start, so no RTP at all since start also counts as
//    silence. ackMs is accepted for API compatibility with the BareSip
//    v2 watcher; enforcement is the stack session timer, not the
//    watcher. ONE-SHOT: after the watcher emits CALL_PEER_GONE /
//    CALL_CLOSED its thread has stopped — create a new watcher
//    (resip_watch_new + resip_watch_start) for the next call.
//  - Chat: SIP MESSAGE via DUM ClientPagerMessage (page) + incoming
//    MESSAGE via ServerPagerMessageHandler (onMessageArrived).
//
// Gating: DUM/chat/watcher code under RESIPSIP_WITH_CHAT or
// RESIPSIP_WITH_HANGUP_WATCH (resipsip_watch.cpp defines
// RESIPSIP_WITH_DUM itself when either is on).
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

// --- DUM wrapper (needs a SipStack handle from stackNew) ----------------
// Creates DialogUsageManager + UserProfile (session time = session_secs,
// 0 = stack default). Returns handle or NULL. The stack stays owned by
// the caller; destroy the DUM before destroying the stack.
void* resip_dum_new(void* stack_handle, int session_secs);
void resip_dum_destroy(void* h);
// Pump stack + DUM (non-blocking). Returns number of events queued.
// Call regularly from the app loop. Do NOT call SipStack::run() on this
// stack — the pump drives the stack itself (non-threaded pattern from
// apps/echoTest/echoTest.cxx).
int resip_dum_process(void* h);
// Send a SIP MESSAGE. Returns 0 on success, <0 on error.
// from_uri sets the profile default From (the From of this and every
// later request from this DUM); "" keeps the current identity.
int resip_dum_pager_send(void* h, const char* to_uri, const char* from_uri, const char* text);
// Poll the next queued event (malloc'd string, free with resip_event_free),
// or NULL if none. Event strings:
//   "PAGER_MESSAGE <from>: <text>"
//   "PAGER_SENT_OK" / "PAGER_SENT_FAIL"
//   "REGISTER_OK" / "REGISTER_FAIL <code>" / "REGISTER_REMOVED"
//   "CALL_INCOMING <call-id> <from>" / "CALL_OFFER <call-id>" /
//   "CALL_OFFER_REQUIRED <call-id>" / "CALL_RINGING <call-id> <code>" /
//   "CALL_CONNECTED <call-id>" / "CALL_FAILED <call-id> <code>" /
//   "CALL_REFRESH <call-id>"
//   "BYE RemoteBye|RemoteCancel|Timeout|LocalBye|..."
char* resip_dum_poll_event(void* h);
void resip_event_free(char* e);

// --- REGISTER + call layer (fake-hunt Phase 2, F1) --------------------
// register(): send REGISTER for aor ("sip:user@host[:port]") with the
// given Expires (seconds, 0 = unregister this AoR). Sets the profile
// default From to the AoR. Returns 0 if sent, <0 on error; the outcome
// arrives as REGISTER_OK / REGISTER_FAIL <code> / REGISTER_REMOVED.
// unregister(): Expires: 0 for the last registered AoR. Returns 0/-1.
// set_from(): set the profile default From without registering.
// call(): send INVITE to to_uri with the SDP offer text (e.g. from
// buildSdp(port)); from_uri "" = keep the current identity. Writes the
// dialog's Call-ID into call_id_out ("" on failure). Returns 0 if sent.
// answer_call(): answer an incoming call (provideAnswer + 200 OK when
// the INVITE carried an offer, provideOffer + 200 OK when offerless).
// Returns 0, -1 on error, -2 when no such incoming call exists.
// hangup_call(): end() the dialog (BYE, or CANCEL before answer).
// Returns 0, -2 when no such call exists.
// reject_call(): reject an incoming call (default 486). Returns 0/-2.
// set_session_time(): profile default Session-Expires in seconds (the
// stack refreshes at half that interval). Returns 0/-1.
int resip_dum_register(void* h, const char* aor, int expires_secs);
int resip_dum_unregister(void* h);
int resip_dum_set_from(void* h, const char* from_uri);
int resip_dum_call(void* h, const char* to_uri, const char* from_uri,
                   const char* sdp_text, char* call_id_out, int call_id_cap);
int resip_dum_answer_call(void* h, const char* call_id, const char* sdp_text);
int resip_dum_hangup_call(void* h, const char* call_id);
int resip_dum_reject_call(void* h, const char* call_id, int code);
int resip_dum_set_session_time(void* h, int session_secs);

// --- Presence / BLF / MWI (SUBSCRIBE/NOTIFY, RFC 3265) -----------------
// Needs a DUM handle. subscribe() returns a subscription id (>= 1) or
// <0 on error. event_type: "presence" (PIDF), "dialog" (dialog-info,
// BLF), "message-summary" (MWI). Events on the DUM queue
// (resip_dum_poll_event), one per NOTIFY:
//   "PRESENCE <target> <state>"
// state: open/closed (presence), busy/ringing/idle (dialog),
// message-waiting/no-message (MWI), pending (awaiting authorization),
// terminated, failed. The watcher re-queues PRESENCE_* events for the
// app (like PAGER_*). The DUM answers 401/407 automatically once a
// credential is set (resip_dum_set_credential).
// Gating: RESIPSIP_WITH_PRESENCE.
int resip_presence_subscribe(void* dum_handle, const char* target_uri,
                             const char* event_type, int expires_secs);
int resip_presence_refresh(void* dum_handle, int sid, int expires_secs);
int resip_presence_unsubscribe(void* dum_handle, int sid);
// Digest credential for the DUM profile (realm/user/password). Returns 0.
int resip_dum_set_credential(void* dum_handle, const char* realm,
                             const char* user, const char* password);

// --- Hangup watcher ------------------------------------------------------
// Needs a DUM handle (may be NULL only for the pure silence-probe test:
// pass NULL and only the RTP probe runs).
void* resip_watch_new(void* dum_handle);
// Start the watcher thread. Defaults (BareSip v2): 20000/3500/9000 ms.
// refreshMs sets the DUM profile default Session-Expires
// (refresh_ms/1000 s) for dialogs created after this call — the stack's
// session timer refreshes at half the EFFECTIVE interval, max(90,
// refresh_ms/1000) (RFC 4028 Min-SE clamp: 20000 ms behaves like 90 s,
// refresh ~45 s); ackMs is accepted for API compatibility with the
// BareSip v2 watcher and is NOT enforced by the watcher (enforcement
// is the stack session timer).
void resip_watch_start(void* h, int refresh_ms, int quiet_ms, int ack_ms);
// Feed RTP activity (call whenever an RTP packet arrives).
void resip_watch_rtp_seen(void* h);
// Enable/disable the RTP-timeout (silence) probe at runtime. Default ON
// when the feature is built. When OFF, the watcher reports BYE/CANCEL/
// timeout only, never silence. Gating: RESIPSIP_WITH_RTP_TIMEOUT — when
// the feature is not built this is a no-op and the probe always runs
// (the probe is core watcher function; only the runtime gate is gated).
void resip_watch_set_rtp_timeout(void* h, int on);
// Poll watcher output: "CALL_PEER_GONE" / "CALL_CLOSED" / NULL.
// (malloc'd, free with resip_event_free.)
char* resip_watch_poll(void* h);
void resip_watch_destroy(void* h);

#ifdef __cplusplus
}
#endif
