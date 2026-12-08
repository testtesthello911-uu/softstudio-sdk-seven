package com.softstudio.resipsip;

/**
 * Java API for the reSIProcate AAR (reSIProcate 1.15.0 stack + DUM,
 * resipmedia RTP/SDP, reflow ICE/STUN/TURN client, Opus 1.5.2 codec).
 *
 * What this AAR is — and is not:
 *   Signalling: a real SIP stack + DUM dialogs, usable from here —
 *   add a transport with stackAddTransport() (UDP/TCP/TLS, once after
 *   stackNew(), before dumNew()/dumProcess()), then REGISTER with
 *   dumRegister(), place/answer/hang up calls with dumCall() /
 *   dumAnswerCall() / dumHangupCall() / dumRejectCall(), chat with
 *   pagerMessageSend(), subscribe with presenceSubscribe(). Digest
 *   401/407 is answered automatically once dumSetCredential() is set.
 *   SDP offer/answer with Opus (buildSdpPort() carries the engine's
 *   real RTP port + address — use it for a call, not buildSdp()),
 *   RTP port management (resipmedia RTPPortManager), ICE/STUN/TURN
 *   client (reflow FlowManager; TURN allocation via
 *   rtpEngineNewTurn(), relay address from rtpEngineLocalAddress()),
 *   the Opus codec, and the RTP media engine (rtpEngine*: real
 *   RTP/RTCP + adaptive jitter buffer + Opus/G.711/G.722/AMR-NB/G.729
 *   in the call path, on the reflow Flow — plain RTP, SDES-SRTP or
 *   DTLS-SRTP; SIP over TLS via stackAddTransport(TLS) +
 *   stackSetTlsCaPem()). There is NO video engine in this AAR and no
 *   conference mixer. The app owns audio I/O (AudioRecord/AudioTrack);
 *   the engine owns RTP.
 *
 * Session timer (RFC 4028): dumNew(sessionSecs) sets the profile
 * default Session-Expires; the stack sends the re-INVITE refresh at
 * HALF the EFFECTIVE interval — and the effective interval is
 * max(90, sessionSecs): RFC 4028 Min-SE is 90 s and resip clamps
 * anything lower (InviteSession::setSessionTimerPreferences), so
 * sessionSecs=20 behaves like 90 (refresh at ~45 s), it does NOT
 * refresh at ~10 s. The DUM also advertises the "timer" option tag,
 * without which resip never starts its session-timer machinery at
 * all (no refresh is ever sent, whatever the session time is). A peer that does not answer the refresh loses
 * the dialog. A re-INVITE on a live dialog is answered by the stack
 * with the offered SDP (CALL_REFRESH event) — the app never has to
 * answer a refresh — and a refresh this side sends (UPDATE with no
 * SDP, or re-INVITE, carrying Session-Expires) also emits
 * CALL_REFRESH, because resip sends UPDATE refreshes that the peer's
 * onOffer never sees. hangupWatchStart(refreshMs, ...) sets the same
 * profile value (refreshMs/1000 s, clamped to >= 90 the same way)
 * for dialogs created after it starts.
 *
 * Feature-add (all build-time selectable, see build.gradle / the
 * workflow inputs): additive voice (WebRTC AEC + AGC, SpeexDSP NS/VAD/
 * resampler, SpanDSP PLC), RNNoise, G.711 / G.722 / AMR-NB / G.729
 * codecs, SIP MESSAGE chat, realtime hangup watcher, RTP media engine.
 * When the AAR was built with a feature OFF, the matching native
 * methods below do not exist in the .so and calling them throws
 * UnsatisfiedLinkError — the test app catches that and reports the
 * feature as OFF.
 */
public class ResipSip {
    static {
        System.loadLibrary("resipsip_jni");
    }

    /** "reSIProcate 1.15.0 + Opus 1.5.2 + ICE/STUN/TURN" (parts omitted when built out). TURN is real: rtpEngineNewTurn() allocates a reflow relay; SIP/TLS is real: stackAddTransport(TLS). */
    public static native String nativeVersion();

    /** Create a resip::SipStack. Returns a native handle, 0 on failure. */
    public static native long stackNew();

    /** Destroy a stack created by stackNew(). */
    public static native void stackDestroy(long handle);

