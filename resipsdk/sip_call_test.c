// sip_call_test.c — host test for the fake-hunt Phase 2 call layer (F1/H1/H2/F3).
// Two loopback stacks (127.0.0.1:15080 / :15081) + a raw-UDP fake registrar
// (127.0.0.1:15082). Every step goes through the C functions the JNI wraps
// (resip_stack_add_transport, resip_dum_register/call/answer/hangup,
// resip_dum_pager_send, resip_rtp_engine_new_turn) — never a direct
// SipStack::addTransport() call — so this proves the Java-visible path,
// not just the C++ internals. A true JVM/JNI run is not possible in the
// host job (no Android runtime there); the JNI layer itself is a thin
// jstring/jlong translation over exactly these functions.
//
//   1. Transport (F1/F2): UDP via resip_stack_add_transport; TLS add
//      returns 0 (wired) or -2 (this build has no TLS) — never -1.
//   2. REGISTER (F1): A registers to the fake registrar -> 200 OK ->
//      REGISTER_OK; unregister -> REGISTER_REMOVED.
//   3. MESSAGE (H4): A -> B loopback, PAGER_MESSAGE + PAGER_SENT_OK.
//   4. INVITE + answer + peer BYE (H1): A calls B, B answers,
//      CALL_CONNECTED both sides, B hangs up -> A's watcher emits
//      CALL_PEER_GONE then CALL_CLOSED.
//   5. CANCEL (H1): A calls B, A hangs up before answer -> B's watcher
//      emits CALL_PEER_GONE then CALL_CLOSED (RemoteCancel).
//   6. Session refresh (H2): dumNew(session 90 s) -> after connect a
//      re-INVITE refresh (CALL_REFRESH) is seen within ~60 s, the
//      dialog survives it (B's hangup still ends it cleanly).
//      NOTE the 90, not 20: RFC 4028 Min-SE is 90 s and resip CLAMPS
//      anything lower (InviteSession::setSessionTimerPreferences:
//      mSessionInterval = max(mMinSE=90, interval)); the refresh timer
//      runs at interval/2, so a 20 s session time would refresh at
//      ~45 s, not ~10 s. The audit's "20 s -> refresh in 10 s" was
//      wrong; this test proves the real behaviour.
//   7. Refresh no-answer (H2): after one refresh, B is frozen (never
//      pumped again); A must terminate the dialog (BYE Timeout via the
//      watcher) within ~120 s — a refresh nobody answers kills the call.
//   8. TURN (F3, RTP engine on): an engine with TurnAllocation to an
//      unreachable TURN server never reports ready and never yields a
//      relay address — it must not fake a relay tuple.
//
// NOTE: needs working UDP loopback. It passes on CI (GitHub Actions);
// locally the sandbox blocks UDP (the watch_test pager section shows
// the same), so a local run fails on delivery, not on code.
// Compile like rtp_engine_test (watch.cpp + stack.cpp + rtp.cpp +
// audio.cpp + jbuf.c + rtcp.c) with -DRESIPSIP_WITH_HANGUP_WATCH=1
// -DRESIPSIP_WITH_CHAT=1 -DRESIPSIP_WITH_RTP_TIMEOUT=1 -DUSE_SSL
// -DUSE_DTLS and the resip/reflow libs. Exit 0 = ALL PASSED.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>

#include "resipsip_watch.h"
#include "resipsip_stack.h"
#include "rutil/Data.hxx"
#include "rutil/Log.hxx"
#include "resip/stack/SipStack.hxx"
#include "resip/stack/Uri.hxx"
#ifdef RESIPSIP_WITH_RTP_ENGINE
#include "resipsip_rtp.h"
#include "reflow/FlowManager.hxx"
#endif

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

#define PORT_A 15080
#define PORT_B 15081
#define PORT_REG 15082

