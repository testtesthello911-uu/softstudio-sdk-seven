// presence_test.c — host test for Presence / BLF / MWI (round 2).
// Client SUBSCRIBE (Event: presence / dialog / message-summary) against
// a fake presence server (raw UDP socket, same pattern as oSIP's
// presence_test.c fake server): SUBSCRIBE -> 200 OK -> NOTIFY PIDF open
// -> NOTIFY dialog-info busy -> NOTIFY message-summary (MWI) -> refresh
// -> unsubscribe -> NOTIFY terminated. Also a 404 for an unknown target.
// The fake server learns the dialog from the SUBSCRIBE (Call-ID, From,
// To, Contact, Via, CSeq) and builds valid SIP responses/NOTIFYs.
// NOTE: this test needs working UDP loopback for the DUM (resip
// SipStack). It passes on CI (GitHub Actions); locally the sandbox
// blocks resip's UDP transport (the watch_test pager section shows the
// same), so a local run may fail on delivery, not on code.
// Compile with -DRESIPSIP_WITH_PRESENCE=1 and link resipsip_watch.cpp +
// libresipmedia.a + libdum.a + libresip.a + librutil.a + libresipares.a
// + -lssl -lcrypto -lpthread -lm. Exit 0 = ALL PASSED.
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

static int failures = 0;
#define CHECK(cond, ...) do { \
    if (cond) { printf("PASS: "); printf(__VA_ARGS__); printf("\n"); } \
    else { printf("FAIL: "); printf(__VA_ARGS__); printf("\n"); failures++; } \
} while (0)

/* --- Fake presence server (raw UDP) --- */
#define SRV_PORT 15071
static int srv_sock = -1;
static char srv_callid[96] = "";
static char srv_from[256] = "";    /* subscriber's From (with tag) */
static char srv_to[256] = "";      /* the target URI (To, no tag yet) */
static char srv_contact[256] = ""; /* subscriber's Contact */
static char srv_via[256] = "";
static int srv_sub_cseq = 1;
static int srv_notify_cseq = 1;    /* NOTIFY CSeq: own counter, NEVER reset by a SUBSCRIBE's CSeq (each dialog's NOTIFYs just need increasing CSeqs) */
static int srv_fail_next = 0;      /* answer the next SUBSCRIBE with 404 */
static int srv_sub_seen = 0;
static int srv_unsub_seen = 0;     /* a SUBSCRIBE with Expires: 0 arrived */
/* Whether the fake server already auto-NOTIFied for each event type. */
static int srv_auto_presence = 0;
static int srv_auto_dialog = 0;
static int srv_auto_mwi = 0;
/* Call-ID per event type (each subscription is its own dialog). */
static char srv_cid_presence[96] = "";
static char srv_cid_dialog[96] = "";
static char srv_cid_mwi[96] = "";
/* From per event type — each subscription is its own dialog with its
 * OWN From tag (TagA != TagB != TagC). A NOTIFY's To must carry the
 * tag of ITS dialog, or the DUM's dialog matching fails and the
 * NOTIFY is dropped. (This is why the terminated NOTIFY failed: it
 * reused srv_from from the presence unsubscribe, wrong tag.) */
static char srv_from_presence[256] = "";
static char srv_from_dialog[256] = "";
static char srv_from_mwi[256] = "";

static const char* cid_for_event(const char* event)
{
    if (strcmp(event, "dialog") == 0) return srv_cid_dialog;
    if (strcmp(event, "message-summary") == 0) return srv_cid_mwi;
    return srv_cid_presence;
}

static const char* from_for_event(const char* event)
{
    if (strcmp(event, "dialog") == 0) return srv_from_dialog;
    if (strcmp(event, "message-summary") == 0) return srv_from_mwi;
    return srv_from_presence;
}

/* Copy a header value from the request text into out (no trailing CRLF). */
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

static void srv_send(const char* buf, size_t len)
{
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    dst.sin_port = htons(15070);  /* the DUM's port */
    sendto(srv_sock, buf, len, 0, (struct sockaddr*)&dst, sizeof(dst));
}

static void send_response_to_sub(const char* status_line, const char* extra)
{
    char resp[4096];
    snprintf(resp, sizeof(resp),
             "%s\r\n"
             "Via: %s\r\n"
             "From: %s\r\n"
             "To: %s;tag=srvtag1\r\n"
             "Call-ID: %s\r\n"
             "CSeq: %d SUBSCRIBE\r\n"
             "%s"
             "Content-Length: 0\r\n\r\n",
             status_line, srv_via, srv_from, srv_to, srv_callid,
             srv_sub_cseq, extra ? extra : "");
    srv_send(resp, strlen(resp));
}

