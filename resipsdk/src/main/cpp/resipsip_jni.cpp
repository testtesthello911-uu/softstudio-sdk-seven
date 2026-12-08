// JNI bridge for the reSIProcate AAR (resip 1.15.0 stack + DUM,
// resipmedia RTP/SDP, reflow ICE/STUN/TURN client, Opus 1.5.2 codec).
// What this exposes — and what it does NOT:
//   stack create/destroy + SIP transport (UDP/TCP/TLS), SIP URI parse,
//   INVITE build (with Opus SDP), SDP build (audio + Opus),
//   REGISTER + INVITE send/answer/hangup/reject (DUM call layer),
//   ICE FlowManager create/destroy, Opus encode/decode (one 20 ms frame).
// Feature-add (all build-time selectable; a native below does not exist
// in the .so when its feature was built OFF — calling it throws
// UnsatisfiedLinkError, which the test app catches and reports as OFF):
//   additive voice: audioChainNew/Process/Vad/PlcFillin/Destroy,
//     resampleNew/Process/Destroy (WebRTC AEC + AGC1, SpeexDSP NS/VAD/
//     resampler, SpanDSP PLC)
//   RNNoise: rnnoiseNew/Process/Destroy (48 kHz mono 10 ms frames)
//   codecs: G.711 (ulaw/alaw), G.722 (SpanDSP), AMR-NB (opencore-amr),
//     G.729 (bcg729)
//   chat + watcher: dumNew/Destroy/Process/PagerSend/PollEvent,
//     hangupWatchNew/Start/RtpSeen/Poll/Destroy, setHangupWatch
//     (DUM BYE/CANCEL trace + stack session-timer refresh + silence probe)
//   RTP media engine: rtpEngineNew/LocalPort/Ready/Start/Stop/Destroy,
//     rtpEngineSrtpKeys, rtpEngineDtlsSetup/MyFingerprint/StartDtls,
//     rtpEnginePushMic/PollPlayout/SampleRate/Stats — real RTP/RTCP +
//     adaptive jitter buffer + Opus/G.711/G.722/AMR-NB/G.729 in the call
//     path, on the reflow Flow (UDP / STUN / TURN, plain / SDES-SRTP /
//     DTLS-SRTP). This AAR IS a calling app's signalling + media layer:
//     the app drives registration/calls through the DUM natives above
//     and audio I/O (AudioRecord/AudioTrack); the engine owns RTP.
#include <jni.h>
#include <string>
#include <cstring>
#include <android/log.h>

#include "resipsip_stack.h"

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
#ifdef RESIPSIP_WITH_REFLOW
#include "reflow/FlowManager.hxx"
#endif
#ifdef RESIPSIP_WITH_OPUS
#include <opus/opus.h>
#endif
#ifdef RESIPSIP_WITH_ADDITIVE_VOICE
#include "resipsip_audio.h"
#endif
#ifdef RESIPSIP_WITH_RNNOISE
#include "resipsip_audio.h"
#endif
#if defined(RESIPSIP_WITH_G711) || defined(RESIPSIP_WITH_G722) || defined(RESIPSIP_WITH_AMR_NB) || defined(RESIPSIP_WITH_G729)
#include "resipsip_audio.h"
#endif
#ifdef RESIPSIP_WITH_VAD
#include "resipsip_audio.h"
#endif
#ifdef RESIPSIP_WITH_TRANSCODE
#include "resipsip_transcode.h"
#endif
#if defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH)
#include "resipsip_watch.h"
#endif
#ifdef RESIPSIP_WITH_PRESENCE
#include "resipsip_watch.h"
#endif
#ifdef RESIPSIP_WITH_RTP_ENGINE
#include "resipsip_rtp.h"
#endif
#ifdef RESIPSIP_WITH_DTMF
#include "resipsip_dtmf.h"
#endif

#define LOG_TAG "ResipSip"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)

static void initLogOnce()
{
    static bool done = false;
    if (!done)
    {
        done = true;
        resip::Log::initialize(resip::Log::Cerr, resip::Log::Warning, "resipsip");
    }
}

static std::string jstringToStd(JNIEnv* env, jstring s)
{
    if (!s) return std::string();
    const char* c = env->GetStringUTFChars(s, nullptr);
    std::string out(c ? c : "");
    if (c) env->ReleaseStringUTFChars(s, c);
    return out;
}

static jstring stdToJstring(JNIEnv* env, const std::string& s)
{
    return env->NewStringUTF(s.c_str());
}

// Build the SDP offer text used by buildInvite() and buildSdp():
// one audio media line, Opus payload 111, 48 kHz stereo, 20 ms ptime.
// port/ip are the RTP port + connection address the offer carries
// (from rtpEngineLocalPort()/rtpEngineLocalAddress()); ip "" keeps the
// old behaviour (no c= line — the peer then has no media address).
static bool buildOpusSdpText(std::string& out, int port, const std::string& ip)
{
    try
    {
        resip::SdpContents sdp;
        resip::SdpContents::Session::Medium medium(
            resip::Data("audio"), (unsigned int)(port > 0 ? port : 10000), 1, resip::Data("RTP/AVP"));
        medium.addCodec(resip::SdpContents::Session::Codec(
            resip::Data("opus"), 111, 48000));
#ifdef RESIPSIP_WITH_DTMF
        // RFC 2833 telephone-events on every audio offer (W2 §4):
        // a=rtpmap:101 telephone-event/8000 + a=fmtp:101 0-15. The
        // static TelephoneEvent codec carries no fmtp parameters,
        // so copy it and set parameters "0-15" (the encoder prints
        // a=fmtp: when parameters() is non-empty).
        {
            resip::SdpContents::Session::Codec te =
                resip::SdpContents::Session::Codec::TelephoneEvent;
            te.parameters() = resip::Data("0-15");
            medium.addCodec(te);
        }
#endif
        if (!ip.empty())
        {
            medium.setConnection(resip::SdpContents::Session::Connection(
                resip::SdpContents::IP4, resip::Data(ip)));
        }
        sdp.session().addMedium(medium);
        resip::Data text(2048, resip::Data::Preallocate);
        resip::DataStream strm(text);
        sdp.session().encode(strm);
        strm.flush();
        out.assign(text.c_str(), text.size());
        return out.find("opus") != std::string::npos;
    }
    catch (...)
    {
        return false;
    }
}

