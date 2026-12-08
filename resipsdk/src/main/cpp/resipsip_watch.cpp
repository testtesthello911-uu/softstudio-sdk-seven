// DUM wrapper + realtime hangup watcher + SIP MESSAGE chat
// MediaStream. See resipsip_watch.h for the honest scope.
#include "resipsip_watch.h"

#include <stdlib.h>
#include <string.h>
#include <cctype>
#include <atomic>
#include <chrono>
#include <map>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#if defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH) || defined(RESIPSIP_WITH_PRESENCE)
#define RESIPSIP_WITH_DUM 1
#endif

#if defined(RESIPSIP_WITH_DUM) || defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH) || defined(RESIPSIP_WITH_PRESENCE)
#include "resip/stack/SipStack.hxx"
#include "resip/dum/ClientSubscription.hxx"
#include "resip/dum/SubscriptionHandler.hxx"
#include "resip/stack/SipMessage.hxx"
#include "resip/stack/Uri.hxx"
#include "resip/stack/NameAddr.hxx"
#include "resip/stack/PlainContents.hxx"
#include "resip/stack/SdpContents.hxx"
#include "resip/dum/DialogUsageManager.hxx"
#include "resip/dum/MasterProfile.hxx"
#include "resip/dum/ClientPagerMessage.hxx"
#include "resip/dum/ServerPagerMessage.hxx"
#include "resip/dum/InviteSessionHandler.hxx"
#include "resip/dum/InviteSession.hxx"
#include "resip/dum/ClientInviteSession.hxx"
#include "resip/dum/ServerInviteSession.hxx"
#include "resip/dum/ClientRegistration.hxx"
#include "resip/dum/PagerMessageHandler.hxx"
#include "resip/dum/Profile.hxx"
#include "resip/dum/ClientAuthManager.hxx"
#include "resip/dum/RegistrationHandler.hxx"
#include "rutil/ParseBuffer.hxx"
#include <set>
#endif

// ---------------------------------------------------------------- utilities
static void push_event(std::mutex& m, std::queue<std::string>& q, const std::string& e)
{
    std::lock_guard<std::mutex> lock(m);
    q.push(e);
}

static char* pop_event(std::mutex& m, std::queue<std::string>& q)
{
    std::lock_guard<std::mutex> lock(m);
    if (q.empty()) return NULL;
    std::string e = q.front();
    q.pop();
    char* out = (char*)malloc(e.size() + 1);
    if (out) memcpy(out, e.c_str(), e.size() + 1);
    return out;
}

extern "C" void resip_event_free(char* e) { free(e); }

#if defined(RESIPSIP_WITH_DUM) || defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH)
// ------------------------------------------------------------------- DUM
struct ResipDum {
    resip::SipStack* stack;  // borrowed
    resip::DialogUsageManager* dum;
    std::shared_ptr<resip::UserProfile> profile;
    std::mutex mutex;
    std::queue<std::string> events;
    // Set by InviteHandler::onTerminated when the PEER ends a dialog
    // (RemoteBye / RemoteCancel / Timeout). The hangup watcher reads
    // this flag — it must NOT drain the DUM event queue itself (an
    // earlier version did, and raced the app's dumPollEvent pump for
    // the "BYE ..." event: whichever consumer ran first won, so a
    // peer BYE could vanish before the watcher ever saw it, and the
    // watcher never emitted CALL_PEER_GONE. The DUM queue now has
    // exactly one consumer: dumPollEvent().)
    std::atomic<bool> peerTerminated{false};

    // Handlers forward into the event queue. onTerminated (BYE/CANCEL)
    // and the pager callbacks do the work; the rest are required stubs.
    // Fake-hunt Phase 2 (F1): the InviteHandler is now also the call
    // layer — it tracks every live InviteSession by Call-ID so the C API
    // below (resip_dum_call / answer / hangup / reject) can drive it,
    // and it emits CALL_* events for the app. Server-side sessions are
    // answered explicitly by the app (dumAnswerCall), EXCEPT a re-INVITE
    // on an already-connected dialog (RFC 4028 session-timer refresh):
    // that is answered here with the offered SDP, so a refresh never
    // needs the app and never kills a live dialog.
    static std::string callIdOf(const resip::SipMessage& msg)
    {
        if (msg.exists(resip::h_CallId))
            return std::string(msg.header(resip::h_CallId).value().c_str());
        return std::string();
    }