    /** Transport types for stackAddTransport(). */
    public static final int TRANSPORT_UDP = 0;
    public static final int TRANSPORT_TCP = 1;
    public static final int TRANSPORT_TLS = 2;

    /**
     * Add a SIP transport to a stack (fake-hunt Phase 2, F1/F2). Call
     * once per transport, after stackNew(), before dumNew()/dumProcess().
     * transport: TRANSPORT_UDP (0), TRANSPORT_TCP (1) or TRANSPORT_TLS (2).
     * port 0 = the OS picks one; ip "" = all interfaces. domain/certFile/
     * keyFile/passphrase are TLS-only: domain "" = NO client certificate
     * (server trust comes from stackSetTlsCaPem()); a non-empty domain
     * REQUIRES a client certificate — resip loads certFile (or, when it
     * is empty, ~/.sipCerts/domain_cert_&lt;domain&gt;.pem) and the call
     * fails with -1 when that file does not exist. Returns 0 on success,
     * -1 on error, -2 when TLS was requested but this build has no TLS
     * support (tls=off). Without a transport the stack binds no socket
     * and no SIP can ever be sent or received.
     */
    public static native int stackAddTransport(long handle, int transport, int port, String ip, String domain, String certFile, String keyFile, String passphrase);

    /** Convenience: add a UDP transport (ip "" = all interfaces). Returns 0/-1, as stackAddTransport(). */
    public static int stackAddUdpTransport(long handle, int port, String ip) {
        return stackAddTransport(handle, TRANSPORT_UDP, port, ip, "", "", "", "");
    }

    /**
     * Add one PEM-encoded CA root certificate (or a bundle) to the
     * stack's Security object, so a TLS transport trusts servers
     * signed by that CA (F2). Returns 0 on success, -1 on error, -2
     * when this build has no TLS support.
     */
    public static native int stackSetTlsCaPem(long handle, String pem);

    /** Parse a SIP URI; returns "user@host" or null on failure. */
    public static native String uriParse(String uri);

    /** Build a full INVITE (Helper::makeRequest + Opus SDP body) and serialise it. */
    public static native String buildInvite(String fromUri, String toUri);

    /** Build an SDP offer (audio + Opus) and return the SDP text. Legacy form: fixed RTP port 10000, no c= line — use buildSdpPort() for a real call. */
    public static native String buildSdp();

    /** Build an SDP offer (audio + Opus) carrying the given RTP port + connection address (from rtpEngineLocalPort()/rtpEngineLocalAddress()). This is the offer text dumCall() needs for a real call. */
    public static native String buildSdpPort(int port, String ip);

    /** Create a reflow FlowManager (ICE/STUN/TURN client). 0 on failure. Throws UnsatisfiedLinkError when built with ice=off. */
    public static native long flowManagerNew();

    /** Destroy a FlowManager created by flowManagerNew(). */
    public static native void flowManagerDestroy(long handle);

    /** Opus encode, one 20 ms frame. Throws UnsatisfiedLinkError when built with audio=off. */
    public static native byte[] opusEncode(short[] pcm, int sampleRate);

    /** Opus decode, one 20 ms frame. Throws UnsatisfiedLinkError when built with audio=off. */
    public static native short[] opusDecode(byte[] data, int sampleRate);

    // ---- Additive voice (additive_voice=on; UnsatisfiedLinkError when off) ----

    /** Create the audio chain (WebRTC AEC + AGC, Speex NS/VAD, SpanDSP PLC). sampleRate 8000/16000 (full chain) or 32000/48000 (AEC+AGC only). Returns a handle, 0 on failure. */
    public static native long audioChainNew(int sampleRate);

    /** Process one 10 ms frame: capture (mic) + render (speaker, may be null) -> processed capture. Same length as capture. */
    public static native short[] audioChainProcess(long handle, short[] capture, short[] render);

    /** VAD of the last processed frame: 1 = speech, 0 = silence/noise. */
    public static native int audioChainVad(long handle);

    /** Samples per 10 ms frame for this chain (80 @8k, 160 @16k, 320 @32k, 480 @48k). */
    public static native int audioChainFrameSize(long handle);

    /** Generate concealment for lost frames (frames = number of 10 ms frames). */
    public static native short[] audioChainPlcFillin(long handle, int frames);

