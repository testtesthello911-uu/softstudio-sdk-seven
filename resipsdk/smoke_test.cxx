// Host smoke test for the reSIProcate AAR build.
// Builds the same checks the Android app runs, against the host-built
// static libraries (rutil + resip + dum + resipmedia [+ reflow + reTurn
// client + srtp2 when REFLOW is on]):
//   1. resip::SipStack create/destroy
//   2. SIP URI parse (resip::Uri)
//   3. Full INVITE build (Helper::makeRequest + Opus SDP body) + serialise
//   4. SDP offer build (audio + Opus) via SdpContents::Session
//   5. reflow FlowManager create/destroy (ICE/STUN/TURN client; only when
//      built with -DRESIP_WITH_REFLOW=1)
// Prints PASS/FAIL per check and "ALL PASSED" only when every check
// passed; exits non-zero otherwise (the CI job fails the build on it).
#include <iostream>
#include <memory>
#include <string>

#include "rutil/Data.hxx"
#include "rutil/DataStream.hxx"
#include "rutil/Log.hxx"
#include "resip/stack/SipStack.hxx"
#include "resip/stack/SipMessage.hxx"
#include "resip/stack/Helper.hxx"
#include "resip/stack/Uri.hxx"
#include "resip/stack/NameAddr.hxx"
#include "resip/stack/SdpContents.hxx"
#include "version.h"
#ifdef RESIP_WITH_REFLOW
#include "reflow/FlowManager.hxx"
#endif

static int failures = 0;
#define CHECK(name, cond) do { \
    std::cout << ((cond) ? "PASS " : "FAIL ") << name << std::endl; \
    if (!(cond)) ++failures; \
} while (0)

static bool contains(const std::string& s, const char* needle)
{
    return s.find(needle) != std::string::npos;
}

int main()
{
    resip::Log::initialize(resip::Log::Cerr, resip::Log::Warning, "resip-smoke");
    std::cout << "reSIProcate " << RESIPROCATE_VERSION_MAJOR << "."
              << RESIPROCATE_VERSION_MINOR << "."
              << RESIPROCATE_VERSION_PATCH << " smoke test" << std::endl;

    // 1. SipStack create/destroy
    bool stackOk = false;
    try
    {
        resip::SipStack* stack = new resip::SipStack();
        stackOk = (stack != nullptr);
        delete stack;
    }
    catch (...)
    {
        stackOk = false;
    }
    CHECK("stackNew", stackOk);

    // 2. SIP URI parse
    bool uriOk = false;
    try
    {
        resip::Uri uri(resip::Data("sip:alice@example.com"));
        uriOk = (uri.host() == "example.com" && uri.user() == "alice");
    }
    catch (...)
    {
        uriOk = false;
    }
    CHECK("uriParse", uriOk);

    // 3. Full INVITE build (Opus SDP) + serialise
    bool inviteOk = false;
    std::string inviteText;
    try
    {
        resip::NameAddr target(resip::Data("sip:bob@example.com"));
        resip::NameAddr from(resip::Data("sip:alice@example.com"));
        resip::NameAddr contact(resip::Data("sip:alice@example.com"));
        std::unique_ptr<resip::SipMessage> msg(
            resip::Helper::makeRequest(target, from, contact, resip::INVITE));
        if (msg)
        {
            resip::SdpContents sdp;
            resip::SdpContents::Session::Medium medium(
                resip::Data("audio"), 10000, 1, resip::Data("RTP/AVP"));
            medium.addCodec(resip::SdpContents::Session::Codec(
                resip::Data("opus"), 111, 48000));
            sdp.session().addMedium(medium);
            msg->setContents(std::unique_ptr<resip::Contents>(
                new resip::SdpContents(sdp)));
            resip::Data encoded(4096, resip::Data::Preallocate);
            resip::DataStream strm(encoded);
            msg->encode(strm);
            strm.flush();
            inviteText.assign(encoded.c_str(), encoded.size());
            inviteOk = contains(inviteText, "INVITE sip:bob@example.com")
                    && contains(inviteText, "opus");
        }
    }
    catch (...)
    {
        inviteOk = false;
    }
    CHECK("buildInvite", inviteOk);
    if (!inviteText.empty())
    {
        std::cout << "--- INVITE ---" << std::endl << inviteText
                  << "--- end INVITE ---" << std::endl;
    }

    // 4. SDP offer build (audio + Opus) via SdpContents::Session
    bool sdpOk = false;
    try
    {
        resip::SdpContents sdp;
        resip::SdpContents::Session::Medium medium(
            resip::Data("audio"), 10000, 1, resip::Data("RTP/AVP"));
        medium.addCodec(resip::SdpContents::Session::Codec(
            resip::Data("opus"), 111, 48000));
        sdp.session().addMedium(medium);
        resip::Data text(2048, resip::Data::Preallocate);
        resip::DataStream strm(text);
        sdp.session().encode(strm);
        strm.flush();
        std::string s(text.c_str(), text.size());
        sdpOk = contains(s, "m=audio") && contains(s, "opus/48000");
        std::cout << "--- SDP ---" << std::endl << s << "--- end SDP ---" << std::endl;
    }
    catch (...)
    {
        sdpOk = false;
    }
    CHECK("buildSdp", sdpOk);

    // 5. reflow FlowManager (ICE/STUN/TURN client) create/destroy
#ifdef RESIP_WITH_REFLOW
    bool fmOk = false;
    try
    {
        flowmanager::FlowManager* fm = new flowmanager::FlowManager();
        fmOk = (fm != nullptr);
        delete fm;
    }
    catch (...)
    {
        fmOk = false;
    }
    CHECK("flowManagerNew", fmOk);
#else
    std::cout << "SKIP flowManagerNew (built without reflow)" << std::endl;
#endif

    if (failures == 0)
    {
        std::cout << "ALL PASSED" << std::endl;
        return 0;
    }
    std::cout << "FAILED: " << failures << " check(s) failed" << std::endl;
    return 1;
}