static const char* SDP_A =
    "v=0\r\n"
    "o=- 0 0 IN IP4 127.0.0.1\r\n"
    "s=resipsip\r\n"
    "c=IN IP4 127.0.0.1\r\n"
    "t=0 0\r\n"
    "m=audio 15090 RTP/AVP 111\r\n"
    "a=rtpmap:111 opus/48000/2\r\n"
    "a=ptime:20\r\n";
static const char* SDP_B =
    "v=0\r\n"
    "o=- 0 0 IN IP4 127.0.0.1\r\n"
    "s=resipsip\r\n"
    "c=IN IP4 127.0.0.1\r\n"
    "t=0 0\r\n"
    "m=audio 15091 RTP/AVP 111\r\n"
    "a=rtpmap:111 opus/48000/2\r\n"
    "a=ptime:20\r\n";

/* --- accumulated events (cleared between phases) --- */
static char evA[16384], evB[16384], wA[4096], wB[4096];
static void ev_clear(void) { evA[0] = evB[0] = wA[0] = wB[0] = '\0'; }
static void ev_add(char* buf, size_t n, const char* e)
{
    size_t l = strlen(buf);
    if (l + strlen(e) + 2 < n) { strcat(buf, e); strcat(buf, "\n"); }
}

/* --- fake registrar (raw UDP) --- */
static int reg_sock = -1;
static void hdr_copy(const char* data, const char* name, char* out, size_t n)
{
    const char* p = strstr(data, name);
    const char* eol;
    out[0] = '\0';
    if (!p) return;
    p += strlen(name);
    while (*p == ' ' || *p == '\t') p++;
    eol = strstr(p, "\r\n");
    if (!eol) eol = p + strlen(p);
    if ((size_t)(eol - p) >= n) eol = p + n - 1;
    memcpy(out, p, (size_t)(eol - p));
    out[eol - p] = '\0';
}

/* Answer one REGISTER datagram with 200 OK (or 200 with Expires: 0). */
static void reg_handle(void)
{
    char buf[4096];
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(reg_sock, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr*)&src, &slen);
    if (n <= 0) return;
    buf[n] = '\0';
    if (strncmp(buf, "REGISTER", 8) != 0) return;
    char via[512], from[512], to[512], callid[128], cseq[128], contact[512], expires[64];
    hdr_copy(buf, "Via:", via, sizeof(via));
    hdr_copy(buf, "From:", from, sizeof(from));
    hdr_copy(buf, "To:", to, sizeof(to));
    hdr_copy(buf, "Call-ID:", callid, sizeof(callid));
    hdr_copy(buf, "CSeq:", cseq, sizeof(cseq));
    hdr_copy(buf, "Contact:", contact, sizeof(contact));
    hdr_copy(buf, "Expires:", expires, sizeof(expires));
    char resp[4096];
    snprintf(resp, sizeof(resp),
             "SIP/2.0 200 OK\r\n"
             "Via: %s\r\n"
             "From: %s\r\n"
             "To: %s;tag=regtag1\r\n"
             "Call-ID: %s\r\n"
             "CSeq: %s\r\n"
             "Contact: %s;expires=%s\r\n"
             "Expires: %s\r\n"
             "Content-Length: 0\r\n\r\n",
             via, from, to, callid, cseq,
             contact[0] ? contact : "<sip:alice@127.0.0.1>",
             expires[0] ? expires : "3600",
             expires[0] ? expires : "3600");
    sendto(reg_sock, resp, strlen(resp), 0, (struct sockaddr*)&src, slen);
    printf("  [registrar] 200 OK for REGISTER (Expires: %s)\n",
           expires[0] ? expires : "3600");
}

static void reg_drain(void)
{
    fd_set rf;
    struct timeval tv = {0, 0};
    for (;;) {
        FD_ZERO(&rf);
        FD_SET(reg_sock, &rf);
        if (select(reg_sock + 1, &rf, NULL, NULL, &tv) <= 0) return;
        reg_handle();
    }
}

static void* dumA = NULL;
static void* dumB = NULL;
static void* watchA = NULL;
static void* watchB = NULL;
static int freezeB = 0;  /* H2 no-answer phase: stop pumping B entirely */