    /** Destroy a chain created by audioChainNew(). */
    public static native void audioChainDestroy(long handle);

    /** Create a resampler (SpeexDSP). Returns a handle, 0 on failure. */
    public static native long resampleNew(int inRate, int outRate);

    /** Resample PCM. Returns the resampled PCM. */
    public static native short[] resampleProcess(long handle, short[] pcm);

    /** Destroy a resampler created by resampleNew(). */
    public static native void resampleDestroy(long handle);

    // ---- RNNoise (rnnoise=on; UnsatisfiedLinkError when off) ----

    /** Create an RNNoise state (48 kHz mono). Returns a handle, 0 on failure. */
    public static native long rnnoiseNew();

    /** Denoise one 10 ms frame: exactly 480 samples @48 kHz in, 480 out. */
    public static native short[] rnnoiseProcess(long handle, short[] pcm);

    /** Destroy an RNNoise state created by rnnoiseNew(). */
    public static native void rnnoiseDestroy(long handle);

    // ---- Codecs (UnsatisfiedLinkError when the codec was built off) ----

    /** G.711 u-law encode (PCM -> bytes, same count). */
    public static native byte[] g711EncodeUlaw(short[] pcm);
    /** G.711 u-law decode (bytes -> PCM, same count). */
    public static native short[] g711DecodeUlaw(byte[] data);
    /** G.711 A-law encode. */
    public static native byte[] g711EncodeAlaw(short[] pcm);
    /** G.711 A-law decode. */
    public static native short[] g711DecodeAlaw(byte[] data);
    /** G.722 encode (16 kHz PCM, 160 samples -> 80 bytes). */
    public static native byte[] g722Encode(short[] pcm);
    /** G.722 decode (bytes -> 16 kHz PCM). */
    public static native short[] g722Decode(byte[] data);
    /** AMR-NB encode (8 kHz PCM, exactly 160 samples -> 32 bytes, MR122). */
    public static native byte[] amrNbEncode(short[] pcm);
    /** AMR-NB decode (bytes -> 160 samples @8 kHz). */
    public static native short[] amrNbDecode(byte[] data);
    /** G.729 encode (8 kHz PCM, exactly 80 samples -> 10 bytes). */
    public static native byte[] g729Encode(short[] pcm);
    /** G.729 decode (10 bytes -> 80 samples @8 kHz). */
    public static native short[] g729Decode(byte[] data);

    // ---- Standalone VAD + G.711<->Opus transcoding (round 2; UnsatisfiedLinkError when off) ----

    /** Create a standalone VAD (RMS energy gate, any sample rate). Returns a handle, 0 on failure. */
    public static native long vadNew();
    /** Feed PCM (any length); returns 1 = speech, 0 = silence/noise. */
    public static native int vadIsVoice(long handle, short[] pcm);
    /** Set the RMS threshold (default 300); 0 = any mic energy counts as speech. */
    public static native void vadSetThreshold(long handle, int threshold);
    /** Destroy a VAD created by vadNew(). */
    public static native void vadDestroy(long handle);

    /** Create a G.711 u-law <-> Opus transcoder. Returns a handle, 0 on failure. */
    public static native long transcodeNewG711U();
    /** Create a G.711 A-law <-> Opus transcoder. Returns a handle, 0 on failure. */
    public static native long transcodeNewG711A();
    /** G.711 (160 bytes, 20 ms @8 kHz) -> one Opus packet (20 ms @16 kHz). Returns null while the resampler is still priming (feed the next frame) or on error. */
    public static native byte[] transcodeToOpus(long handle, byte[] g711);
    /** One Opus packet (20 ms @16 kHz) -> G.711 (160 bytes, 20 ms @8 kHz). Returns null while priming or on error. */
    public static native byte[] transcodeToG711(long handle, byte[] opus);
    /** Destroy a transcoder created by transcodeNewG711U/A(). */
    public static native void transcodeDestroy(long handle);

    // ---- DUM + chat + hangup watcher (chat/hangup_watcher on; UnsatisfiedLinkError when both off) ----

    /** Create a DialogUsageManager on a stack. sessionSecs = Session-Expires in seconds (0 = stack default); the stack sends the re-INVITE refresh at HALF the effective interval, which is max(90, sessionSecs) — RFC 4028 Min-SE is 90 s and resip clamps anything lower, so 20 behaves like 90 (refresh ~45 s). The stack terminates the dialog when the peer does not answer a refresh. Returns a handle, 0 on failure. Destroy before the stack. */
    public static native long dumNew(long stackHandle, int sessionSecs);