    struct InviteHandler : public resip::InviteSessionHandler {
        ResipDum* owner;
        explicit InviteHandler(ResipDum* o) : owner(o) {}
        void onNewSession(resip::ClientInviteSessionHandle h, resip::InviteSession::OfferAnswerType, const resip::SipMessage& msg) override
        {
            // Outgoing call: the dialog exists from here on. Just track
            // the handle — CALL_RINGING/CALL_CONNECTED come from
            // onProvisional/onConnected below.
            std::string cid = callIdOf(msg);
            if (!cid.empty()) owner->clientCalls[cid] = h;
            // A hangup requested before this first response: the call
            // only becomes tracked here, so honour the pending cancel
            // now — end() in UAC_Early sends CANCEL.
            owner->dialledCalls.erase(cid);
            if (owner->cancelPending.count(cid)) {
                owner->cancelPending.erase(cid);
                try { h->end(); } catch (...) {}
            }
        }
        void onNewSession(resip::ServerInviteSessionHandle h, resip::InviteSession::OfferAnswerType, const resip::SipMessage& msg) override
        {
            // Incoming call: track it, ring the peer (180), and tell
            // the app. The app answers with dumAnswerCall() or rejects
            // with dumRejectCall() — nothing is auto-answered here.
            std::string cid = callIdOf(msg);
            if (!cid.empty()) owner->serverCalls[cid] = h;
            try { h->provisional(180); } catch (...) {}
            std::string from = "?";
            try {
                if (msg.exists(resip::h_From))
                    from = msg.header(resip::h_From).uri().getAor().c_str();
            } catch (...) {}
            push_event(owner->mutex, owner->events,
                       "CALL_INCOMING " + cid + " " + from);
        }
        void onFailure(resip::ClientInviteSessionHandle, const resip::SipMessage& msg) override
        {
            std::string cid = callIdOf(msg);
            owner->dialledCalls.erase(cid);
            owner->cancelPending.erase(cid);
            int code = 0;
            try {
                if (msg.isResponse())
                    code = msg.header(resip::h_StatusLine).statusCode();
            } catch (...) {}
            push_event(owner->mutex, owner->events,
                       "CALL_FAILED " + cid + " " + std::to_string(code));
        }
        void onEarlyMedia(resip::ClientInviteSessionHandle, const resip::SipMessage&, const resip::SdpContents&) override {}
        void onProvisional(resip::ClientInviteSessionHandle, const resip::SipMessage& msg) override
        {
            std::string cid = callIdOf(msg);
            int code = 0;
            try {
                if (msg.isResponse())
                    code = msg.header(resip::h_StatusLine).statusCode();
            } catch (...) {}
            push_event(owner->mutex, owner->events,
                       "CALL_RINGING " + cid + " " + std::to_string(code));
        }
        void onConnected(resip::ClientInviteSessionHandle, const resip::SipMessage& msg) override
        {
            std::string cid = callIdOf(msg);
            if (!cid.empty() && owner->connectedCalls.insert(cid).second)
                push_event(owner->mutex, owner->events, "CALL_CONNECTED " + cid);
        }
        void onConnected(resip::InviteSessionHandle, const resip::SipMessage& msg) override
        {
            // Server side of a connected dialog (fires when our 200 OK
            // is ACKed). The insert() dedupes against the client-side
            // overload above, so each call reports once.
            std::string cid = callIdOf(msg);
            if (!cid.empty() && owner->connectedCalls.insert(cid).second)
                push_event(owner->mutex, owner->events, "CALL_CONNECTED " + cid);
        }
        void onTerminated(resip::InviteSessionHandle, resip::InviteSessionHandler::TerminatedReason reason, const resip::SipMessage*) override
        {
            const char* name = "Unknown";
            switch (reason) {
                case resip::InviteSessionHandler::RemoteBye: name = "RemoteBye"; break;
                case resip::InviteSessionHandler::RemoteCancel: name = "RemoteCancel"; break;
                case resip::InviteSessionHandler::Timeout: name = "Timeout"; break;
                case resip::InviteSessionHandler::LocalBye: name = "LocalBye"; break;
                case resip::InviteSessionHandler::LocalCancel: name = "LocalCancel"; break;
                case resip::InviteSessionHandler::Rejected: name = "Rejected"; break;
                case resip::InviteSessionHandler::Replaced: name = "Replaced"; break;
                case resip::InviteSessionHandler::Error: name = "Error"; break;
                default: break;
            }
            push_event(owner->mutex, owner->events, std::string("BYE ") + name);
            // Peer-ended dialogs only (a local hangup/reject must NOT
            // trip the watcher — the app already knows it hung up).
            // The watcher thread polls this flag; see ResipDum.
            if (reason == resip::InviteSessionHandler::RemoteBye ||
                reason == resip::InviteSessionHandler::RemoteCancel ||
                reason == resip::InviteSessionHandler::Timeout)
            {
                owner->peerTerminated.store(true);
            }
        }
        void onForkDestroyed(resip::ClientInviteSessionHandle) override {}
        void onRedirected(resip::ClientInviteSessionHandle, const resip::SipMessage&) override {}
        void onAnswer(resip::InviteSessionHandle, const resip::SipMessage&, const resip::SdpContents&) override {}
        void onOffer(resip::InviteSessionHandle h, const resip::SipMessage& msg, const resip::SdpContents& offer) override
        {
            std::string cid = callIdOf(msg);
            bool connected = false;
            try { connected = h->isConnected(); } catch (...) {}
            if (connected) {
                // Re-INVITE / UPDATE on a live dialog — the RFC 4028
                // session-timer refresh. Answer it here with the offered
                // SDP (echo): the refresh must not wait for the app, or
                // the dialog dies when the peer's refresh timer fires.
                try { h->provideAnswer(offer); } catch (...) {}
                push_event(owner->mutex, owner->events, "CALL_REFRESH " + cid);
            } else {
                // Initial INVITE offer: the app decides. Mark it so
                // dumAnswerCall() knows to provideAnswer (not
                // provideOffer) and wait for the app's answer.
                if (!cid.empty()) owner->callHasOffer.insert(cid);
                push_event(owner->mutex, owner->events, "CALL_OFFER " + cid);
            }
        }
        void onOfferRequired(resip::InviteSessionHandle, const resip::SipMessage& msg) override
        {
            // Offerless INVITE: the app answers with an offer via
            // dumAnswerCall() (provideOffer path).
            push_event(owner->mutex, owner->events,
                       "CALL_OFFER_REQUIRED " + callIdOf(msg));
        }
        // NOTE: InviteSessionHandler has 11 more pure virtuals (offer/
        // info/message/refer). All are no-op stubs here — the watcher only
        // acts on onTerminated (BYE/CANCEL). Without them the class is
        // abstract and `new InviteHandler` does not compile.
        void onOfferRejected(resip::InviteSessionHandle, const resip::SipMessage*) override {}
        void onReadyToSend(resip::InviteSessionHandle h, resip::SipMessage& msg) override
        {
            // Session refresh (RFC 4028, H2): resip sends the refresh
            // as an UPDATE with no SDP when both sides support UPDATE,
            // so the peer's onOffer never fires for it — the refresh is
            // otherwise invisible to the app. DialogUsage::send() calls
            // this for every dialog message, so watch for the refresh
            // here: an outgoing request carrying Session-Expires on a
            // live dialog is a refresh. The initial INVITE never passes
            // through here (it goes via Dum::send), BYE/ACK carry no
            // Session-Expires, and responses are excluded by isRequest()
            // (200 OKs to re-INVITEs do carry Session-Expires, and
            // non-INVITE responses pass through here too) — so this
            // filter has no false positives. A re-INVITE refresh from
            // the peer still reports via onOffer (CALL_REFRESH there);
            // this side reports its own refreshes here.
            try {
                if (msg.isRequest() &&
                    (msg.header(resip::h_CSeq).method() == resip::UPDATE ||
                     msg.header(resip::h_CSeq).method() == resip::INVITE) &&
                    msg.exists(resip::h_SessionExpires)) {
                    push_event(owner->mutex, owner->events,
                               "CALL_REFRESH " + callIdOf(msg));
                }
            } catch (...) {}
            (void)h;
        }
        void onInfo(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onInfoSuccess(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onInfoFailure(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onMessage(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onMessageSuccess(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onMessageFailure(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onRefer(resip::InviteSessionHandle, resip::ServerSubscriptionHandle, const resip::SipMessage&) override {}
        void onReferNoSub(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onReferRejected(resip::InviteSessionHandle, const resip::SipMessage&) override {}
        void onReferAccepted(resip::InviteSessionHandle, resip::ClientSubscriptionHandle, const resip::SipMessage&) override {}
    };

    struct PagerHandler : public resip::ClientPagerMessageHandler,
                          public resip::ServerPagerMessageHandler {
        ResipDum* owner;
        explicit PagerHandler(ResipDum* o) : owner(o) {}
        void onSuccess(resip::ClientPagerMessageHandle, const resip::SipMessage&) override
        {
            push_event(owner->mutex, owner->events, "PAGER_SENT_OK");
        }
        void onFailure(resip::ClientPagerMessageHandle, const resip::SipMessage&, std::unique_ptr<resip::Contents>) override
        {
            push_event(owner->mutex, owner->events, "PAGER_SENT_FAIL");
        }
        void onMessageArrived(resip::ServerPagerMessageHandle handle, const resip::SipMessage& msg) override
        {
            // The DUM does NOT auto-answer a MESSAGE: the app must accept
            // it, otherwise the sender's transaction never completes (no
            // 200 OK, no PAGER_SENT_OK on the sender, "Client
            // TransactionStates remaining" at shutdown). acceptCommand()
            // posts the 200 OK to the DUM thread.
            handle->acceptCommand();
            try {
                std::string from = "?";
                // NOTE: NameAddr has no no-arg exists() — the header
                // check lives on the message (SipMessage::exists).
                if (msg.exists(resip::h_From)) {
                    from = msg.header(resip::h_From).uri().getAor().c_str();
                }
                std::string text;
                if (msg.getContents()) {
                    resip::Data d;
                    resip::DataStream strm(d);
                    msg.getContents()->encode(strm);
                    strm.flush();
                    text.assign(d.c_str(), d.size());
                }
                push_event(owner->mutex, owner->events, "PAGER_MESSAGE " + from + ": " + text);
            } catch (...) {
                push_event(owner->mutex, owner->events, "PAGER_MESSAGE ?: (unparsable)");
            }
        }
    };

    // Registration (fake-hunt Phase 2, F1): ClientRegistrationHandler
    // turns REGISTER outcomes into DUM events. Digest 401/407 answers
    // need a ClientAuthManager on the DUM (set in resip_dum_new) plus
    // the credential from resip_dum_set_credential().
    struct RegHandler : public resip::ClientRegistrationHandler {
        ResipDum* owner;
        explicit RegHandler(ResipDum* o) : owner(o) {}
        void onSuccess(resip::ClientRegistrationHandle, const resip::SipMessage&) override
        {
            push_event(owner->mutex, owner->events, "REGISTER_OK");
        }
        void onRemoved(resip::ClientRegistrationHandle, const resip::SipMessage&) override
        {
            push_event(owner->mutex, owner->events, "REGISTER_REMOVED");
        }
        int onRequestRetry(resip::ClientRegistrationHandle, int retrySeconds, const resip::SipMessage&) override
        {
            return retrySeconds;  // honour the server's suggested delay
        }
        void onFailure(resip::ClientRegistrationHandle, const resip::SipMessage& msg) override
        {
            int code = 0;
            try {
                if (msg.isResponse())
                    code = msg.header(resip::h_StatusLine).statusCode();
            } catch (...) {}
            push_event(owner->mutex, owner->events,
                       "REGISTER_FAIL " + std::to_string(code));
        }
    };

#ifdef RESIPSIP_WITH_PRESENCE
    // One active subscription. The sid is ours (1, 2, ...); the handle
    // arrives in onNewSubscription (a 200/SUBSCRIBE or the first NOTIFY,
    // whichever comes first) and is matched to the sid by the SUBSCRIBE's
    // Call-ID, which we capture in resip_presence_subscribe.
    struct Sub {
        int sid = 0;
        std::string target;
        std::string event;   // "presence" | "dialog" | "message-summary"
        std::string callId;
        resip::ClientSubscriptionHandle handle;
        bool hasHandle = false;
    };
    std::map<int, Sub> subs;              // sid -> Sub
    std::map<std::string, int> subsByCallId;  // Call-ID -> sid
    int nextSid = 1;

    struct PresenceHandler : public resip::ClientSubscriptionHandler {
        ResipDum* owner;
        explicit PresenceHandler(ResipDum* o) : owner(o) {}

        int sidFor(const resip::SipMessage& msg)
        {
            if (!msg.exists(resip::h_CallId)) return -1;
            std::string cid = msg.header(resip::h_CallId).value().c_str();
            auto it = owner->subsByCallId.find(cid);
            return it == owner->subsByCallId.end() ? -1 : it->second;
        }
        std::string targetFor(int sid)
        {
            auto it = owner->subs.find(sid);
            return it == owner->subs.end() ? std::string("?") : it->second.target;
        }
        std::string eventFor(int sid)
        {
            auto it = owner->subs.find(sid);
            return it == owner->subs.end() ? std::string("") : it->second.event;
        }
        // Parse a NOTIFY body into a state for the event type. The body
        // is read with getBodyData() (NOT encode() — encode() writes the
        // body out, it does not return it). Search is case-insensitive.
        std::string parseState(const resip::SipMessage& msg,
                               const std::string& event)
        {
            std::string body;
            if (msg.getContents())
            {
                resip::Data d = msg.getContents()->getBodyData();
                body.assign(d.c_str(), d.size());
            }
            std::string low = body;
            for (auto& c : low) c = (char)tolower((unsigned char)c);
            if (event == "presence")
            {
                if (low.find("<basic>open") != std::string::npos) return "open";
                if (low.find("<basic>closed") != std::string::npos) return "closed";
                return "active";
            }
            if (event == "dialog")
            {
                if (low.find("<state>confirmed") != std::string::npos) return "busy";
                if (low.find("<state>trying") != std::string::npos) return "ringing";
                if (low.find("<state>terminated") != std::string::npos) return "idle";
                return "active";
            }
            if (event == "message-summary")
            {
                if (low.find("messages-waiting: yes") != std::string::npos)
                    return "message-waiting";
                if (low.find("messages-waiting: no") != std::string::npos)
                    return "no-message";
                return "active";
            }
            return "active";
        }
        void onNewSubscription(resip::ClientSubscriptionHandle h,
                               const resip::SipMessage& notify) override
        {
            // 200/SUBSCRIBE or first NOTIFY — whichever arrives first.
            // Just store the handle; the NOTIFY drives the state.
            int sid = sidFor(notify);
            if (sid < 0) return;
            auto it = owner->subs.find(sid);
            if (it != owner->subs.end())
            {
                it->second.handle = h;
                it->second.hasHandle = true;
            }
        }
        void onUpdatePending(resip::ClientSubscriptionHandle h,
                             const resip::SipMessage& notify,
                             bool /*outOfOrder*/) override
        {
            // The DUM contract: accept or reject every onUpdate*.
            h->acceptUpdate();
            int sid = sidFor(notify);
            if (sid < 0) return;
            push_event(owner->mutex, owner->events,
                       "PRESENCE " + targetFor(sid) + " pending");
        }
        void onUpdateActive(resip::ClientSubscriptionHandle h,
                            const resip::SipMessage& notify,
                            bool /*outOfOrder*/) override
        {
            h->acceptUpdate();
            int sid = sidFor(notify);
            if (sid < 0) return;
            std::string st = parseState(notify, eventFor(sid));
            push_event(owner->mutex, owner->events,
                       "PRESENCE " + targetFor(sid) + " " + st);
        }
        void onUpdateExtension(resip::ClientSubscriptionHandle h,
                               const resip::SipMessage&,
                               bool /*outOfOrder*/) override
        {
            h->acceptUpdate();  // unknown Subscription-State value
        }
        int onRequestRetry(resip::ClientSubscriptionHandle,
                           int retrySeconds,
                           const resip::SipMessage&) override
        {
            return retrySeconds;  // honour the server's suggested delay
        }
        void onTerminated(resip::ClientSubscriptionHandle,
                          const resip::SipMessage* msg) override
        {
            // Ended by a NOTIFY (Subscription-State: terminated) or by a
            // failure response to the SUBSCRIBE (e.g. 404 -> "failed").
            // Subscription-State: terminated wins over the body.
            std::string state = "terminated";
            int sid = -1;
            if (msg)
            {
                sid = sidFor(*msg);
                if (msg->isResponse())
                {
                    int code = msg->header(resip::h_StatusLine).statusCode();
                    if (code >= 300) state = "failed";
                }
            }
            if (sid < 0) return;
            push_event(owner->mutex, owner->events,
                       "PRESENCE " + targetFor(sid) + " " + state);
            auto it = owner->subs.find(sid);
            if (it != owner->subs.end())
            {
                owner->subsByCallId.erase(it->second.callId);
                owner->subs.erase(it);
            }
        }
    };
#endif  // RESIPSIP_WITH_PRESENCE

    InviteHandler* inviteHandler;
    PagerHandler* pagerHandler;
    RegHandler* regHandler = nullptr;
    // Live calls by Call-ID (F1 call layer) + the set of dialogs that
    // already reported CALL_CONNECTED (dedupes the two onConnected
    // overloads) + server calls that arrived with an offer (so
    // dumAnswerCall knows provideAnswer vs provideOffer).
    std::map<std::string, resip::ClientInviteSessionHandle> clientCalls;
    std::map<std::string, resip::ServerInviteSessionHandle> serverCalls;
    std::set<std::string> connectedCalls;
    // Outgoing calls whose first response has not arrived yet:
    // ClientInviteSessionHandler::onNewSession fires only on the first
    // 1xx/2xx (ClientInviteSession::dispatchStart), so before that the
    // call is untracked. dum_call records the Call-ID in dialledCalls;
    // a hangup before any response records a pending cancel in
    // cancelPending, honoured in onNewSession (end() there sends CANCEL
    // — resip explicitly allows end() in onNewSession: dispatchStart
    // checks isTerminated() right after it).
    std::set<std::string> dialledCalls;
    std::set<std::string> cancelPending;
    std::set<std::string> callHasOffer;
    std::string lastRegAor;  // AoR of the last REGISTER (for unregister)
#ifdef RESIPSIP_WITH_PRESENCE
    PresenceHandler* presenceHandler = nullptr;
#endif
};

extern "C" void* resip_dum_new(void* stack_handle, int session_secs)
{
    resip::SipStack* stack = reinterpret_cast<resip::SipStack*>(stack_handle);
    if (!stack) return NULL;
    try {
        ResipDum* d = new ResipDum();
        d->stack = stack;
        // NOTE: DUM REQUIRES a master profile. Without setMasterProfile(),
        // validateRequestURI() dereferences a null mMasterProfile the
        // moment any request arrives (e.g. B receiving A's MESSAGE) —
        // SIGSEGV, exit 139. MasterProfile IS a UserProfile, so it
        // doubles as the pager profile for makePagerMessage().
        std::shared_ptr<resip::MasterProfile> master =
            std::make_shared<resip::MasterProfile>();
        if (session_secs > 0) {
            master->setDefaultSessionTime((uint32_t)session_secs);
        }
#ifdef RESIPSIP_WITH_CHAT
        master->addSupportedMethod(resip::MESSAGE);
        master->addSupportedMimeType(resip::MESSAGE, resip::Mime("text", "plain"));
#endif
#ifdef RESIPSIP_WITH_PRESENCE
        // SUBSCRIBE/NOTIFY (RFC 3265) + the three NOTIFY body types.
        master->addSupportedMethod(resip::SUBSCRIBE);
        master->addSupportedMethod(resip::NOTIFY);
        master->addSupportedMimeType(resip::NOTIFY,
                                     resip::Mime("application", "pidf+xml"));
        master->addSupportedMimeType(resip::NOTIFY,
                                     resip::Mime("application", "dialog-info+xml"));
        master->addSupportedMimeType(resip::NOTIFY,
                                     resip::Mime("application", "simple-message-summary"));
#endif
        // Session timers (RFC 4028, H2): resip only runs its
        // session-timer machinery when the master profile advertises
        // the "timer" option tag — InviteSession gates
        // handleSessionTimerRequest/Response on
        // getMasterProfile()->getSupportedOptionTags().find(
        // SessionTimerToken), and the peer learns it from our Supported
        // header. Without this line no re-INVITE refresh is ever sent,
        // however large the session time is (CI run 46340806525:
        // CALL_REFRESH never seen in 60 s). Same call resip's own test
        // UserAgents make (DialogInfoSubClient, basicClientUserAgent).
        master->addSupportedOptionTag(resip::Token(resip::Symbols::Timer));
        d->profile = master;
        d->dum = new resip::DialogUsageManager(*stack);
        d->dum->setMasterProfile(master);
        d->inviteHandler = new ResipDum::InviteHandler(d);
        d->pagerHandler = new ResipDum::PagerHandler(d);
        d->regHandler = new ResipDum::RegHandler(d);
        d->dum->setInviteSessionHandler(d->inviteHandler);
        d->dum->setClientPagerMessageHandler(d->pagerHandler);
        d->dum->setServerPagerMessageHandler(d->pagerHandler);
        d->dum->setClientRegistrationHandler(d->regHandler);
        // Digest auth (F1): without a ClientAuthManager the DUM never
        // answers a 401/407, however many credentials
        // resip_dum_set_credential() installs on the profile. The
        // manager below makes REGISTER / SUBSCRIBE / INVITE challenges
        // work with that credential.
        d->dum->setClientAuthManager(
            std::make_unique<resip::ClientAuthManager>());
#ifdef RESIPSIP_WITH_PRESENCE
        d->presenceHandler = new ResipDum::PresenceHandler(d);
        d->dum->addClientSubscriptionHandler("presence", d->presenceHandler);
        d->dum->addClientSubscriptionHandler("dialog", d->presenceHandler);
        d->dum->addClientSubscriptionHandler("message-summary", d->presenceHandler);
#endif
        return d;
    } catch (...) {
        return NULL;
    }
}

extern "C" void resip_dum_destroy(void* h)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d) return;
    delete d->dum;
    delete d->inviteHandler;
    delete d->pagerHandler;
    delete d->regHandler;
#ifdef RESIPSIP_WITH_PRESENCE
    delete d->presenceHandler;
#endif
    delete d;
}

extern "C" int resip_dum_process(void* h)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d) return -1;
    try {
        d->stack->process(0);
        d->dum->process();
        return 0;
    } catch (...) {
        return -1;
    }
}

#ifdef RESIPSIP_WITH_CHAT
extern "C" int resip_dum_pager_send(void* h, const char* to_uri, const char* from_uri, const char* text)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !to_uri || !text) return -1;
    try {
        // NOTE: braces, not parens — `NameAddr target(Data(to_uri))`
        // is the most-vexing parse (a function declaration), and then
        // makePagerMessage() below fails to compile.
        resip::NameAddr target{resip::Data(to_uri)};
        // Fake-hunt H4: the fromUri arg used to be silently ignored
        // (From came from the UserProfile). It is real now: an explicit
        // From sets the profile default From, which makePagerMessage()
        // uses for this and every later request.
        if (from_uri && *from_uri) {
            resip::NameAddr fromAddr{resip::Data(from_uri)};
            d->profile->setDefaultFrom(fromAddr);
        }
        resip::ClientPagerMessageHandle handle = d->dum->makePagerMessage(target, d->profile);
        if (!handle.isValid()) return -2;
        handle->page(std::unique_ptr<resip::Contents>(
            new resip::PlainContents(resip::Data(text))));
        return 0;
    } catch (...) {
        return -1;
    }
}
#endif  // RESIPSIP_WITH_CHAT

// ------------------------------------------------------------------- Call
// Fake-hunt Phase 2 (F1): REGISTER + INVITE send/answer/hangup/reject
// on the DUM InviteSessionHandler above. Call identity is the SIP
// Call-ID string; dumCall returns it so the app can answer/hang up
// that exact dialog. Events on the DUM queue:
//   "REGISTER_OK" / "REGISTER_FAIL <code>" / "REGISTER_REMOVED"
//   "CALL_INCOMING <call-id> <from>" / "CALL_OFFER <call-id>" /
//   "CALL_OFFER_REQUIRED <call-id>" / "CALL_RINGING <call-id> <code>" /
//   "CALL_CONNECTED <call-id>" / "CALL_FAILED <call-id> <code>" /
//   "CALL_REFRESH <call-id>" (session-timer re-INVITE answered)
//   "BYE <reason>" (peer hangup/cancel/timeout — the watcher turns it
//   into CALL_PEER_GONE then CALL_CLOSED).
static bool parse_sdp_text(const char* text, resip::SdpContents& out)
{
    if (!text || !*text) return false;
    try {
        resip::Data raw(text);
        resip::ParseBuffer pb(raw);
        out.parse(pb);
        return true;
    } catch (...) {
        return false;
    }
}

extern "C" int resip_dum_register(void* h, const char* aor, int expires_secs)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !aor || !*aor) return -1;
    try {
        resip::NameAddr target{resip::Data(aor)};
        // The REGISTER's From/Contact identity — and the From of every
        // later MESSAGE / INVITE from this DUM — is the profile default
        // From, so set it from the AoR being registered.
        d->profile->setDefaultFrom(target);
        std::shared_ptr<resip::SipMessage> msg =
            d->dum->makeRegistration(target, d->profile,
                                     (uint32_t)(expires_secs > 0 ? expires_secs : 0));
        if (!msg) return -1;
        d->lastRegAor = aor;
        d->dum->send(msg);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_dum_unregister(void* h)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || d->lastRegAor.empty()) return -1;
    // Expires: 0 removes the binding (REGISTER_FAIL/REGISTER_REMOVED
    // still arrive on the event queue).
    return resip_dum_register(h, d->lastRegAor.c_str(), 0);
}