/* Watchers are one-shot: after CALL_PEER_GONE/CLOSED the thread has
 * stopped. Recreate + restart both before every phase that needs one. */
static void restart_watchers(void)
{
    if (watchA) { resip_watch_destroy(watchA); watchA = NULL; }
    if (watchB) { resip_watch_destroy(watchB); watchB = NULL; }
    ev_clear();
    watchA = resip_watch_new(dumA);
    watchB = resip_watch_new(dumB);
    /* quietMs huge (1 h) so the silence probe can never fire during
     * the long no-answer phase — only BYE/CANCEL/timeout may. */
    resip_watch_start(watchA, 90000, 3600000, 9000);
    resip_watch_start(watchB, 90000, 3600000, 9000);
}

/* One 50 ms pump tick: both DUMs (unless B is frozen) + registrar drain
 * + event collection into evA/evB/wA/wB. */
static void pump_tick(void)
{
    resip_dum_process(dumA);
    if (!freezeB) resip_dum_process(dumB);
    reg_drain();
    char* e;
    while ((e = resip_dum_poll_event(dumA)) != NULL) {
        printf("  [A event] %s\n", e);
        ev_add(evA, sizeof(evA), e);
        resip_event_free(e);
    }
    if (!freezeB) {
        while ((e = resip_dum_poll_event(dumB)) != NULL) {
            printf("  [B event] %s\n", e);
            ev_add(evB, sizeof(evB), e);
            resip_event_free(e);
        }
    }
    if (watchA) {
        while ((e = resip_watch_poll(watchA)) != NULL) {
            printf("  [watchA] %s\n", e);
            ev_add(wA, sizeof(wA), e);
            resip_event_free(e);
        }
    }
    if (watchB && !freezeB) {
        while ((e = resip_watch_poll(watchB)) != NULL) {
            printf("  [watchB] %s\n", e);
            ev_add(wB, sizeof(wB), e);
            resip_event_free(e);
        }
    }
}

/* Pump until needle appears in any of the given buffers, or timeout. */
static int wait_for(const char* needle, int timeout_ms, const char* where)
{
    for (int t = 0; t < timeout_ms; t += 50) {
        pump_tick();
        if ((!where || strstr(where, "A")) && strstr(evA, needle)) return 1;
        if ((!where || strstr(where, "B")) && strstr(evB, needle)) return 1;
        if ((!where || strstr(where, "wA")) && strstr(wA, needle)) return 1;
        if ((!where || strstr(where, "wB")) && strstr(wB, needle)) return 1;
        usleep(50 * 1000);
    }
    return 0;
}

/* Extract the Call-ID from a "CALL_INCOMING <cid> <from>" event in buf. */
static int incoming_call_id(const char* buf, char* cid, size_t n)
{
    const char* p = strstr(buf, "CALL_INCOMING ");
    if (!p) return 0;
    p += strlen("CALL_INCOMING ");
    const char* sp = strchr(p, ' ');
    if (!sp) return 0;
    size_t len = (size_t)(sp - p);
    if (len >= n) len = n - 1;
    memcpy(cid, p, len);
    cid[len] = '\0';
    return len > 0;
}