// --- JNI array helpers (short[] <-> int16_t, byte[] <-> uint8_t) ---------
static jshortArray toShortArray(JNIEnv* env, const int16_t* data, int n)
{
    if (n <= 0) return nullptr;
    jshortArray result = env->NewShortArray(n);
    env->SetShortArrayRegion(result, 0, n, data);
    return result;
}

static jbyteArray toByteArray(JNIEnv* env, const uint8_t* data, int n)
{
    if (n <= 0) return nullptr;
    jbyteArray result = env->NewByteArray(n);
    env->SetByteArrayRegion(result, 0, n, reinterpret_cast<const jbyte*>(data));
    return result;
}

extern "C" {

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_nativeVersion(JNIEnv* env, jclass)
{
    std::string v = "reSIProcate ";
    v += std::to_string(RESIPROCATE_VERSION_MAJOR);
    v += ".";
    v += std::to_string(RESIPROCATE_VERSION_MINOR);
    v += ".";
    v += std::to_string(RESIPROCATE_VERSION_PATCH);
#ifdef RESIPSIP_WITH_OPUS
    v += " + Opus 1.5.2";
#endif
#ifdef RESIPSIP_WITH_REFLOW
    v += " + ICE/STUN/TURN";
#endif
#ifdef RESIPSIP_WITH_ADDITIVE_VOICE
    v += " + additive-voice";
#endif
#ifdef RESIPSIP_WITH_RNNOISE
    v += " + RNNoise";
#endif
#ifdef RESIPSIP_WITH_HANGUP_WATCH
    v += " + hangup-watcher";
#endif
#ifdef RESIPSIP_WITH_CHAT
    v += " + chat";
#endif
#ifdef RESIPSIP_WITH_G711
    v += " + G.711";
#endif
#ifdef RESIPSIP_WITH_G722
    v += " + G.722";
#endif
#ifdef RESIPSIP_WITH_AMR_NB
    v += " + AMR-NB";
#endif
#ifdef RESIPSIP_WITH_G729
    v += " + G.729";
#endif
#ifdef RESIPSIP_WITH_DTMF
    v += " + DTMF";
#endif
    v += " + MOS";
    return stdToJstring(env, v);
}

JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_stackNew(JNIEnv*, jclass)
{
    try
    {
        initLogOnce();
        auto* stack = new resip::SipStack();
        return reinterpret_cast<jlong>(stack);
    }
    catch (...)
    {
        return 0;
    }
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_stackDestroy(JNIEnv*, jclass, jlong handle)
{
    auto* stack = reinterpret_cast<resip::SipStack*>(handle);
    delete stack;
}

// Add a SIP transport to a stack (fake-hunt Phase 2, F1/F2). transport:
// 0 = UDP, 1 = TCP, 2 = TLS. Call once per transport, after stackNew(),
// before dumNew()/dumProcess(). Returns 0 on success, -1 on error, -2
// when TLS was requested but this build has no TLS support.
// domain/certFile/keyFile/passphrase are for TLS only: domain "" = no
// client certificate (see resipsip_stack.h — a non-empty domain with
// no cert file fails loudly with -1).
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_stackAddTransport(JNIEnv* env, jclass, jlong handle, jint transport, jint port, jstring ip, jstring domain, jstring certFile, jstring keyFile, jstring passphrase)
{
    std::string ipS = jstringToStd(env, ip);
    std::string dom = jstringToStd(env, domain);
    std::string cert = jstringToStd(env, certFile);
    std::string key = jstringToStd(env, keyFile);
    std::string pass = jstringToStd(env, passphrase);
    return resip_stack_add_transport(reinterpret_cast<void*>(handle), (int)transport, (int)port,
                                     ipS.c_str(), dom.c_str(), cert.c_str(), key.c_str(), pass.c_str());
}

// Add a PEM-encoded CA root certificate to the stack's Security object
// (F2: TLS trust). Returns 0 on success, -1 on error, -2 when this
// build has no TLS support.
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_stackSetTlsCaPem(JNIEnv* env, jclass, jlong handle, jstring pem)
{
    std::string p = jstringToStd(env, pem);
    return resip_stack_set_tls_ca_pem(reinterpret_cast<void*>(handle), p.c_str());
}

// Parse a SIP URI; returns "user@host" or null on failure.
JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_uriParse(JNIEnv* env, jclass, jstring uri)
{
    try
    {
        std::string s = jstringToStd(env, uri);
        // Brace-init: Uri parsed(Data(s)) would be a most-vexing-parse
        // function declaration, not an object.
        resip::Uri parsed{resip::Data(s)};
        if (parsed.host().empty()) return nullptr;
        std::string out;
        if (!parsed.user().empty()) { out += parsed.user().c_str(); out += "@"; }
        out += parsed.host().c_str();
        return stdToJstring(env, out);
    }
    catch (...)
    {
        return nullptr;
    }
}

// Build a full INVITE (Helper::makeRequest + Opus SDP body) and serialise
// it; returns the SIP text or null on failure.
JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_buildInvite(JNIEnv* env, jclass, jstring fromUri, jstring toUri)
{
    try
    {
        initLogOnce();
        std::string from = jstringToStd(env, fromUri);
        std::string to = jstringToStd(env, toUri);
        // Brace-init throughout: NameAddr x(Data(y)) is a most-vexing-
        // parse function declaration when y is an identifier, not an
        // object — makeRequest then has no matching overload.
        resip::NameAddr target{resip::Data(to)};
        resip::NameAddr fromAddr{resip::Data(from)};
        resip::NameAddr contact{resip::Data(from)};
        std::unique_ptr<resip::SipMessage> msg(
            resip::Helper::makeRequest(target, fromAddr, contact, resip::INVITE));
        if (!msg) return nullptr;

        resip::SdpContents sdp;
        resip::SdpContents::Session::Medium medium(
            resip::Data("audio"), 10000, 1, resip::Data("RTP/AVP"));
        medium.addCodec(resip::SdpContents::Session::Codec(
            resip::Data("opus"), 111, 48000));
#ifdef RESIPSIP_WITH_DTMF
        {
            resip::SdpContents::Session::Codec te =
                resip::SdpContents::Session::Codec::TelephoneEvent;
            te.parameters() = resip::Data("0-15");
            medium.addCodec(te);
        }
#endif
        sdp.session().addMedium(medium);
        msg->setContents(std::unique_ptr<resip::Contents>(new resip::SdpContents(sdp)));

        resip::Data encoded(4096, resip::Data::Preallocate);
        resip::DataStream strm(encoded);
        msg->encode(strm);
        strm.flush();
        return stdToJstring(env, std::string(encoded.c_str(), encoded.size()));
    }
    catch (...)
    {
        return nullptr;
    }
}

// Build an SDP offer (audio + Opus) and return the SDP text.
// Legacy form: fixed RTP port 10000, no c= line (use buildSdpPort for
// a real call — the offer must carry the engine's local port/address).
JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_buildSdp(JNIEnv* env, jclass)
{
    try
    {
        std::string out;
        if (!buildOpusSdpText(out, 10000, std::string())) return nullptr;
        return stdToJstring(env, out);
    }
    catch (...)
    {
        return nullptr;
    }
}

// Build an SDP offer carrying the given RTP port + connection address
// (from rtpEngineLocalPort() / rtpEngineLocalAddress()). This is the
// offer text dumCall() needs for a real call.
JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_buildSdpPort(JNIEnv* env, jclass, jint port, jstring ip)
{
    try
    {
        std::string ipS = jstringToStd(env, ip);
        std::string out;
        if (!buildOpusSdpText(out, (int)port, ipS)) return nullptr;
        return stdToJstring(env, out);
    }
    catch (...)
    {
        return nullptr;
    }
}

#ifdef RESIPSIP_WITH_REFLOW
// Create a reflow FlowManager (ICE/STUN/TURN client). It starts its own
// asio io_service thread; destroying it stops the thread. Returns a native
// handle, 0 on failure.
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_flowManagerNew(JNIEnv*, jclass)
{
    try
    {
        initLogOnce();
        auto* fm = new flowmanager::FlowManager();
        return reinterpret_cast<jlong>(fm);
    }
    catch (...)
    {
        return 0;
    }
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_flowManagerDestroy(JNIEnv*, jclass, jlong handle)
{
    auto* fm = reinterpret_cast<flowmanager::FlowManager*>(handle);
    delete fm;
}
#endif  // RESIPSIP_WITH_REFLOW

#ifdef RESIPSIP_WITH_OPUS
// byte[] opusEncode(short[] pcm480, int sampleRate) — one 20 ms frame.
JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_opusEncode(JNIEnv* env, jclass, jshortArray pcm, jint sampleRate)
{
    int err = 0;
    OpusEncoder* enc = opus_encoder_create(sampleRate, 1, OPUS_APPLICATION_VOIP, &err);
    if (!enc || err != OPUS_OK) return nullptr;
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(64000));
    opus_encoder_ctl(enc, OPUS_SET_INBAND_FEC(1));
    jsize n = env->GetArrayLength(pcm);
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    unsigned char out[1024];
    int bytes = opus_encode(enc, in, n, out, sizeof(out));
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    opus_encoder_destroy(enc);
    if (bytes < 0) return nullptr;
    jbyteArray result = env->NewByteArray(bytes);
    env->SetByteArrayRegion(result, 0, bytes, reinterpret_cast<jbyte*>(out));
    return result;
}

// short[] opusDecode(byte[] data, int sampleRate) — one 20 ms frame.
JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_opusDecode(JNIEnv* env, jclass, jbyteArray data, jint sampleRate)
{
    int err = 0;
    OpusDecoder* dec = opus_decoder_create(sampleRate, 1, &err);
    if (!dec || err != OPUS_OK) return nullptr;
    jsize n = env->GetArrayLength(data);
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    opus_int16 out[960 * 2];
    int samples = opus_decode(dec, reinterpret_cast<unsigned char*>(in), n, out, 960 * 2, 0);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    opus_decoder_destroy(dec);
    if (samples < 0) return nullptr;
    jshortArray result = env->NewShortArray(samples);
    env->SetShortArrayRegion(result, 0, samples, out);
    return result;
}
#endif  // RESIPSIP_WITH_OPUS

#ifdef RESIPSIP_WITH_ADDITIVE_VOICE
// --- Additive voice chain (WebRTC AEC + AGC1, SpeexDSP NS/VAD, SpanDSP PLC)
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainNew(JNIEnv*, jclass, jint sampleRate)
{
    return reinterpret_cast<jlong>(resip_audio_chain_new((int)sampleRate));
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainProcess(JNIEnv* env, jclass, jlong handle, jshortArray capture, jshortArray render)
{
    void* h = reinterpret_cast<void*>(handle);
    if (!h || !capture) return nullptr;
    jsize n = env->GetArrayLength(capture);
    jshort* cap = env->GetShortArrayElements(capture, nullptr);
    jshort* ren = nullptr;
    if (render) ren = env->GetShortArrayElements(render, nullptr);
    int16_t out[480];
    int rc = resip_audio_chain_process(h, cap, ren, out);
    env->ReleaseShortArrayElements(capture, cap, JNI_ABORT);
    if (render) env->ReleaseShortArrayElements(render, ren, JNI_ABORT);
    if (rc != 0) return nullptr;
    return toShortArray(env, out, (int)n);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainVad(JNIEnv*, jclass, jlong handle)
{
    return resip_audio_chain_vad(reinterpret_cast<void*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainFrameSize(JNIEnv*, jclass, jlong handle)
{
    return resip_audio_chain_frame_size(reinterpret_cast<void*>(handle));
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainPlcFillin(JNIEnv* env, jclass, jlong handle, jint frames)
{
    void* h = reinterpret_cast<void*>(handle);
    if (!h || frames <= 0) return nullptr;
    int fs = resip_audio_chain_frame_size(h);
    if (fs <= 0 || frames > 8) return nullptr;
    int16_t out[480 * 8];
    if (resip_audio_plc_fillin(h, out, (int)frames) != 0) return nullptr;
    return toShortArray(env, out, (int)frames * fs);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_audioChainDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_audio_chain_free(reinterpret_cast<void*>(handle));
}

JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_resampleNew(JNIEnv*, jclass, jint inRate, jint outRate)
{
    return reinterpret_cast<jlong>(resip_resampler_new((int)inRate, (int)outRate));
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_resampleProcess(JNIEnv* env, jclass, jlong handle, jshortArray pcm)
{
    void* h = reinterpret_cast<void*>(handle);
    if (!h || !pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    int16_t out[4096];
    int produced = resip_resample(h, in, (int)n, out, 4096);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (produced < 0) return nullptr;
    return toShortArray(env, out, produced);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_resampleDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_resampler_free(reinterpret_cast<void*>(handle));
}
#endif  // RESIPSIP_WITH_ADDITIVE_VOICE

#ifdef RESIPSIP_WITH_RNNOISE
// --- RNNoise (48 kHz mono, 480 samples = 10 ms)
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_rnnoiseNew(JNIEnv*, jclass)
{
    return reinterpret_cast<jlong>(resip_rnnoise_new());
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_rnnoiseProcess(JNIEnv* env, jclass, jlong handle, jshortArray pcm)
{
    void* h = reinterpret_cast<void*>(handle);
    if (!h || !pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    if (n != 480) return nullptr;
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    int16_t buf[480];
    memcpy(buf, in, sizeof(buf));
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (resip_rnnoise_process(h, buf) != 0) return nullptr;
    return toShortArray(env, buf, 480);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_rnnoiseDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_rnnoise_free(reinterpret_cast<void*>(handle));
}
#endif  // RESIPSIP_WITH_RNNOISE

#ifdef RESIPSIP_WITH_G711
JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g711EncodeUlaw(JNIEnv* env, jclass, jshortArray pcm)
{
    if (!pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    uint8_t out[4096];
    if (n > 4096) { env->ReleaseShortArrayElements(pcm, in, JNI_ABORT); return nullptr; }
    int bytes = resip_g711_ulaw_encode(in, (int)n, out);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (bytes < 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g711DecodeUlaw(JNIEnv* env, jclass, jbyteArray data)
{
    if (!data) return nullptr;
    jsize n = env->GetArrayLength(data);
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    int16_t out[4096];
    if (n > 4096) { env->ReleaseByteArrayElements(data, in, JNI_ABORT); return nullptr; }
    int samples = resip_g711_ulaw_decode(reinterpret_cast<uint8_t*>(in), (int)n, out);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    if (samples < 0) return nullptr;
    return toShortArray(env, out, samples);
}

JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g711EncodeAlaw(JNIEnv* env, jclass, jshortArray pcm)
{
    if (!pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    uint8_t out[4096];
    if (n > 4096) { env->ReleaseShortArrayElements(pcm, in, JNI_ABORT); return nullptr; }
    int bytes = resip_g711_alaw_encode(in, (int)n, out);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (bytes < 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g711DecodeAlaw(JNIEnv* env, jclass, jbyteArray data)
{
    if (!data) return nullptr;
    jsize n = env->GetArrayLength(data);
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    int16_t out[4096];
    if (n > 4096) { env->ReleaseByteArrayElements(data, in, JNI_ABORT); return nullptr; }
    int samples = resip_g711_alaw_decode(reinterpret_cast<uint8_t*>(in), (int)n, out);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    if (samples < 0) return nullptr;
    return toShortArray(env, out, samples);
}
#endif  // RESIPSIP_WITH_G711

#ifdef RESIPSIP_WITH_G722
JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g722Encode(JNIEnv* env, jclass, jshortArray pcm)
{
    if (!pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    uint8_t out[4096];
    int bytes = resip_g722_encode(in, (int)n, out);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (bytes < 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g722Decode(JNIEnv* env, jclass, jbyteArray data)
{
    if (!data) return nullptr;
    jsize n = env->GetArrayLength(data);
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    int16_t out[4096];
    int samples = resip_g722_decode(reinterpret_cast<uint8_t*>(in), (int)n, out);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    if (samples < 0) return nullptr;
    return toShortArray(env, out, samples);
}
#endif  // RESIPSIP_WITH_G722

#ifdef RESIPSIP_WITH_AMR_NB
JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_amrNbEncode(JNIEnv* env, jclass, jshortArray pcm)
{
    if (!pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    if (n != 160) return nullptr;
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    uint8_t out[64];
    int bytes = resip_amr_encode(in, (int)n, out);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (bytes < 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_amrNbDecode(JNIEnv* env, jclass, jbyteArray data)
{
    if (!data) return nullptr;
    jsize n = env->GetArrayLength(data);
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    int16_t out[160];
    int samples = resip_amr_decode(reinterpret_cast<uint8_t*>(in), (int)n, out);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    if (samples < 0) return nullptr;
    return toShortArray(env, out, samples);
}
#endif  // RESIPSIP_WITH_AMR_NB

#ifdef RESIPSIP_WITH_G729
JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g729Encode(JNIEnv* env, jclass, jshortArray pcm)
{
    if (!pcm) return nullptr;
    jsize n = env->GetArrayLength(pcm);
    if (n != 80) return nullptr;
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    uint8_t out[16];
    int bytes = resip_g729_encode(in, (int)n, out);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    if (bytes < 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_g729Decode(JNIEnv* env, jclass, jbyteArray data)
{
    if (!data) return nullptr;
    jsize n = env->GetArrayLength(data);
    if (n != 10) return nullptr;
    jbyte* in = env->GetByteArrayElements(data, nullptr);
    int16_t out[80];
    int samples = resip_g729_decode(reinterpret_cast<uint8_t*>(in), (int)n, out);
    env->ReleaseByteArrayElements(data, in, JNI_ABORT);
    if (samples < 0) return nullptr;
    return toShortArray(env, out, samples);
}
#endif  // RESIPSIP_WITH_G729

#ifdef RESIPSIP_WITH_VAD
// --- Standalone VAD (RMS energy gate, resipsip_audio.h) ---
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_vadNew(JNIEnv*, jclass)
{
    return reinterpret_cast<jlong>(resip_vad_new());
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_vadIsVoice(JNIEnv* env, jclass, jlong handle, jshortArray pcm)
{
    if (!pcm) return 0;
    jsize n = env->GetArrayLength(pcm);
    if (n <= 0) return 0;
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    int r = resip_vad_feed(reinterpret_cast<void*>(handle), in, (int)n);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    return r;
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_vadSetThreshold(JNIEnv*, jclass, jlong handle, jint threshold)
{
    resip_vad_set_threshold(reinterpret_cast<void*>(handle), (int)threshold);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_vadDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_vad_free(reinterpret_cast<void*>(handle));
}
#endif  // RESIPSIP_WITH_VAD

#ifdef RESIPSIP_WITH_TRANSCODE
// --- G.711 <-> Opus transcoding (one 20 ms frame, 8 kHz G.711 <-> 16 kHz Opus) ---
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_transcodeNewG711U(JNIEnv*, jclass)
{
    return reinterpret_cast<jlong>(resip_transcode_new(RESIP_TRANSCODE_ULAW));
}

JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_transcodeNewG711A(JNIEnv*, jclass)
{
    return reinterpret_cast<jlong>(resip_transcode_new(RESIP_TRANSCODE_ALAW));
}

JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_transcodeToOpus(JNIEnv* env, jclass, jlong handle, jbyteArray g711)
{
    if (!g711) return nullptr;
    jsize n = env->GetArrayLength(g711);
    if (n != 160) return nullptr;  // one 20 ms G.711 frame at 8 kHz
    jbyte* in = env->GetByteArrayElements(g711, nullptr);
    uint8_t out[256];
    int bytes = resip_transcode_g711_to_opus(reinterpret_cast<void*>(handle),
                                            reinterpret_cast<const uint8_t*>(in), (int)n, out, sizeof(out));
    env->ReleaseByteArrayElements(g711, in, JNI_ABORT);
    if (bytes <= 0) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT jbyteArray JNICALL
Java_com_softstudio_resipsip_ResipSip_transcodeToG711(JNIEnv* env, jclass, jlong handle, jbyteArray opus)
{
    if (!opus) return nullptr;
    jsize n = env->GetArrayLength(opus);
    if (n <= 0) return nullptr;
    jbyte* in = env->GetByteArrayElements(opus, nullptr);
    uint8_t out[160];
    int bytes = resip_transcode_opus_to_g711(reinterpret_cast<void*>(handle),
                                            reinterpret_cast<const uint8_t*>(in), (int)n, out, sizeof(out));
    env->ReleaseByteArrayElements(opus, in, JNI_ABORT);
    if (bytes != 160) return nullptr;
    return toByteArray(env, out, bytes);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_transcodeDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_transcode_free(reinterpret_cast<void*>(handle));
}
#endif  // RESIPSIP_WITH_TRANSCODE

#if defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH)
// --- DUM + chat (SIP MESSAGE) + hangup watcher
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_dumNew(JNIEnv*, jclass, jlong stackHandle, jint sessionSecs)
{
    return reinterpret_cast<jlong>(resip_dum_new(reinterpret_cast<void*>(stackHandle), (int)sessionSecs));
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_dumDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_dum_destroy(reinterpret_cast<void*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumProcess(JNIEnv*, jclass, jlong handle)
{
    return resip_dum_process(reinterpret_cast<void*>(handle));
}

#ifdef RESIPSIP_WITH_CHAT
// Pager (SIP MESSAGE) is chat-only: the surrounding block is
// CHAT || HANGUP_WATCH (the watcher needs DUM), but the pager send
// must not be compiled when chat is off, or the verify script rightly
// fails ("marker PRESENT but feature is off").
JNIEXPORT jboolean JNICALL
Java_com_softstudio_resipsip_ResipSip_pagerMessageSend(JNIEnv* env, jclass, jlong handle, jstring toUri, jstring fromUri, jstring text)
{
    std::string to = jstringToStd(env, toUri);
    std::string from = jstringToStd(env, fromUri);
    std::string t = jstringToStd(env, text);
    return resip_dum_pager_send(reinterpret_cast<void*>(handle), to.c_str(), from.c_str(), t.c_str()) == 0 ? JNI_TRUE : JNI_FALSE;
}
#endif  // RESIPSIP_WITH_CHAT

// --- REGISTER + call layer (fake-hunt Phase 2, F1) ---
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumRegister(JNIEnv* env, jclass, jlong handle, jstring aor, jint expiresSecs)
{
    std::string a = jstringToStd(env, aor);
    return resip_dum_register(reinterpret_cast<void*>(handle), a.c_str(), (int)expiresSecs);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumUnregister(JNIEnv*, jclass, jlong handle)
{
    return resip_dum_unregister(reinterpret_cast<void*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumSetFrom(JNIEnv* env, jclass, jlong handle, jstring fromUri)
{
    std::string f = jstringToStd(env, fromUri);
    return resip_dum_set_from(reinterpret_cast<void*>(handle), f.c_str());
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_dumCall(JNIEnv* env, jclass, jlong handle, jstring toUri, jstring fromUri, jstring sdp)
{
    std::string to = jstringToStd(env, toUri);
    std::string from = jstringToStd(env, fromUri);
    std::string s = jstringToStd(env, sdp);
    char callId[128] = {0};
    int rc = resip_dum_call(reinterpret_cast<void*>(handle), to.c_str(),
                            from.empty() ? nullptr : from.c_str(), s.c_str(),
                            callId, sizeof(callId));
    if (rc != 0 || callId[0] == '\0') return nullptr;
    return stdToJstring(env, std::string(callId));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumAnswerCall(JNIEnv* env, jclass, jlong handle, jstring callId, jstring sdp)
{
    std::string cid = jstringToStd(env, callId);
    std::string s = jstringToStd(env, sdp);
    return resip_dum_answer_call(reinterpret_cast<void*>(handle), cid.c_str(), s.c_str());
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumHangupCall(JNIEnv* env, jclass, jlong handle, jstring callId)
{
    std::string cid = jstringToStd(env, callId);
    return resip_dum_hangup_call(reinterpret_cast<void*>(handle), cid.c_str());
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumRejectCall(JNIEnv* env, jclass, jlong handle, jstring callId, jint code)
{
    std::string cid = jstringToStd(env, callId);
    return resip_dum_reject_call(reinterpret_cast<void*>(handle), cid.c_str(), (int)code);
}

// H3: set the DUM profile default Session-Expires (seconds). Dialogs
// created after this refresh at half that interval via the stack's
// RFC 4028 timer. Same effect as hangupWatchStart(refreshMs, ...).
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumSetSessionTime(JNIEnv*, jclass, jlong handle, jint sessionSecs)
{
    return resip_dum_set_session_time(reinterpret_cast<void*>(handle), (int)sessionSecs);
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_dumPollEvent(JNIEnv* env, jclass, jlong handle)
{
    char* e = resip_dum_poll_event(reinterpret_cast<void*>(handle));
    if (!e) return nullptr;
    jstring out = stdToJstring(env, std::string(e));
    resip_event_free(e);
    return out;
}

JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchNew(JNIEnv*, jclass, jlong dumHandle)
{
    return reinterpret_cast<jlong>(resip_watch_new(reinterpret_cast<void*>(dumHandle)));
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchStart(JNIEnv*, jclass, jlong handle, jint refreshMs, jint quietMs, jint ackMs)
{
    resip_watch_start(reinterpret_cast<void*>(handle), (int)refreshMs, (int)quietMs, (int)ackMs);
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchRtpSeen(JNIEnv*, jclass, jlong handle)
{
    resip_watch_rtp_seen(reinterpret_cast<void*>(handle));
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchPoll(JNIEnv* env, jclass, jlong handle)
{
    char* e = resip_watch_poll(reinterpret_cast<void*>(handle));
    if (!e) return nullptr;
    jstring out = stdToJstring(env, std::string(e));
    resip_event_free(e);
    return out;
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_watch_destroy(reinterpret_cast<void*>(handle));
}

#ifdef RESIPSIP_WITH_RTP_TIMEOUT
JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_hangupWatchSetRtpTimeout(JNIEnv*, jclass, jlong handle, jboolean on)
{
    resip_watch_set_rtp_timeout(reinterpret_cast<void*>(handle), on == JNI_TRUE ? 1 : 0);
}
#endif  // RESIPSIP_WITH_RTP_TIMEOUT
#endif  // RESIPSIP_WITH_CHAT || RESIPSIP_WITH_HANGUP_WATCH

#ifdef RESIPSIP_WITH_PRESENCE
// --- Presence / BLF / MWI (outgoing SUBSCRIBE, DUM ClientSubscription) ---
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_presenceSubscribe(JNIEnv* env, jclass, jlong dumHandle, jstring targetUri, jstring eventType, jint expiresSecs)
{
    std::string target = jstringToStd(env, targetUri);
    std::string ev = jstringToStd(env, eventType);
    return resip_presence_subscribe(reinterpret_cast<void*>(dumHandle), target.c_str(), ev.c_str(), (int)expiresSecs);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_presenceRefresh(JNIEnv*, jclass, jlong dumHandle, jint sid, jint expiresSecs)
{
    return resip_presence_refresh(reinterpret_cast<void*>(dumHandle), (int)sid, (int)expiresSecs);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_presenceUnsubscribe(JNIEnv*, jclass, jlong dumHandle, jint sid)
{
    return resip_presence_unsubscribe(reinterpret_cast<void*>(dumHandle), (int)sid);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_dumSetCredential(JNIEnv* env, jclass, jlong dumHandle, jstring realm, jstring user, jstring password)
{
    std::string r = jstringToStd(env, realm);
    std::string u = jstringToStd(env, user);
    std::string p = jstringToStd(env, password);
    return resip_dum_set_credential(reinterpret_cast<void*>(dumHandle), r.c_str(), u.c_str(), p.c_str());
}
#endif  // RESIPSIP_WITH_PRESENCE

#ifdef RESIPSIP_WITH_RTP_ENGINE
// --- RTP media engine (resipsip_rtp.cpp) ---
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineNew(JNIEnv* env, jclass, jlong flowManagerHandle, jint localPort, jstring stunServer, jint stunPort)
{
    std::string stun = jstringToStd(env, stunServer);
    auto* e = resip_rtp_engine_new(reinterpret_cast<void*>(flowManagerHandle), (int)localPort,
                                   stun.empty() ? nullptr : stun.c_str(), (int)stunPort);
    return reinterpret_cast<jlong>(e);
}

// TURN variant (fake-hunt Phase 2, F3): create the engine with a TURN
// allocation on turnServer (turnPort 0 = 3478). Returns 0 on failure
// (no FlowManager, empty server, MediaStream creation failed). The
// relay address is what rtpEngineLocalAddress()/LocalPort() return
// once the allocation succeeds — carry it as the SDP c= line.
JNIEXPORT jlong JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineNewTurn(JNIEnv* env, jclass, jlong flowManagerHandle, jint localPort, jstring turnServer, jint turnPort, jstring turnUser, jstring turnPass)
{
    std::string server = jstringToStd(env, turnServer);
    std::string user = jstringToStd(env, turnUser);
    std::string pass = jstringToStd(env, turnPass);
    if (server.empty()) return 0;
    auto* e = resip_rtp_engine_new_turn(reinterpret_cast<void*>(flowManagerHandle), (int)localPort,
                                        server.c_str(), (int)turnPort,
                                        user.empty() ? nullptr : user.c_str(),
                                        pass.empty() ? nullptr : pass.c_str());
    return reinterpret_cast<jlong>(e);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineLocalPort(JNIEnv*, jclass, jlong handle)
{
    return resip_rtp_engine_local_port(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

// Local RTP address as the SDP c= line must carry it (direct / STUN
// reflexive / TURN relay, depending on the engine's NAT mode), or null
// when no address is known yet (MediaStream not ready).
JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineLocalAddress(JNIEnv* env, jclass, jlong handle)
{
    char buf[64];
    if (resip_rtp_engine_local_address(reinterpret_cast<resip_rtp_engine_t*>(handle), buf, sizeof(buf)) != 0)
    {
        return nullptr;
    }
    return stdToJstring(env, std::string(buf));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineReady(JNIEnv*, jclass, jlong handle)
{
    return resip_rtp_engine_ready(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineStart(JNIEnv* env, jclass, jlong handle, jstring remoteIp, jint remotePort, jint payloadType, jlong watchHandle)
{
    std::string ip = jstringToStd(env, remoteIp);
    return resip_rtp_engine_start(reinterpret_cast<resip_rtp_engine_t*>(handle), ip.c_str(),
                                  (int)remotePort, (int)payloadType,
                                  reinterpret_cast<void*>(watchHandle));
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineStop(JNIEnv*, jclass, jlong handle)
{
    resip_rtp_engine_stop(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineDestroy(JNIEnv*, jclass, jlong handle)
{
    resip_rtp_engine_destroy(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineSrtpKeys(JNIEnv* env, jclass, jlong handle, jint suite, jbyteArray keyIn, jbyteArray keyOut)
{
    if (!keyIn || !keyOut) return -1;
    jsize nIn = env->GetArrayLength(keyIn);
    jsize nOut = env->GetArrayLength(keyOut);
    jbyte* in = env->GetByteArrayElements(keyIn, nullptr);
    jbyte* out = env->GetByteArrayElements(keyOut, nullptr);
    int r = resip_rtp_engine_srtp_keys(reinterpret_cast<resip_rtp_engine_t*>(handle), (int)suite,
                                       reinterpret_cast<uint8_t*>(in), (int)nIn,
                                       reinterpret_cast<uint8_t*>(out), (int)nOut);
    env->ReleaseByteArrayElements(keyIn, in, JNI_ABORT);
    env->ReleaseByteArrayElements(keyOut, out, JNI_ABORT);
    return r;
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineDtlsSetup(JNIEnv* env, jclass, jlong flowManagerHandle, jstring certAor)
{
    std::string aor = jstringToStd(env, certAor);
    return resip_rtp_engine_dtls_setup(reinterpret_cast<void*>(flowManagerHandle), aor.c_str());
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineMyFingerprint(JNIEnv* env, jclass, jlong flowManagerHandle)
{
    char buf[128];
    if (resip_rtp_engine_my_fingerprint(reinterpret_cast<void*>(flowManagerHandle), buf, sizeof(buf)) != 0)
    {
        return nullptr;
    }
    return stdToJstring(env, std::string(buf));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineStartDtls(JNIEnv* env, jclass, jlong handle, jstring remoteIp, jint remotePort, jint payloadType, jlong watchHandle, jstring remoteFingerprint, jboolean activeSide)
{
    std::string ip = jstringToStd(env, remoteIp);
    std::string fp = jstringToStd(env, remoteFingerprint);
    return resip_rtp_engine_start_dtls(reinterpret_cast<resip_rtp_engine_t*>(handle), ip.c_str(),
                                       (int)remotePort, (int)payloadType,
                                       reinterpret_cast<void*>(watchHandle),
                                       fp.c_str(), activeSide == JNI_TRUE ? 1 : 0);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineSampleRate(JNIEnv*, jclass, jlong handle)
{
    return resip_rtp_engine_sample_rate(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEnginePushMic(JNIEnv* env, jclass, jlong handle, jshortArray pcm)
{
    if (!pcm) return -1;
    jsize n = env->GetArrayLength(pcm);
    if (n <= 0) return -1;
    jshort* in = env->GetShortArrayElements(pcm, nullptr);
    int r = resip_rtp_engine_push_mic(reinterpret_cast<resip_rtp_engine_t*>(handle), in, (int)n);
    env->ReleaseShortArrayElements(pcm, in, JNI_ABORT);
    return r;
}

JNIEXPORT jshortArray JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEnginePollPlayout(JNIEnv* env, jclass, jlong handle, jint maxSamples)
{
    if (maxSamples <= 0) return nullptr;
    int16_t* buf = new int16_t[maxSamples];
    int n = resip_rtp_engine_poll_playout(reinterpret_cast<resip_rtp_engine_t*>(handle), buf, (int)maxSamples);
    jshortArray out = nullptr;
    if (n > 0) out = toShortArray(env, buf, n);
    delete[] buf;
    return out;
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineStats(JNIEnv* env, jclass, jlong handle)
{
    char buf[512];
    resip_rtp_engine_stats(reinterpret_cast<resip_rtp_engine_t*>(handle), buf, sizeof(buf));
    return stdToJstring(env, std::string(buf));
}

// --- Wave 2: adaptive Opus v2 + DTMF + MOS (W2 §9) ---
// Signatures match W2 §9 exactly — the Java API declares these same
// signatures, so do not rename or reorder parameters here.
JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineSetProfile(JNIEnv*, jclass, jlong handle, jint profile)
{
    resip_rtp_engine_set_profile(reinterpret_cast<resip_rtp_engine_t*>(handle), (int)profile);
}

JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineRttMs(JNIEnv*, jclass, jlong handle)
{
    return resip_rtp_engine_rtt_ms(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT jdouble JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineMos(JNIEnv*, jclass, jlong handle)
{
    return resip_rtp_engine_mos(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT jstring JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineQuality(JNIEnv* env, jclass, jlong handle)
{
    char buf[128];
    if (resip_rtp_engine_quality(reinterpret_cast<resip_rtp_engine_t*>(handle), buf, sizeof(buf)) != 0)
    {
        return nullptr;
    }
    return stdToJstring(env, std::string(buf));
}

#ifdef RESIPSIP_WITH_DTMF
JNIEXPORT jint JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineSendDtmf(JNIEnv*, jclass, jlong handle, jchar digit, jint durationMs)
{
    return resip_rtp_engine_send_dtmf(reinterpret_cast<resip_rtp_engine_t*>(handle),
                                      (char)digit, (int)durationMs);
}

JNIEXPORT jchar JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEnginePollDtmf(JNIEnv*, jclass, jlong handle)
{
    return (jchar)resip_rtp_engine_poll_dtmf(reinterpret_cast<resip_rtp_engine_t*>(handle));
}

JNIEXPORT void JNICALL
Java_com_softstudio_resipsip_ResipSip_rtpEngineSetDtmfPt(JNIEnv*, jclass, jlong handle, jint pt)
{
    resip_rtp_engine_set_dtmf_pt(reinterpret_cast<resip_rtp_engine_t*>(handle), (int)pt);
}
#endif  // RESIPSIP_WITH_DTMF
#endif  // RESIPSIP_WITH_RTP_ENGINE

}  // extern "C"