extern "C" int resip_dum_set_from(void* h, const char* from_uri)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !from_uri || !*from_uri) return -1;
    try {
        resip::NameAddr fromAddr{resip::Data(from_uri)};
        d->profile->setDefaultFrom(fromAddr);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_dum_call(void* h, const char* to_uri,
                              const char* from_uri, const char* sdp_text,
                              char* call_id_out, int call_id_cap)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !to_uri || !*to_uri || !sdp_text) return -1;
    try {
        if (from_uri && *from_uri) {
            resip::NameAddr fromAddr{resip::Data(from_uri)};
            d->profile->setDefaultFrom(fromAddr);
        }
        resip::SdpContents offer;
        if (!parse_sdp_text(sdp_text, offer)) return -1;
        resip::NameAddr target{resip::Data(to_uri)};
        std::shared_ptr<resip::SipMessage> msg =
            d->dum->makeInviteSession(target, d->profile, &offer);
        if (!msg) return -1;
        std::string cid;
        if (msg->exists(resip::h_CallId))
            cid = msg->header(resip::h_CallId).value().c_str();
        if (call_id_out && call_id_cap > 0) {
            size_t n = cid.size() < (size_t)(call_id_cap - 1)
                           ? cid.size() : (size_t)(call_id_cap - 1);
            memcpy(call_id_out, cid.c_str(), n);
            call_id_out[n] = '\0';
        }
        d->dum->send(msg);
        // Track the outgoing call before its first response arrives:
        // onNewSession (client) only fires on the first 1xx/2xx, so a
        // hangup before that needs this record (see cancelPending).
        if (!cid.empty()) d->dialledCalls.insert(cid);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_dum_answer_call(void* h, const char* call_id,
                                     const char* sdp_text)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !call_id || !*call_id || !sdp_text) return -1;
    auto it = d->serverCalls.find(call_id);
    if (it == d->serverCalls.end()) return -2;  // no such incoming call
    resip::SdpContents answer;
    if (!parse_sdp_text(sdp_text, answer)) return -1;
    try {
        if (d->callHasOffer.count(call_id)) {
            it->second->provideAnswer(answer);
        } else {
            it->second->provideOffer(answer);  // offerless INVITE
        }
        it->second->accept(200);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_dum_hangup_call(void* h, const char* call_id)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !call_id || !*call_id) return -1;
    try {
        auto cit = d->clientCalls.find(call_id);
        if (cit != d->clientCalls.end()) {
            cit->second->end();
            d->clientCalls.erase(cit);
            d->connectedCalls.erase(call_id);
            return 0;
        }
        auto sit = d->serverCalls.find(call_id);
        if (sit != d->serverCalls.end()) {
            sit->second->end();
            d->serverCalls.erase(sit);
            d->callHasOffer.erase(call_id);
            d->connectedCalls.erase(call_id);
            return 0;
        }
        // No handle yet: the first response has not arrived, so
        // onNewSession (client) has not fired and the call is only in
        // dialledCalls. Accept the hangup — the CANCEL goes out from
        // onNewSession when the response arrives (see cancelPending).
        if (d->dialledCalls.count(call_id)) {
            d->cancelPending.insert(call_id);
            return 0;
        }
        return -2;  // no such call
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_dum_reject_call(void* h, const char* call_id, int code)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !call_id || !*call_id) return -1;
    auto it = d->serverCalls.find(call_id);
    if (it == d->serverCalls.end()) return -2;  // no such incoming call
    try {
        it->second->reject(code > 0 ? code : 486);
        d->serverCalls.erase(it);
        d->callHasOffer.erase(call_id);
        return 0;
    } catch (...) {
        return -1;
    }
}