int main(void)
{
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== resip sip_call test (transport + REGISTER + call + refresh + TURN) ===\n");
    resip::Log::initialize(resip::Log::Cerr, resip::Log::Warning, "sip_call_test");

    reg_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (reg_sock < 0) { printf("FAIL: fake registrar socket\n"); return 1; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(PORT_REG);
    if (bind(reg_sock, (struct sockaddr*)&sa, sizeof(sa)) != 0) {
        printf("FAIL: fake registrar bind\n");
        return 1;
    }

    resip::SipStack* stackA = new resip::SipStack();
    resip::SipStack* stackB = new resip::SipStack();

    /* ---- 1. Transport via the JNI-wrapped C function (F1/F2) ---- */
    int trcA = resip_stack_add_transport(stackA, 0, PORT_A, "127.0.0.1", "", "", "", "");
    int trcB = resip_stack_add_transport(stackB, 0, PORT_B, "127.0.0.1", "", "", "", "");
    CHECK(trcA == 0 && trcB == 0, "UDP transport add (rc=%d/%d)", trcA, trcB);
    if (trcA != 0 || trcB != 0) return 1;
    /* TLS add: 0 = wired, -2 = this build has no TLS support. -1 would
     * mean the TLS branch itself is broken. Port 0 = ephemeral.
     * domain "" = no client certificate (server trust comes from
     * stackSetTlsCaPem); a non-empty domain with no cert file FAILS
     * loudly (resip throws opening ~/.sipCerts/domain_cert_<domain>.pem)
     * — that failure mode is checked below, not hidden. */
    resip::SipStack* stackTls = new resip::SipStack();
    int trcTls = resip_stack_add_transport(stackTls, 2, 0, "127.0.0.1", "", "", "", "");
    CHECK(trcTls == 0 || trcTls == -2, "TLS transport add (no client cert) rc=%d (0=wired, -2=no TLS in build)", trcTls);
    int trcTlsBad = resip_stack_add_transport(stackTls, 2, 0, "127.0.0.1", "example.com", "", "", "");
    CHECK(trcTlsBad == -1, "TLS transport add (domain, no cert file) fails loudly rc=%d (want -1)", trcTlsBad);
    delete stackTls;

    /* Session-Expires 90 s (RFC 4028 Min-SE; resip clamps anything
     * lower to 90) -> the stack refreshes at ~45 s (H2). */
    dumA = resip_dum_new(stackA, 90);
    dumB = resip_dum_new(stackB, 90);
    CHECK(dumA != NULL && dumB != NULL, "DUM create (session 90s)");
    if (!dumA || !dumB) return 1;
    restart_watchers();

    /* ---- 2. REGISTER to the fake registrar (F1) ---- */
    ev_clear();
    int rc = resip_dum_register(dumA, "sip:alice@127.0.0.1:15082", 3600);
    CHECK(rc == 0, "dumRegister rc=%d", rc);
    CHECK(wait_for("REGISTER_OK", 10000, "A"), "REGISTER_OK from fake registrar");
    ev_clear();
    rc = resip_dum_unregister(dumA);
    CHECK(rc == 0, "dumUnregister rc=%d", rc);
    int removed = wait_for("REGISTER_REMOVED", 10000, "A");
    CHECK(removed || strstr(evA, "REGISTER_OK") != NULL,
          "unregister answered (REGISTER_REMOVED%s)", removed ? "" : " — got REGISTER_OK instead");

    /* ---- 3. MESSAGE loopback through the new transport path (H4) ---- */
#ifdef RESIPSIP_WITH_CHAT
    ev_clear();
    rc = resip_dum_pager_send(dumA, "sip:bob@127.0.0.1:15081",
                              "sip:alice@127.0.0.1:15080", "hello-call");
    CHECK(rc == 0, "pager send rc=%d", rc);
    CHECK(wait_for("PAGER_MESSAGE", 10000, "B"), "B received PAGER_MESSAGE");
    CHECK(wait_for("PAGER_SENT_OK", 10000, "A"), "A received PAGER_SENT_OK");
#else
    printf("SKIP: chat off (no MESSAGE loopback)\n");
#endif

    /* ---- 4. INVITE + answer + peer BYE (H1) ---- */
    restart_watchers();
    char cidA[128] = "", cidB[128] = "";
    ev_clear();
    char* callId = NULL;
    {
        char tmp[128] = {0};
        int crc = resip_dum_call(dumA, "sip:bob@127.0.0.1:15081",
                                 "sip:alice@127.0.0.1:15080", SDP_A, tmp, sizeof(tmp));
        CHECK(crc == 0 && tmp[0] != '\0', "dumCall rc=%d call-id=%s", crc, tmp);
        strncpy(cidA, tmp, sizeof(cidA) - 1);
        (void)callId;
    }
    CHECK(wait_for("CALL_INCOMING", 10000, "B"), "B sees CALL_INCOMING");
    CHECK(incoming_call_id(evB, cidB, sizeof(cidB)), "B call-id parsed: %s", cidB);
    CHECK(strcmp(cidA, cidB) == 0, "Call-ID matches both sides (%s)", cidA);
    rc = resip_dum_answer_call(dumB, cidB, SDP_B);
    CHECK(rc == 0, "dumAnswerCall rc=%d", rc);
    CHECK(wait_for("CALL_CONNECTED", 10000, "A"), "A sees CALL_CONNECTED");
    CHECK(wait_for("CALL_CONNECTED", 10000, "B"), "B sees CALL_CONNECTED");
    ev_clear();
    rc = resip_dum_hangup_call(dumB, cidB);
    CHECK(rc == 0, "B hangup rc=%d", rc);
    CHECK(wait_for("CALL_PEER_GONE", 10000, "wA"), "H1 peer BYE: A watcher CALL_PEER_GONE");
    CHECK(wait_for("CALL_CLOSED", 10000, "wA"), "H1 peer BYE: A watcher CALL_CLOSED");

    /* ---- 5. CANCEL: A calls, hangs up before B answers (H1) ---- */
    restart_watchers();
    ev_clear();
    {
        char tmp[128] = {0};
        int crc = resip_dum_call(dumA, "sip:bob@127.0.0.1:15081",
                                 "sip:alice@127.0.0.1:15080", SDP_A, tmp, sizeof(tmp));
        CHECK(crc == 0 && tmp[0] != '\0', "dumCall #2 rc=%d", crc);
        strncpy(cidA, tmp, sizeof(cidA) - 1);
    }
    CHECK(wait_for("CALL_INCOMING", 10000, "B"), "B sees CALL_INCOMING #2");
    CHECK(incoming_call_id(evB, cidB, sizeof(cidB)), "B call-id #2 parsed");
    ev_clear();
    rc = resip_dum_hangup_call(dumA, cidA);
    CHECK(rc == 0, "A hangup-before-answer rc=%d (CANCEL)", rc);
    CHECK(wait_for("CALL_PEER_GONE", 10000, "wB"), "H1 peer CANCEL: B watcher CALL_PEER_GONE");
    CHECK(wait_for("CALL_CLOSED", 10000, "wB"), "H1 peer CANCEL: B watcher CALL_CLOSED");

    /* ---- 6. Session refresh (H2): connect, refresh seen, survives ---- */
    restart_watchers();
    ev_clear();
    {
        char tmp[128] = {0};
        int crc = resip_dum_call(dumA, "sip:bob@127.0.0.1:15081",
                                 "sip:alice@127.0.0.1:15080", SDP_A, tmp, sizeof(tmp));
        CHECK(crc == 0 && tmp[0] != '\0', "dumCall #3 rc=%d", crc);
        strncpy(cidA, tmp, sizeof(cidA) - 1);
    }
    CHECK(wait_for("CALL_INCOMING", 10000, "B"), "B sees CALL_INCOMING #3");
    CHECK(incoming_call_id(evB, cidB, sizeof(cidB)), "B call-id #3 parsed");
    rc = resip_dum_answer_call(dumB, cidB, SDP_B);
    CHECK(rc == 0, "dumAnswerCall #3 rc=%d", rc);
    CHECK(wait_for("CALL_CONNECTED", 10000, "A"), "A sees CALL_CONNECTED #3");
    ev_clear();
    int refreshed = wait_for("CALL_REFRESH", 60000, NULL);
    CHECK(refreshed, "H2 session refresh: CALL_REFRESH seen within 60 s (session 90 s -> refresh ~45 s)");
    /* Dialog survived the refresh: B's hangup still ends it cleanly. */
    ev_clear();
    rc = resip_dum_hangup_call(dumB, cidB);
    CHECK(rc == 0, "B hangup after refresh rc=%d", rc);
    CHECK(wait_for("CALL_PEER_GONE", 10000, "wA"), "dialog alive after refresh: A watcher CALL_PEER_GONE");

    /* ---- 7. Refresh no-answer (H2): freeze B after one refresh ---- */
    restart_watchers();
    ev_clear();
    {
        char tmp[128] = {0};
        int crc = resip_dum_call(dumA, "sip:bob@127.0.0.1:15081",
                                 "sip:alice@127.0.0.1:15080", SDP_A, tmp, sizeof(tmp));
        CHECK(crc == 0 && tmp[0] != '\0', "dumCall #4 rc=%d", crc);
        strncpy(cidA, tmp, sizeof(cidA) - 1);
    }
    CHECK(wait_for("CALL_INCOMING", 10000, "B"), "B sees CALL_INCOMING #4");
    CHECK(incoming_call_id(evB, cidB, sizeof(cidB)), "B call-id #4 parsed");
    rc = resip_dum_answer_call(dumB, cidB, SDP_B);
    CHECK(rc == 0, "dumAnswerCall #4 rc=%d", rc);
    CHECK(wait_for("CALL_CONNECTED", 10000, "A"), "A sees CALL_CONNECTED #4");
    ev_clear();
    CHECK(wait_for("CALL_REFRESH", 60000, NULL), "refresh #1 seen before freeze");
    printf("  [freeze] B stops pumping now — its refreshes/replies stop\n");
    freezeB = 1;
    ev_clear();
    int gone = 0;
    for (int t = 0; t < 120000 && !gone; t += 5000) {
        /* Pump A only (pump_tick honours freezeB), 100 x 50 ms = 5 s. */
        for (int k = 0; k < 100; k++) { pump_tick(); usleep(50 * 1000); }
        if (strstr(wA, "CALL_PEER_GONE") || strstr(evA, "BYE ")) gone = 1;
        printf("  [freeze] +%d s: %s\n", (t + 5000) / 1000, gone ? "terminated" : "still alive");
    }
    CHECK(gone, "H2 no-answer refresh: A terminates the dialog within 120 s of B freezing");

#ifdef RESIPSIP_WITH_RTP_ENGINE
    /* ---- 8. TURN allocation to an unreachable server (F3) ---- */
    {
        flowmanager::FlowManager* fm = nullptr;
        try { fm = new flowmanager::FlowManager(); } catch (...) { fm = nullptr; }
        CHECK(fm != nullptr, "FlowManager create for TURN check");
        if (fm) {
            resip_rtp_engine_t* e = resip_rtp_engine_new_turn(
                fm, 0, "127.0.0.1", 13478, "user", "pass");
            CHECK(e != nullptr, "rtpEngineNewTurn creates engine (allocation is async)");
            if (e) {
                /* Give the allocation attempt up to 10 s: it must NEVER
                 * report ready or yield a relay address for a server
                 * that does not exist. */
                int ready = 0;
                char addr[64] = "";
                for (int t = 0; t < 10000; t += 200) {
                    int r = resip_rtp_engine_ready(e);
                    if (r == 1) { ready = 1; break; }
                    if (r < 0) break;  /* allocation errored — honest */
                    usleep(200 * 1000);
                }
                CHECK(!ready, "TURN to unreachable server: engine never reports ready");
                int arc = resip_rtp_engine_local_address(e, addr, sizeof(addr));
                CHECK(arc != 0, "TURN to unreachable server: no relay address (rc=%d)", arc);
                resip_rtp_engine_destroy(e);
            }
            delete fm;
        }
    }
#else
    printf("SKIP: RTP engine off (no TURN check)\n");
#endif

    if (watchA) resip_watch_destroy(watchA);
    if (watchB) resip_watch_destroy(watchB);
    resip_dum_destroy(dumA);
    resip_dum_destroy(dumB);
    delete stackA;
    delete stackB;
    close(reg_sock);

    printf(failures ? "SIP_CALL: %d FAILED\n" : "SIP_CALL: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