    /** Destroy a DUM created by dumNew(). */
    public static native void dumDestroy(long handle);

    /** Pump stack + DUM (non-blocking). Call regularly from the app loop. Do NOT call SipStack.run() on this stack — the pump drives the stack itself. */
    public static native int dumProcess(long handle);

    /** Set the DUM profile default Session-Expires (seconds). Dialogs created after this refresh at half the effective interval, which is max(90, sessionSecs) (RFC 4028 Min-SE clamp — see dumNew). Returns 0 on success, -1 on error. */
    public static native int dumSetSessionTime(long handle, int sessionSecs);

    /**
     * REGISTER an AoR ("sip:user@host[:port]") with the given Expires
     * (seconds; 0 = unregister). Sets the profile default From to the
     * AoR — the From of every later MESSAGE/INVITE from this DUM.
     * Returns 0 if sent, <0 on error; the outcome arrives as
     * "REGISTER_OK" / "REGISTER_FAIL <code>" / "REGISTER_REMOVED" via
     * dumPollEvent(). Digest 401/407 is answered automatically once
     * dumSetCredential() is set. Call after stackAddTransport().
     */
    public static native int dumRegister(long handle, String aor, int expiresSecs);

    /** Unregister the last AoR registered with dumRegister() (Expires: 0). Returns 0 if sent, <0 on error (no prior REGISTER). */
    public static native int dumUnregister(long handle);

    /** Set the profile default From without registering. Returns 0 on success, -1 on error. */
    public static native int dumSetFrom(long handle, String fromUri);

    /**
     * Place a call: send INVITE to toUri with the SDP offer text
     * (from buildSdpPort()). fromUri "" = keep the current identity.
     * Returns the dialog's Call-ID, or null on error. Watch
     * dumPollEvent() for "CALL_RINGING <call-id> <code>",
     * "CALL_CONNECTED <call-id>" and "CALL_FAILED <call-id> <code>".
     * Hang up with dumHangupCall(callId) (BYE, or CANCEL before answer).
     */
    public static native String dumCall(long handle, String toUri, String fromUri, String sdp);

    /**
     * Answer an incoming call (callId from "CALL_INCOMING <call-id>
     * <from>"): provideAnswer + 200 OK when the INVITE carried an
     * offer, provideOffer + 200 OK when it was offerless. sdp is the
     * answer/offer text (from buildSdpPort()). Returns 0 on success,
     * -1 on error, -2 when no such incoming call exists.
     */
    public static native int dumAnswerCall(long handle, String callId, String sdp);

    /** Hang up a call (BYE, or CANCEL before answer — including a hangup requested before the first response arrives: the CANCEL goes out when the response arrives). Returns 0, -2 when no such call exists. */
    public static native int dumHangupCall(long handle, String callId);

    /** Reject an incoming call (default code 486). Returns 0, -2 when no such incoming call exists. */
    public static native int dumRejectCall(long handle, String callId, int code);

    /** Send a SIP MESSAGE. Returns true if queued. fromUri sets the profile default From (the From of this and every later request from this DUM); "" keeps the current identity. */
    public static native boolean pagerMessageSend(long handle, String toUri, String fromUri, String text);

    /** Poll the next DUM event ("PAGER_MESSAGE <from>: <text>", "PAGER_SENT_OK", "PAGER_SENT_FAIL", "REGISTER_OK", "REGISTER_FAIL <code>", "REGISTER_REMOVED", "CALL_INCOMING <call-id> <from>", "CALL_OFFER <call-id>", "CALL_RINGING <call-id> <code>", "CALL_CONNECTED <call-id>", "CALL_FAILED <call-id> <code>", "CALL_REFRESH <call-id>", "BYE <reason>") or null. */
    public static native String dumPollEvent(long handle);

    /** Create the hangup watcher on a DUM (may be 0 for silence-probe-only use). Returns a handle, 0 on failure. ONE-SHOT per call: after it emits CALL_PEER_GONE/CALL_CLOSED its thread has stopped — create a new watcher for the next call. */
    public static native long hangupWatchNew(long dumHandle);