// H3: apply a session time (seconds) to the DUM profile. Dialogs
// created after this get the new Session-Expires; the stack's RFC 4028
// timer then sends the re-INVITE refresh at half the EFFECTIVE
// interval, which is max(90, session_secs) — resip clamps to Min-SE
// 90 s, so 20 behaves like 90 (refresh ~45 s).
extern "C" int resip_dum_set_session_time(void* h, int session_secs)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || session_secs <= 0) return -1;
    try {
        d->profile->setDefaultSessionTime((uint32_t)session_secs);
        return 0;
    } catch (...) {
        return -1;
    }
}

// ---------------------------------------------------------------- Presence
#ifdef RESIPSIP_WITH_PRESENCE
extern "C" int resip_presence_subscribe(void* h, const char* target_uri,
                                        const char* event_type, int expires_secs)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !target_uri || !event_type) return -1;
    std::string event(event_type);
    if (event != "presence" && event != "dialog" &&
        event != "message-summary")
        return -1;
    if (expires_secs <= 0) expires_secs = 3600;
    try {
        resip::NameAddr target{resip::Data(target_uri)};
        std::shared_ptr<resip::SipMessage> msg = d->dum->makeSubscription(
            target, d->profile, resip::Data(event_type),
            (uint32_t)expires_secs);
        if (!msg) return -1;
        // Capture the SUBSCRIBE's Call-ID: onNewSubscription matches the
        // handle to the sid by it.
        std::string callId;
        if (msg->exists(resip::h_CallId))
            callId = msg->header(resip::h_CallId).value().c_str();
        int sid = d->nextSid++;
        ResipDum::Sub sub;
        sub.sid = sid;
        sub.target = target_uri;
        sub.event = event;
        sub.callId = callId;
        sub.hasHandle = false;
        d->subs[sid] = sub;
        if (!callId.empty()) d->subsByCallId[callId] = sid;
        d->dum->send(msg);
        return sid;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_presence_refresh(void* h, int sid, int expires_secs)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d) return -1;
    auto it = d->subs.find(sid);
    if (it == d->subs.end() || !it->second.hasHandle) return -1;
    try {
        it->second.handle->requestRefresh(
            expires_secs > 0 ? (uint32_t)expires_secs : 0);
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" int resip_presence_unsubscribe(void* h, int sid)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d) return -1;
    auto it = d->subs.find(sid);
    if (it == d->subs.end()) return -1;
    try {
        if (it->second.hasHandle) it->second.handle->end();
        d->subsByCallId.erase(it->second.callId);
        d->subs.erase(it);
        return 0;
    } catch (...) {
        return -1;
    }
}
#endif  // RESIPSIP_WITH_PRESENCE

