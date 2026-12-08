// Host test for SIP MESSAGE chat + the hangup watcher (silence probe).
// Two loopback stacks (127.0.0.1:15060 / :15061), one DUM each.
//   1. MESSAGE loopback: A sends "hello" to B, B's DUM reports
//      PAGER_MESSAGE and A's DUM reports PAGER_SENT_OK.
//   2. Silence probe: watcher on B started with quietMs=1000, no RTP
//      fed -> CALL_PEER_GONE then CALL_CLOSED within ~2 s.
//   3. RTP-alive: watcher started with quietMs=1000, rtp_seen fed every
//      500 ms for 3 s -> NO CALL_PEER_GONE.
// The DUM BYE/CANCEL trace path (a real dialog's BYE) is NOT exercised
// here — it needs a full INVITE dialog; it is code-level only and must
// be proven on a real call (see DESIGN.md section 6).
// Compile with -DRESIPSIP_WITH_HANGUP_WATCH=1 -DRESIPSIP_WITH_CHAT=1
// and link resipsip_watch.cpp + libresipmedia.a + libdum.a +
// libresip.a + librutil.a + libresipares.a + -lssl -lcrypto -lpthread
// -lm -lstdc++. Exit 0 = ALL PASSED, 1 = any FAILED.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "resipsip_watch.h"
#include "resipsip_stack.h"
#include "rutil/Data.hxx"
#include "rutil/Log.hxx"
#include "resip/stack/SipStack.hxx"
#include "resip/stack/Uri.hxx"

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

// Pump both DUMs for up to timeout_ms, collecting B's events.
// Returns 1 if `needle` appeared in B's events.
static int pump_until(void* dumA, void* dumB, const char* needle, int timeout_ms)
{
    int found = 0;
    for (int t = 0; t < timeout_ms; t += 50) {
        resip_dum_process(dumA);
        resip_dum_process(dumB);
        char* e;
        while ((e = resip_dum_poll_event(dumB)) != NULL) {
            printf("  [B event] %s\n", e);
            if (needle && strstr(e, needle)) found = 1;
            resip_event_free(e);
        }
        while ((e = resip_dum_poll_event(dumA)) != NULL) {
            printf("  [A event] %s\n", e);
            if (needle && strstr(e, needle)) found = 1;
            resip_event_free(e);
        }
        if (found) return 1;
        usleep(50 * 1000);
    }
    return found;
}