    /** Start the watcher thread (defaults 20000/3500/9000 ms). refreshMs is REAL: it sets the DUM profile default Session-Expires (refreshMs/1000 s) for dialogs created after this call — the stack's session timer refreshes at half the effective interval, which is max(90, refreshMs/1000) (RFC 4028 Min-SE clamp, so the 20000 ms default behaves like 90 s / refresh ~45 s). The watcher reports BYE/CANCEL/timeout + RTP silence. */
    public static native void hangupWatchStart(long handle, int refreshMs, int quietMs, int ackMs);

    /** Feed RTP activity (call whenever an RTP packet arrives). */
    public static native void hangupWatchRtpSeen(long handle);

    /** Poll watcher output ("CALL_PEER_GONE", "CALL_CLOSED") or null. */
    public static native String hangupWatchPoll(long handle);

    /** Stop the watcher thread and destroy it. */
    public static native void hangupWatchDestroy(long handle);

    /** Gate the RTP-silence probe (rtp_timeout=on; UnsatisfiedLinkError when off). true = the watcher hangs up on RTP silence (default); false = the watcher reports BYE/CANCEL/timeout only. */
    public static native void hangupWatchSetRtpTimeout(long handle, boolean on);

    // ---- Presence / BLF / MWI (presence=on; UnsatisfiedLinkError when off) ----

    /** Subscribe to a target's presence/dialog/message-summary. eventType is "presence", "dialog" or "message-summary"; expiresSecs 0 = stack default (3600). Returns a subscription id (>= 1) or < 0 on error. NOTIFYs arrive as "PRESENCE <target> <state>" via dumPollEvent / the event pump. */
    public static native int presenceSubscribe(long dumHandle, String targetUri, String eventType, int expiresSecs);

    /** Refresh a subscription (new SUBSCRIBE in the same dialog). Returns 0 on success, < 0 on error. */
    public static native int presenceRefresh(long dumHandle, int sid, int expiresSecs);

    /** Unsubscribe (SUBSCRIBE Expires: 0). Returns 0 on success, < 0 on error. */
    public static native int presenceUnsubscribe(long dumHandle, int sid);

    /** Set a digest credential on the DUM's profile (realm, user, password) so 401/407 challenges on SUBSCRIBE (and other DUM requests) are answered automatically. Returns 0 on success. */
    public static native int dumSetCredential(long dumHandle, String realm, String user, String password);

    // ---- Event pump + listener fan-out (round 2) ----
    // The app calls dumProcess() itself on its own loop; the pump below
    // only polls dumPollEvent()/hangupWatchPoll() every 50 ms and fans
    // each event out to every registered Listener. Listeners run on the
    // pump thread — keep them short (post to a handler if needed).

    /** Events the SDK delivers: "PRESENCE <target> <state>", "PAGER_MESSAGE <from>: <text>", "PAGER_SENT_OK", "PAGER_SENT_FAIL", "REGISTER_OK", "REGISTER_FAIL <code>", "REGISTER_REMOVED", "CALL_INCOMING <call-id> <from>", "CALL_OFFER <call-id>", "CALL_RINGING <call-id> <code>", "CALL_CONNECTED <call-id>", "CALL_FAILED <call-id> <code>", "CALL_REFRESH <call-id>", "BYE <reason>", "CALL_PEER_GONE", "CALL_CLOSED". */
    public interface Listener {
        void onEvent(String event);

        /** A DTMF digit arrived as an RFC 2833 telephone-event (Wave 2). Default no-op so existing listeners keep working. */
        default void onDtmf(char digit) {}
    }

    private static final java.util.concurrent.CopyOnWriteArrayList<Listener> LISTENERS =
            new java.util.concurrent.CopyOnWriteArrayList<Listener>();

    /** Register a listener (no-op if already registered). */
    public static void addListener(Listener l) {
        if (l != null && !LISTENERS.contains(l)) LISTENERS.add(l);
    }

    /** Remove a previously registered listener. */
    public static void removeListener(Listener l) {
        LISTENERS.remove(l);
    }

    private static volatile Thread pumpThread;
    private static volatile boolean pumpRunning;