extern "C" int resip_dum_set_credential(void* h, const char* realm,
                                        const char* user, const char* password)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d || !realm || !user || !password) return -1;
    try {
        // Digest 401/407 on SUBSCRIBE (and any other DUM request) is
        // then answered automatically by the stack.
        d->profile->setDigestCredential(resip::Data(realm), resip::Data(user),
                                        resip::Data(password));
        return 0;
    } catch (...) {
        return -1;
    }
}

extern "C" char* resip_dum_poll_event(void* h)
{
    ResipDum* d = reinterpret_cast<ResipDum*>(h);
    if (!d) return NULL;
    return pop_event(d->mutex, d->events);
}

// ---------------------------------------------------------------- Watcher
struct ResipWatch {
    ResipDum* dum;  // borrowed, may be NULL (silence-probe-only test)
    std::thread thread;
    std::atomic<bool> running{false};
    std::atomic<bool> stopped{false};
    int refresh_ms = 20000;
    int quiet_ms = 3500;
    int ack_ms = 9000;  // accepted; enforced by the stack session timer
    std::atomic<long long> last_rtp_ms{0};  // 0 = no RTP yet
    long long start_ms{0};  // watcher start: silence clock when no RTP yet
    std::mutex mutex;
    std::queue<std::string> out;
    bool peer_gone_sent = false;
#ifdef RESIPSIP_WITH_RTP_TIMEOUT
    // Runtime gate for the silence probe (default ON). When OFF, the
    // watcher reports BYE/CANCEL/timeout only, never silence.
    std::atomic<bool> rtpTimeoutOn{true};
#endif