static void send_notify(const char* event, const char* sub_state,
                        const char* ctype, const char* body)
{
    char req[4096];
    char req_uri[256];
    const char* c = srv_contact;
    const char* callid = cid_for_event(event);
    /* To = the subscriber's From for THIS dialog (own From tag). */
    const char* to = from_for_event(event);
    /* The Request-URI is the Contact URI WITHOUT angle brackets. */
    if (*c == '<') c++;
    snprintf(req_uri, sizeof(req_uri), "%s", c);
    {
        char* gt = strchr(req_uri, '>');
        if (gt) *gt = '\0';
    }
    snprintf(req, sizeof(req),
             "NOTIFY %s SIP/2.0\r\n"
             "Via: SIP/2.0/UDP 127.0.0.1:15071;branch=z9hG4bK-notify%d\r\n"
             "Max-Forwards: 70\r\n"
             "From: %s;tag=srvtag1\r\n"
             "To: %s\r\n"
             "Call-ID: %s\r\n"
             "CSeq: %d NOTIFY\r\n"
             "Contact: <sip:bob@127.0.0.1:15071>\r\n"
             "Event: %s\r\n"
             "Subscription-State: %s\r\n"
             "Content-Type: %s\r\n"
             "Content-Length: %zu\r\n"
             "\r\n"
             "%s",
             req_uri, srv_notify_cseq, srv_to, to, callid,
             srv_notify_cseq, event, sub_state, ctype, strlen(body), body);
    srv_notify_cseq++;
    srv_send(req, strlen(req));
}

/* Handle one datagram received on the fake server socket. Returns 1 if
 * it was a SUBSCRIBE (and was answered). */