    /**
     * Start the event pump: a daemon thread polling dumPollEvent() and
     * hangupWatchPoll() every 50 ms and fanning each event out to every
     * registered Listener. dumHandle is the DUM handle; watchHandle is
     * the hangup-watch handle or 0. Call stopEventPump() when done.
     * Safe to call twice (the second call is a no-op).
     */
    public static synchronized void startEventPump(final long dumHandle, final long watchHandle) {
        startEventPump(dumHandle, watchHandle, 0);
    }

    /**
     * Event pump with DTMF fan-out (Wave 2): as startEventPump() plus
     * polling rtpEnginePollDtmf(rtpEngineHandle) every 50 ms and
     * delivering each digit via Listener.onDtmf(). rtpEngineHandle 0
     * = no DTMF polling. Safe to call twice (the second call is a
     * no-op — to change the engine handle, stopEventPump() first).
     */
    public static synchronized void startEventPump(final long dumHandle, final long watchHandle, final long rtpEngineHandle) {
        if (pumpRunning) return;
        pumpRunning = true;
        pumpThread = new Thread(new Runnable() {
            @Override public void run() {
                while (pumpRunning) {
                    try {
                        if (dumHandle != 0) {
                            String e;
                            while ((e = dumPollEvent(dumHandle)) != null) {
                                for (Listener l : LISTENERS) l.onEvent(e);
                            }
                        }
                        if (watchHandle != 0) {
                            String e;
                            while ((e = hangupWatchPoll(watchHandle)) != null) {
                                for (Listener l : LISTENERS) l.onEvent(e);
                            }
                        }
                        if (rtpEngineHandle != 0) {
                            char d;
                            while ((d = rtpEnginePollDtmf(rtpEngineHandle)) != 0) {
                                for (Listener l : LISTENERS) l.onDtmf(d);
                            }
                        }
                    } catch (UnsatisfiedLinkError ignored) {
                        // A feature built OFF has no native — the pump
                        // just stops delivering that source.
                    } catch (Throwable ignored) {
                    }
                    try { Thread.sleep(50); } catch (InterruptedException ignored) { break; }
                }
            }
        }, "ResipSip-EventPump");
        pumpThread.setDaemon(true);
        pumpThread.start();
    }

    /** Stop the event pump started by startEventPump(). */
    public static synchronized void stopEventPump() {
        pumpRunning = false;
        Thread t = pumpThread;
        pumpThread = null;
        if (t != null) t.interrupt();
    }

    // ---- RTP media engine (rtp_engine=on; UnsatisfiedLinkError when off) ----
    // Payload types: 111 Opus, 0 PCMU, 8 PCMA, 9 G.722, 18 G.729, 97 AMR-NB.

    /** Create the engine on a FlowManager. localPort 0 = the OS picks one (read it back with rtpEngineLocalPort() for the SDP offer). stunServer null = direct UDP; otherwise STUN bind-discovery with that server (stunPort 0 = 3478). Returns a handle, 0 on failure. */
    public static native long rtpEngineNew(long flowManagerHandle, int localPort, String stunServer, int stunPort);

    /** Create the engine on a FlowManager with a TURN allocation (F3): relay on turnServer (turnPort 0 = 3478) with turnUser/turnPass credentials (null = anonymous). The relay address is what rtpEngineLocalAddress()/rtpEngineLocalPort() return once the allocation succeeds — carry it as the SDP c= line (via buildSdpPort()). Returns a handle, 0 on failure. */
    public static native long rtpEngineNewTurn(long flowManagerHandle, int localPort, String turnServer, int turnPort, String turnUser, String turnPass);

    /** Bound local RTP port (0 until the MediaStream is ready). This is the port the SDP offer must carry. */
    public static native int rtpEngineLocalPort(long handle);

    /** Local RTP address as the SDP c= line must carry it (direct / STUN reflexive / TURN relay, depending on the engine's NAT mode), or null when no address is known yet (MediaStream not ready). */
    public static native String rtpEngineLocalAddress(long handle);

    /** 1 = MediaStream ready, 0 = still setting up, <0 = error. */
    public static native int rtpEngineReady(long handle);

    /** Start media to remoteIp:remotePort with the given payload type. watchHandle (hangupWatchNew) or 0 — every received RTP packet feeds the watcher's silence probe. Returns 0 on success, <0 on error. */
    public static native int rtpEngineStart(long handle, String remoteIp, int remotePort, int payloadType, long watchHandle);