    static long long now_ms()
    {
        return std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
    }

    void emit(const std::string& e) { push_event(mutex, out, e); }

    void run()
    {
        while (running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(250));
            if (!running) break;
            // (1) Peer-ended dialog: InviteHandler::onTerminated set
            // the peerTerminated flag (RemoteBye / RemoteCancel /
            // Timeout). The watcher reads the flag — it never drains
            // the DUM event queue, so it cannot race the app's
            // dumPollEvent() pump for the "BYE ..." event.
            if (dum && dum->peerTerminated.load()) {
                emit("CALL_PEER_GONE");
                emit("CALL_CLOSED");
                peer_gone_sent = true;
                running = false;
                break;
            }
            // (2) Silence probe: no RTP for quiet_ms. No RTP at all since
            // the watcher started counts as silence too (peer gone before
            // media started) — the clock starts at watcher start, not at
            // the first packet. v6.4 design: a frozen RX counter is silence.
            // The probe ALWAYS runs (core watcher function). The
            // RESIPSIP_WITH_RTP_TIMEOUT feature only adds the runtime
            // gate (resip_watch_set_rtp_timeout): when the feature is ON
            // and the flag is off, the probe is skipped; when the feature
            // is OFF, there is no flag and the probe always runs. (An
            // earlier draft #ifdef'd the whole probe out when the feature
            // was off — that broke the watcher's silence detection in the
            // OFF build, caught by the OFF CI watch test.)
#ifdef RESIPSIP_WITH_RTP_TIMEOUT
            if (rtpTimeoutOn.load()) {
#endif
                long long last = last_rtp_ms.load();
                long long base = (last != 0) ? last : start_ms;
                if (base != 0 && (now_ms() - base) > quiet_ms) {
                    emit("CALL_PEER_GONE");
                    emit("CALL_CLOSED");
                    peer_gone_sent = true;
                    running = false;
                    break;
                }
#ifdef RESIPSIP_WITH_RTP_TIMEOUT
            }
#endif
        }
        stopped = true;
    }
};