int main(void)
{
    // Unbuffered stdout: if the test ever crashes again, the progress
    // printed so far must survive (block-buffered output is lost in
    // a segfault, which is how step 14's crash hid all its output).
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== resip watch test (chat + silence probe) ===\n");
    resip::Log::initialize(resip::Log::Cerr, resip::Log::Warning, "watch_test");

    resip::SipStack* stackA = new resip::SipStack();
    resip::SipStack* stackB = new resip::SipStack();
    // Fake-hunt Phase 2 (F1): transports go through resip_stack_add_transport
    // — the exact C function the JNI stackAddTransport() wraps — not a
    // direct SipStack::addTransport() call. This test proves the JNI path.
    int trcA = resip_stack_add_transport(stackA, 0 /* UDP */, 15060, "127.0.0.1", "", "", "", "");
    int trcB = resip_stack_add_transport(stackB, 0 /* UDP */, 15061, "127.0.0.1", "", "", "", "");
    CHECK(trcA == 0 && trcB == 0, "transport add via resip_stack_add_transport (rc=%d/%d)", trcA, trcB);
    if (trcA != 0 || trcB != 0) return 1;
    // NOTE: do NOT call stack->run() — resip_dum_process() drives the
    // stack (stack->process(0)) itself, the non-threaded pattern from
    // apps/echoTest/echoTest.cxx (stack->process(50) + dum->process()).
    // Calling run() as well would double-pump the stack.

    void* dumA = resip_dum_new(stackA, 20);
    void* dumB = resip_dum_new(stackB, 20);
    CHECK(dumA != NULL && dumB != NULL, "DUM create (session 20s)");
    if (!dumA || !dumB) return 1;

    // ---- 1. MESSAGE loopback (chat) ----
#ifdef RESIPSIP_WITH_CHAT
    int rc = resip_dum_pager_send(dumA, "sip:bob@127.0.0.1:15061",
                                  "sip:alice@127.0.0.1:15060", "hello-watch");
    CHECK(rc == 0, "pager send rc=%d", rc);
    int got_msg = pump_until(dumA, dumB, "PAGER_MESSAGE", 5000);
    CHECK(got_msg, "B received PAGER_MESSAGE");
    int got_ok = pump_until(dumA, dumB, "PAGER_SENT_OK", 5000);
    CHECK(got_ok, "A received PAGER_SENT_OK");
#else
    printf("SKIP: chat off (no MESSAGE loopback)\n");
#endif

    // ---- 2. Silence probe fires (watcher) ----
#ifdef RESIPSIP_WITH_HANGUP_WATCH
    void* watch = resip_watch_new(dumB);
    CHECK(watch != NULL, "watcher create");
    resip_watch_start(watch, 20000, 1000, 9000);
    int gone = 0, closed = 0;
    for (int t = 0; t < 4000 && !(gone && closed); t += 50) {
        resip_dum_process(dumA);
        resip_dum_process(dumB);
        char* e;
        while ((e = resip_watch_poll(watch)) != NULL) {
            printf("  [watch] %s\n", e);
            if (strstr(e, "CALL_PEER_GONE")) gone = 1;
            if (strstr(e, "CALL_CLOSED")) closed = 1;
            resip_event_free(e);
        }
        usleep(50 * 1000);
    }
    CHECK(gone, "silence probe: CALL_PEER_GONE within 4 s (no RTP)");
    CHECK(closed, "silence probe: CALL_CLOSED follows");
    resip_watch_destroy(watch);

    // ---- 3. RTP-alive suppresses the probe ----
    watch = resip_watch_new(dumB);
    resip_watch_start(watch, 20000, 1000, 9000);
    gone = 0;
    for (int t = 0; t < 3000; t += 100) {
        resip_dum_process(dumA);
        resip_dum_process(dumB);
        resip_watch_rtp_seen(watch);
        char* e;
        while ((e = resip_watch_poll(watch)) != NULL) {
            printf("  [watch] %s\n", e);
            if (strstr(e, "CALL_PEER_GONE")) gone = 1;
            resip_event_free(e);
        }
        usleep(100 * 1000);
    }
    CHECK(!gone, "RTP fed every 100 ms: no CALL_PEER_GONE in 3 s");
    resip_watch_destroy(watch);

    // ---- 4. RTP-timeout OFF (round 2): the silence probe is gated ----
    // With the RTP timeout turned off at runtime, the watcher emits
    // NOTHING on silence (no CALL_PEER_GONE after quietMs), while the
    // BYE/CANCEL/timeout path stays live — re-enabling the probe fires
    // CALL_PEER_GONE at once (the watcher is alive, the DUM-event loop
    // untouched). The DUM BYE path itself still needs a full INVITE
    // dialog, so it is code-level only here (same honest scope as
    // round 1) and must be proven on a real call.
#ifdef RESIPSIP_WITH_RTP_TIMEOUT
    watch = resip_watch_new(dumB);
    resip_watch_set_rtp_timeout(watch, 0);
    resip_watch_start(watch, 20000, 1000, 9000);
    gone = 0;
    for (int t = 0; t < 3000; t += 100) {
        resip_dum_process(dumA);
        resip_dum_process(dumB);
        char* e;
        while ((e = resip_watch_poll(watch)) != NULL) {
            printf("  [watch] %s\n", e);
            if (strstr(e, "CALL_PEER_GONE")) gone = 1;
            resip_event_free(e);
        }
        usleep(100 * 1000);
    }
    CHECK(!gone, "RTP-timeout OFF: no CALL_PEER_GONE in 3 s of silence");
    // Re-enable: the probe re-arms (no RTP since start) and fires.
    resip_watch_set_rtp_timeout(watch, 1);
    gone = 0; closed = 0;
    for (int t = 0; t < 2000 && !(gone && closed); t += 50) {
        resip_dum_process(dumA);
        resip_dum_process(dumB);
        char* e;
        while ((e = resip_watch_poll(watch)) != NULL) {
            printf("  [watch] %s\n", e);
            if (strstr(e, "CALL_PEER_GONE")) gone = 1;
            if (strstr(e, "CALL_CLOSED")) closed = 1;
            resip_event_free(e);
        }
        usleep(50 * 1000);
    }
    CHECK(gone && closed, "RTP-timeout re-enabled: CALL_PEER_GONE/CLOSED fire");
    resip_watch_destroy(watch);
#else
    printf("SKIP: RTP-timeout feature off (no runtime gate to test)\n");
#endif
#else
    printf("SKIP: hangup watcher off (no silence probe)\n");
#endif

    resip_dum_destroy(dumA);
    resip_dum_destroy(dumB);
    // No stack->shutdown(): the stacks were never run() (the pump
    // drives them); delete directly.
    delete stackA;
    delete stackB;

    printf(failures ? "WATCH: %d FAILED\n" : "WATCH: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