    /** Stop sending/receiving (keeps the MediaStream; start() may be called again). */
    public static native void rtpEngineStop(long handle);

    /** Stop the engine and destroy its MediaStream. Destroy before the FlowManager. */
    public static native void rtpEngineDestroy(long handle);

    /** SDES-SRTP keys before start: suite 1 = AES_CM_128_HMAC_SHA1_80; both keys exactly 30 bytes (16-byte key + 14-byte salt). keyIn = peer's key to us, keyOut = our key to the peer. Returns 0 on success. */
    public static native int rtpEngineSrtpKeys(long handle, int suite, byte[] keyIn, byte[] keyOut);

    /** DTLS-SRTP: initialise the DTLS factory once per FlowManager (certAor like "sip:user@example.com"). Returns 0 on success. */
    public static native int rtpEngineDtlsSetup(long flowManagerHandle, String certAor);

    /** This side's certificate fingerprint (hex, for the SDP a=fingerprint line) or null. */
    public static native String rtpEngineMyFingerprint(long flowManagerHandle);

    /** Start DTLS-SRTP media: like rtpEngineStart plus the remote fingerprint (hex, from the peer's SDP) and the role — activeSide true = DTLS client (a=setup:active). Returns 0 on success. */
    public static native int rtpEngineStartDtls(long handle, String remoteIp, int remotePort, int payloadType, long watchHandle, String remoteFingerprint, boolean activeSide);

    /** App PCM rate for push/pull (48000 Opus, 16000 G.722, 8000 others); 0 when not started. */
    public static native int rtpEngineSampleRate(long handle);

    /** Push mic PCM (at rtpEngineSampleRate()). Returns 0 on success, -1 when not started, -2 when the mic ring was full (samples dropped). */
    public static native int rtpEnginePushMic(long handle, short[] pcm);

    /** Pull up to maxSamples decoded PCM (at rtpEngineSampleRate()); null when nothing is ready yet. */
    public static native short[] rtpEnginePollPlayout(long handle, int maxSamples);

    /** One-line stats: "sent=.. recv=.. lost=.. jitter=..ms delay=..ms underruns=.. srtp=plain|sdes|dtls ... rtt=.. mos=.. dropped_pt=..". */
    public static native String rtpEngineStats(long handle);

    // ---- Wave 2: adaptive Opus v2 + DTMF + MOS (W2 §9) ----
    // Signatures match W2 §9 exactly — the JNI natives declare these
    // same signatures, so do not rename or reorder parameters here.

    /** Adaptive-Opus profiles (W2 §2.1): LOW 12-32k/JB 60 ms, MEDIUM 12-40k/50 ms, HIGH 12-64k/40 ms, BEST 20-96k/30 ms. */
    public static final int PROFILE_LOW = 0;
    public static final int PROFILE_MEDIUM = 1;
    public static final int PROFILE_HIGH = 2;
    public static final int PROFILE_BEST = 3;

    /** Set the Opus profile (PROFILE_*): ladder + JB target change together. Change it in silence mid-call. */
    public static native void rtpEngineSetProfile(long handle, int profile);

    /** Last measured RTT in ms (RFC 3550 §6.4.1, from the peer RR's LSR/DLSR); -1 = unknown yet. */
    public static native int rtpEngineRttMs(long handle);

    /** Last E-model MOS (1.0..4.5, recomputed at most every 2 s); -1 = not computed yet. See ResipMos for the formula. */
    public static native double rtpEngineMos(long handle);

    /** RTCP quality string: "loss=<n>;jitter=<ms>;rtt=<ms>;mos=<x.xx>". */
    public static native String rtpEngineQuality(long handle);

    /** Send one DTMF digit as RFC 2833 telephone-events (PT 101, default 250 ms). Returns 0 on success, -2 invalid digit, -3 engine not started, -4 another digit queued. */
    public static native int rtpEngineSendDtmf(long handle, char digit, int durationMs);

    /** Poll a received DTMF digit (fires once per tone, on the end bit); 0 when none has arrived. */
    public static native char rtpEnginePollDtmf(long handle);

    /** Telephone-event payload type (default 101, negotiable 96..127). */
    public static native void rtpEngineSetDtmfPt(long handle, int pt);

}