extern "C" void* resip_watch_new(void* dum_handle)
{
    try {
        ResipWatch* w = new ResipWatch();
        w->dum = reinterpret_cast<ResipDum*>(dum_handle);
        return w;
    } catch (...) {
        return NULL;
    }
}

extern "C" void resip_watch_start(void* h, int refresh_ms, int quiet_ms, int ack_ms)
{
    ResipWatch* w = reinterpret_cast<ResipWatch*>(h);
    if (!w || w->running) return;
    if (refresh_ms > 0) w->refresh_ms = refresh_ms;
    if (quiet_ms > 0) w->quiet_ms = quiet_ms;
    if (ack_ms > 0) w->ack_ms = ack_ms;
    // H3: refreshMs is a real parameter now, not a stored-only one.
    // It sets the DUM profile's default Session-Expires (seconds):
    // dialogs created after this refresh at half the EFFECTIVE
    // interval, max(90, refresh_ms/1000) — resip clamps to Min-SE 90 s,
    // so the 20000 ms default refreshes at ~45 s, not ~10 s. A peer
    // that does not answer the refresh loses the dialog. (The watcher
    // itself still sends no re-INVITEs — the stack does.)
    if (w->dum && refresh_ms > 0)
        resip_dum_set_session_time(w->dum, refresh_ms / 1000);
    // Clear any stale peer-terminated flag from a previous call on
    // this DUM, or the watcher would fire at once on start.
    if (w->dum) w->dum->peerTerminated.store(false);
    // Set before spawning the thread (happens-before the thread's reads).
    w->start_ms = ResipWatch::now_ms();
    w->running = true;
    w->stopped = false;
    w->thread = std::thread([w]() { w->run(); });
}