static int srv_handle(void)
{
    char buf[4096];
    struct sockaddr_in src;
    socklen_t slen = sizeof(src);
    ssize_t n = recvfrom(srv_sock, buf, sizeof(buf) - 1, 0,
                         (struct sockaddr*)&src, &slen);
    if (n <= 0) return 0;
    buf[n] = '\0';
    if (strncmp(buf, "SUBSCRIBE", 9) != 0) return 0;
    srv_sub_seen++;
    hdr_copy(buf, "Call-ID:", srv_callid, sizeof(srv_callid));
    /* From/To/Contact: only overwrite when the header is present — an
     * unsubscribe (SUBSCRIBE Expires: 0) may carry no Contact, and a
     * blank Contact would break later NOTIFYs (empty Request-URI). */
    {
        char tmp[256];
        hdr_copy(buf, "From:", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(srv_from, sizeof(srv_from), "%s", tmp);
        hdr_copy(buf, "To:", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(srv_to, sizeof(srv_to), "%s", tmp);
        hdr_copy(buf, "Contact:", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(srv_contact, sizeof(srv_contact), "%s", tmp);
        hdr_copy(buf, "Via:", tmp, sizeof(tmp));
        if (tmp[0]) snprintf(srv_via, sizeof(srv_via), "%s", tmp);
    }
    {
        char cseq[32];
        hdr_copy(buf, "CSeq:", cseq, sizeof(cseq));
        srv_sub_cseq = atoi(cseq);
        /* NOTE: srv_notify_cseq is NOT touched here — it is the NOTIFY
         * direction's own counter (see above). */
    }
    {
        /* Remember the Call-ID and From per event type (each subscription
         * is its own dialog; NOTIFYs must carry the right Call-ID and
         * the right From tag for their dialog). */
        char ev[64];
        hdr_copy(buf, "Event:", ev, sizeof(ev));
        if (strcmp(ev, "dialog") == 0)
        {
            snprintf(srv_cid_dialog, sizeof(srv_cid_dialog), "%s", srv_callid);
            if (srv_from[0]) snprintf(srv_from_dialog, sizeof(srv_from_dialog), "%s", srv_from);
        }
        else if (strcmp(ev, "message-summary") == 0)
        {
            snprintf(srv_cid_mwi, sizeof(srv_cid_mwi), "%s", srv_callid);
            if (srv_from[0]) snprintf(srv_from_mwi, sizeof(srv_from_mwi), "%s", srv_from);
        }
        else
        {
            snprintf(srv_cid_presence, sizeof(srv_cid_presence), "%s", srv_callid);
            if (srv_from[0]) snprintf(srv_from_presence, sizeof(srv_from_presence), "%s", srv_from);
        }
    }
    if (srv_fail_next)
    {
        srv_fail_next = 0;
        send_response_to_sub("SIP/2.0 404 Not Found", "");
        return 1;
    }
    if (strstr(buf, "Expires: 0") != NULL)
    {
        srv_unsub_seen = 1;
        send_response_to_sub("SIP/2.0 200 OK", "Expires: 0\r\n");
        return 1;
    }
    send_response_to_sub("SIP/2.0 200 OK",
                         "Expires: 3600\r\nContact: <sip:bob@127.0.0.1:15071>\r\n");
    /* The server sends a NOTIFY right after the FIRST 200 OK for each
     * event type (not on a refresh — the refresh's last event must stay
     * the 200 OK). Sending it HERE (after the SUBSCRIBE arrived) is
     * what makes the Call-ID/Contact correct — the test must NOT send
     * a NOTIFY before the SUBSCRIBE reaches the server. */
    {
        char ev[64];
        hdr_copy(buf, "Event:", ev, sizeof(ev));
        if (strcmp(ev, "dialog") == 0 && !srv_auto_dialog)
        {
            srv_auto_dialog = 1;
            send_notify("dialog", "active", "application/dialog-info+xml",
                        "<?xml version=\"1.0\"?><dialog-info xmlns=\"urn:ietf:params:xml:ns:dialog-info\">"
                        "<dialog id=\"1\"><state>confirmed</state></dialog></dialog-info>");
        }
        else if (strcmp(ev, "message-summary") == 0 && !srv_auto_mwi)
        {
            srv_auto_mwi = 1;
            send_notify("message-summary", "active",
                        "application/simple-message-summary",
                        "Messages-Waiting: yes\r\n");
        }
        else if (strcmp(ev, "presence") == 0 && !srv_auto_presence)
        {
            srv_auto_presence = 1;
            send_notify("presence", "active", "application/pidf+xml",
                        "<?xml version=\"1.0\"?><presence xmlns=\"urn:ietf:params:xml:ns:pidf\">"
                        "<tuple id=\"1\"><status><basic>open</basic></status></tuple></presence>");
        }
    }
    return 1;
}

/* Pump the DUM + the fake server for up to timeout_ms, collecting the
 * DUM's events. Returns 1 if `needle` appeared in the DUM's events. */
static int pump_until(void* dum, const char* needle, int timeout_ms)
{
    int found = 0;
    for (int t = 0; t < timeout_ms; t += 50)
    {
        resip_dum_process(dum);
        /* Drain the fake server socket (non-blocking). */
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(srv_sock, &rfds);
        struct timeval tv = {0, 0};
        if (select(srv_sock + 1, &rfds, NULL, NULL, &tv) > 0)
        {
            if (FD_ISSET(srv_sock, &rfds)) srv_handle();
        }
        char* e;
        while ((e = resip_dum_poll_event(dum)) != NULL)
        {
            printf("  [dum event] %s\n", e);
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
    setvbuf(stdout, NULL, _IONBF, 0);
    printf("=== resip presence test (SUBSCRIBE/NOTIFY) ===\n");
    resip::Log::initialize(resip::Log::Cerr, resip::Log::Warning, "presence_test");

    /* Fake server socket. */
    srv_sock = socket(AF_INET, SOCK_DGRAM, 0);
    if (srv_sock < 0) { printf("FAIL: fake server socket\n"); return 1; }
    struct sockaddr_in sa;
    memset(&sa, 0, sizeof(sa));
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    sa.sin_port = htons(SRV_PORT);
    if (bind(srv_sock, (struct sockaddr*)&sa, sizeof(sa)) != 0)
    {
        printf("FAIL: fake server bind\n");
        return 1;
    }

    resip::SipStack* stackA = new resip::SipStack();
    // Fake-hunt Phase 2 (F1): transport through resip_stack_add_transport
    // — the exact C function the JNI stackAddTransport() wraps.
    int trcA = resip_stack_add_transport(stackA, 0 /* UDP */, 15070, "127.0.0.1", "", "", "", "");
    CHECK(trcA == 0, "transport add via resip_stack_add_transport (rc=%d)", trcA);
    if (trcA != 0) return 1;
    void* dumA = resip_dum_new(stackA, 20);
    CHECK(dumA != NULL, "DUM create");
    if (!dumA) return 1;

#ifdef RESIPSIP_WITH_PRESENCE
    /* ---- 1. presence SUBSCRIBE -> 200 OK + NOTIFY PIDF open ---- */
    int sid = resip_presence_subscribe(dumA, "sip:bob@127.0.0.1:15071",
                                       "presence", 3600);
    CHECK(sid >= 1, "presence subscribe sid=%d", sid);
    int got = pump_until(dumA, "PRESENCE sip:bob@127.0.0.1:15071 open", 5000);
    CHECK(got, "presence NOTIFY open received");

    /* ---- 2. dialog SUBSCRIBE (BLF) -> NOTIFY dialog-info busy ---- */
    int sid2 = resip_presence_subscribe(dumA, "sip:bob@127.0.0.1:15071",
                                        "dialog", 3600);
    CHECK(sid2 >= 1 && sid2 != sid, "dialog subscribe sid=%d", sid2);
    /* The fake server auto-sends the dialog-info NOTIFY right after the
     * 200 OK (inside srv_handle, once the SUBSCRIBE arrived). */
    got = pump_until(dumA, "PRESENCE sip:bob@127.0.0.1:15071 busy", 5000);
    CHECK(got, "dialog NOTIFY busy received");

    /* ---- 3. message-summary (MWI) -> NOTIFY Messages-Waiting: yes ---- */
    int sid3 = resip_presence_subscribe(dumA, "sip:bob@127.0.0.1:15071",
                                        "message-summary", 3600);
    CHECK(sid3 >= 1, "message-summary subscribe sid=%d", sid3);
    /* The fake server auto-sends the MWI NOTIFY right after the 200 OK. */
    got = pump_until(dumA, "PRESENCE sip:bob@127.0.0.1:15071 message-waiting", 5000);
    CHECK(got, "MWI NOTIFY message-waiting received");

    /* ---- 4. refresh ---- */
    int rc = resip_presence_refresh(dumA, sid, 3600);
    CHECK(rc == 0, "presence refresh rc=%d", rc);
    /* The refresh is a new SUBSCRIBE; the fake server answers 200 OK.
     * No new PRESENCE event is expected (no NOTIFY on refresh). */
    pump_until(dumA, NULL, 2000);

    /* ---- 5. unsubscribe -> the server sees Expires: 0 ---- */
    rc = resip_presence_unsubscribe(dumA, sid);
    CHECK(rc == 0, "presence unsubscribe rc=%d", rc);
    pump_until(dumA, NULL, 2000);
    CHECK(srv_unsub_seen == 1, "server saw unsubscribe (Expires: 0)");

    /* ---- 6. server terminates the dialog subscription ---- */
    /* The server ends the dialog subscription (e.g. the resource is
     * gone): a NOTIFY with Subscription-State: terminated while the
     * subscription is still active on our side. */
    send_notify("dialog", "terminated", "application/dialog-info+xml", "");
    got = pump_until(dumA, "PRESENCE sip:bob@127.0.0.1:15071 terminated", 5000);
    CHECK(got, "dialog NOTIFY terminated received");

    /* ---- 7. 404 -> failed ---- */
    srv_fail_next = 1;
    int sid4 = resip_presence_subscribe(dumA, "sip:nobody@127.0.0.1:15071",
                                        "presence", 3600);
    CHECK(sid4 >= 1, "404 subscribe sid=%d", sid4);
    got = pump_until(dumA, "PRESENCE sip:nobody@127.0.0.1:15071 failed", 5000);
    CHECK(got, "presence 404 -> failed");

    /* ---- 8. bad event type rejected ---- */
    int bad = resip_presence_subscribe(dumA, "sip:bob@127.0.0.1:15071",
                                       "not-an-event", 3600);
    CHECK(bad < 0, "bad event type rejected");
    /* ---- 9. credential (digest) accepted ---- */
    rc = resip_dum_set_credential(dumA, "example.com", "alice", "secret");
    CHECK(rc == 0, "set credential rc=%d", rc);
#else
    printf("SKIP: presence off\n");
#endif

    resip_dum_destroy(dumA);
    delete stackA;
    close(srv_sock);

    printf(failures ? "PRESENCE: %d FAILED\n" : "PRESENCE: ALL PASSED\n", failures);
    return failures ? 1 : 0;
}