extern "C" void resip_watch_rtp_seen(void* h)
{
    ResipWatch* w = reinterpret_cast<ResipWatch*>(h);
    if (!w) return;
    w->last_rtp_ms.store(ResipWatch::now_ms());
}

#ifdef RESIPSIP_WITH_RTP_TIMEOUT
// Runtime gate for the silence probe. Only compiled when the feature
// is built — the JNI and the host test only call it under the same
// #ifdef, so when the feature is off this symbol is absent (the
// verify script's forbid check relies on that).
extern "C" void resip_watch_set_rtp_timeout(void* h, int on)
{
    ResipWatch* w = reinterpret_cast<ResipWatch*>(h);
    if (!w) return;
    w->rtpTimeoutOn.store(on != 0);
}
#endif  // RESIPSIP_WITH_RTP_TIMEOUT

extern "C" char* resip_watch_poll(void* h)
{
    ResipWatch* w = reinterpret_cast<ResipWatch*>(h);
    if (!w) return NULL;
    return pop_event(w->mutex, w->out);
}

extern "C" void resip_watch_destroy(void* h)
{
    ResipWatch* w = reinterpret_cast<ResipWatch*>(h);
    if (!w) return;
    w->running = false;
    if (w->thread.joinable()) w->thread.join();
    delete w;
}
#endif  // RESIPSIP_WITH_DUM || CHAT || HANGUP_WATCH

