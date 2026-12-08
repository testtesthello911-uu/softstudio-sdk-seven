// RTP media engine for the reSIProcate AAR — see resipsip_rtp.h.
//
// Transport pattern follows upstream reflow/test/testFlowManager.cxx
// (Endpoint): FlowManager::createMediaStream(handler, StunTuple(UDP,
// addr, port), rtcpEnabled) -> onMediaStreamReady -> Flow::
// setActiveDestination(ip, port) -> Flow::send/recv. With SRTP
// sessions created on the MediaStream, Flow::send encrypts and
// Flow::receive decrypts transparently (the engine never touches
// srtpProtect/Unprotect itself); send buffers must leave
// SRTP_MAX_TRAILER_LEN spare at the end.
#include "resipsip_rtp.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <random>
#include <string>
#include <thread>

#include "reflow/Flow.hxx"
#include "reflow/FlowManager.hxx"
#include "reflow/MediaStream.hxx"
#include "reTurn/StunTuple.hxx"
#include "rutil/MediaConstants.hxx"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef RESIPSIP_WITH_DTLS
#include "reflow/dtls_wrapper/DtlsFactory.hxx"
#include "reflow/dtls_wrapper/DtlsSocket.hxx"
#endif
#include "contrib/srtp/include/srtp.h"
#include <opus/opus.h>

#include "jbuf.h"
#include "resipsip_audio.h"
#include "resipsip_mos.h"
#include "resipsip_watch.h"
#ifdef RESIPSIP_WITH_RTCP_FB
#include "resipsip_rtcp.h"
#endif
#ifdef RESIPSIP_WITH_DTMF
#include "resipsip_dtmf.h"
#endif

namespace {

using clock = std::chrono::steady_clock;

double nowMs()
{
    return std::chrono::duration<double, std::milli>(
               clock::now().time_since_epoch()).count();
}

// Pick a free even UDP port for RTP, with the odd next port (RTCP) also
// free. reflow derives the RTCP port as RTP port + 1
// (FlowManager.cxx:182), so a requested port of 0 would make RTCP bind
// to fixed port 1: the first engine takes it, the second gets
// EADDRINUSE — and on a non-root device even the first fails with
// EACCES. Probe with real sockets: hold the RTP port open while proving
// RTCP is free, so nothing can steal either in between. Returns 0 when
// no pair could be found (caller treats it as "no port available").
int pickRtpPortPair()
{
    for (int attempt = 0; attempt < 64; ++attempt)
    {
        int s1 = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s1 < 0) return 0;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        a.sin_port = 0;  // OS picks an ephemeral port
        if (::bind(s1, reinterpret_cast<sockaddr*>(&a), sizeof(a)) != 0)
        {
            ::close(s1);
            continue;
        }
        socklen_t len = sizeof(a);
        if (::getsockname(s1, reinterpret_cast<sockaddr*>(&a), &len) != 0)
        {
            ::close(s1);
            continue;
        }
        int p = ntohs(a.sin_port);
        // Need an even ephemeral port; odd or privileged -> retry.
        if (p < 1024 || (p % 2) != 0)
        {
            ::close(s1);
            continue;
        }
        // Prove RTCP (p+1) is free while still holding p.
        int s2 = ::socket(AF_INET, SOCK_DGRAM, 0);
        if (s2 < 0)
        {
            ::close(s1);
            continue;
        }
        sockaddr_in b{};
        b.sin_family = AF_INET;
        b.sin_addr.s_addr = htonl(INADDR_ANY);
        b.sin_port = htons(static_cast<unsigned short>(p + 1));
        bool rtcpFree =
            (::bind(s2, reinterpret_cast<sockaddr*>(&b), sizeof(b)) == 0);
        ::close(s2);
        ::close(s1);
        if (!rtcpFree) continue;
        return p;
    }
    return 0;
}

struct CodecInfo
{
    int payloadType;
    int clockRate;      // RTP clock (== sample rate here)
    int frameSamples;   // samples per 20 ms packet
    int frameMs;        // ms per codec frame inside a packet (G.729: 10)
};

bool codecInfo(int pt, CodecInfo& ci)
{
    switch (pt)
    {
    case RESIP_RTP_PT_OPUS:
#ifdef RESIPSIP_WITH_OPUS
        ci = {pt, 48000, 960, 20};
        return true;
#else
        return false;
#endif
    case RESIP_RTP_PT_PCMU:
    case RESIP_RTP_PT_PCMA:
#ifdef RESIPSIP_WITH_G711
        ci = {pt, 8000, 160, 20};
        return true;
#else
        return false;
#endif
    case RESIP_RTP_PT_G722:
#ifdef RESIPSIP_WITH_G722
        ci = {pt, 16000, 320, 20};
        return true;
#else
        return false;
#endif
    case RESIP_RTP_PT_G729:
#ifdef RESIPSIP_WITH_G729
        // 10 ms codec frames, two per 20 ms RTP packet (160 samples).
        ci = {pt, 8000, 160, 10};
        return true;
#else
        return false;
#endif
    case RESIP_RTP_PT_AMR_NB:
#ifdef RESIPSIP_WITH_AMR_NB
        ci = {pt, 8000, 160, 20};
        return true;
#else
        return false;
#endif
    default:
        return false;
    }
}

// --- RTP header (RFC 3550) --------------------------------------------
//  0                   1                   2                   3
//  0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1 2 3 4 5 6 7 8 9 0 1
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |V=2|P|X|  CC   |M|     PT      |       sequence number         |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |                           timestamp                           |
// +-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+-+
// |           synchronization source (SSRC) identifier            |
// +=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+=+
// Returns header length, or -1 when the packet is not a valid RTP
// packet (too short, wrong version). Sets payload offset + length.
int rtpParse(const uint8_t* p, int len, uint8_t& pt, uint16_t& seq,
             uint32_t& ts, uint32_t& ssrc, int& marker)
{
    if (len < 12) return -1;
    if ((p[0] >> 6) != 2) return -1;
    int cc = p[0] & 0x0F;
    int hdr = 12 + 4 * cc;
    if (p[0] & 0x10)  // extension bit
    {
        if (len < hdr + 4) return -1;
        int extLen = (p[hdr + 2] << 8) | p[hdr + 3];
        hdr += 4 + 4 * extLen;
    }
    if (len < hdr) return -1;
    marker = (p[1] >> 7) & 1;
    pt = p[1] & 0x7F;
    seq = (uint16_t)((p[2] << 8) | p[3]);
    ts = ((uint32_t)p[4] << 24) | ((uint32_t)p[5] << 16) |
         ((uint32_t)p[6] << 8) | (uint32_t)p[7];
    ssrc = ((uint32_t)p[8] << 24) | ((uint32_t)p[9] << 16) |
           ((uint32_t)p[10] << 8) | (uint32_t)p[11];
    return hdr;
}

void rtpBuild(uint8_t* p, uint8_t pt, uint16_t seq, uint32_t ts,
              uint32_t ssrc, int marker)
{
    p[0] = 0x80;
    p[1] = (uint8_t)((marker ? 0x80 : 0x00) | (pt & 0x7F));
    p[2] = (uint8_t)(seq >> 8);
    p[3] = (uint8_t)(seq & 0xFF);
    p[4] = (uint8_t)(ts >> 24);
    p[5] = (uint8_t)(ts >> 16);
    p[6] = (uint8_t)(ts >> 8);
    p[7] = (uint8_t)(ts & 0xFF);
    p[8] = (uint8_t)(ssrc >> 24);
    p[9] = (uint8_t)(ssrc >> 16);
    p[10] = (uint8_t)(ssrc >> 8);
    p[11] = (uint8_t)(ssrc & 0xFF);
}

// RTCP Receiver Report (RFC 3550 §6.4.2): header + SSRC + one report
// block. Used ONLY when RESIPSIP_WITH_RTCP_FB is off (round-1
// behaviour: fixed Opus 32k, RR-only — W2 §10). With feedback on,
// the engine sends a Sender Report instead (see workerLoop).
[[maybe_unused]] int rtcpBuildRR(uint8_t* p, uint32_t ssrc, uint32_t ssrc1,
                uint8_t fractionLost, int32_t cumulativeLost,
                uint32_t extHighestSeq, uint32_t jitter,
                uint32_t lsr, uint32_t dlsr)
{
    p[0] = 0x80; p[1] = 201; p[2] = 0; p[3] = 7;
    auto put32 = [&](int off, uint32_t v) {
        p[off] = (uint8_t)(v >> 24); p[off + 1] = (uint8_t)(v >> 16);
        p[off + 2] = (uint8_t)(v >> 8); p[off + 3] = (uint8_t)(v & 0xFF);
    };
    put32(4, ssrc);
    put32(8, ssrc1);
    p[12] = fractionLost;
    p[13] = (uint8_t)((cumulativeLost >> 16) & 0xFF);
    p[14] = (uint8_t)((cumulativeLost >> 8) & 0xFF);
    p[15] = (uint8_t)(cumulativeLost & 0xFF);
    put32(16, extHighestSeq);
    put32(20, jitter);
    put32(24, lsr);
    put32(28, dlsr);
    return 32;
}

}  // namespace

struct resip_rtp_engine : public flowmanager::MediaStreamHandler
{
    flowmanager::FlowManager* fm = nullptr;
    flowmanager::MediaStream* stream = nullptr;
    flowmanager::Flow* rtpFlow = nullptr;
    flowmanager::Flow* rtcpFlow = nullptr;

    std::atomic<bool> ready{false};
    std::atomic<bool> streamError{false};
    std::atomic<bool> running{false};
    std::atomic<bool> started{false};
    std::thread worker;
    int localPort = 0;  // requested (0 = OS picks)
    std::string stunServer;
    int stunPort = 0;
    // TURN (fake-hunt Phase 2, F3): relay server + credentials. When
    // set, createStream() uses TurnAllocation instead of STUN/direct,
    // and getSessionTuple() returns the RELAY tuple — the address the
    // SDP c= line must carry (rtpEngineLocalPort/Address already read
    // it from the Flow).
    std::string turnServer;
    int turnPort = 0;
    std::string turnUser;
    std::string turnPass;
    void* watch = nullptr;

    CodecInfo codec{};
    uint16_t seq = 0;
    uint32_t ts = 0;
    uint32_t ssrc = 0;
    bool firstPacket = true;
    std::string remoteIp;
    int remotePort = 0;

    OpusEncoder* opusEnc = nullptr;
    OpusDecoder* opusDec = nullptr;
    // Stateful codec states, held for the life of the call (created in
    // start, freed in stop). G.722/AMR/G.729 MUST keep state across
    // frames: fresh state per frame decodes G.729 to near-silence and
    // injects a transient into every G.722/AMR frame (see
    // resipsip_audio.h). G.711 is stateless and needs no state.
    void* g722Enc = nullptr;
    void* g722Dec = nullptr;
    void* amrEnc = nullptr;
    void* amrDec = nullptr;
    void* g729Enc = nullptr;
    void* g729Dec = nullptr;
    void* chain = nullptr;    // additive-voice chain (10 ms frames)
    void* rnnoise = nullptr;  // 48 kHz only
    jbuf_t jb{};

    // Rings (mutex-protected deques; capped so a stuck app cannot
    // grow them without bound — oldest samples are dropped).
    std::mutex micMutex;
    std::deque<int16_t> micRing;
    std::mutex playoutMutex;
    std::deque<int16_t> playoutRing;
    // Render reference for AEC: last decoded 10 ms chunks.
    std::deque<int16_t> renderQ;

    // Stats (written by the worker thread, read under statsMutex).
    std::mutex statsMutex;
    uint64_t sent = 0, recv = 0, recvBytes = 0;
    uint64_t srtpMode = 0;  // 0 plain, 1 SDES, 2 DTLS
    uint32_t peerSsrc = 0;
    uint32_t peerHiSeqExt = 0;  // extended highest seq RECEIVED (for RTCP RR)
    bool havePeerSeq = false;
    uint64_t underruns = 0;
    uint64_t starved = 0;  // send ticks where the mic ring was empty (silence sent instead, attempt 13)
    uint64_t lastRrRecv = 0, lastRrLost = 0;
#ifdef RESIPSIP_WITH_RTCP_FB
    // RTCP feedback (RFC 4585 NACK + RTX + adaptive Opus). Single-threaded
    // by design: this worker thread is the only writer and reader of
    // these fields (the RTX cache, the gap window, the adapt state), so
    // no lock is needed. The stats counters are written here and read
    // under statsMutex (see resip_rtp_engine_stats).
    resip_rtx_t rtx{};
    resip_opus_adapt_t opusAdapt{};
    uint16_t nackBase = 0;    // seq at bit 0 of nackWindow
    uint64_t nackWindow = 0;  // bit i: seq nackBase+i received
    uint16_t nackHi = 0;      // highest seq seen
    bool haveNackBase = false;
    std::chrono::steady_clock::time_point lastNack{};
    uint64_t nackTx = 0, nackRx = 0, rtxTx = 0;
    uint64_t opusBr = 32000;  // current adaptive Opus bitrate (stats)
    // Wave 2: profile ladder + SR/RTT + 1 s evaluation + MOS window.
    uint32_t lastSrNtpMsw = 0, lastSrNtpLsw = 0;
    bool haveLastSr = false;  // we have sent an SR (LSR base for RTT)
    uint32_t peerSrNtpMsw = 0, peerSrNtpLsw = 0;
    bool havePeerSr = false;  // peer SR seen (LSR/DLSR for our SR)
    std::chrono::steady_clock::time_point peerSrAt{};
    int lastRttMs = -1;       // guarded by statsMutex
    uint64_t sentBytes = 0;   // RTP payload octets sent (SR octet count)
    std::chrono::steady_clock::time_point lastEval{};
    uint64_t evalRecv = 0, evalLost = 0;  // rolling 1 s window bases
#endif
    // MOS window (NOT RTCP_FB-gated: MOS is always on, W2 §5/§10).
    // guarded by statsMutex.
    double mosCached = -1;
    std::chrono::steady_clock::time_point mosAt{};
    uint64_t mosBaseRecv = 0, mosBaseLost = 0;  // 2 s MOS window bases
#ifdef RESIPSIP_WITH_DTMF
    // Wave 2 DTMF (RFC 2833): one tone sending at a time + one digit
    // queued behind it; received digits queue up for poll_dtmf().
    // The worker thread is the only sender/receiver of these fields
    // except dtmfRxQ (mutex) and the send_dtmf() queue (also worker-
    // read; a send while the worker is mid-tone only sets pending).
    int dtmfPt = RESIP_DTMF_PT;
    resip_dtmf_sender_t dtmfTx{};
    char dtmfPending = 0;
    int dtmfPendingDurationMs = RESIP_DTMF_DEFAULT_DURATION_MS;
    uint32_t dtmfTsBase = 0;  // 8 kHz ts of the current tone's start
    resip_dtmf_rx_t dtmfRx{};
    std::deque<char> dtmfRxQ;
    std::mutex dtmfMutex;
#endif
    uint64_t droppedPt = 0;   // RTP pkts with an unknown payload type
    // Wave 2 profile (not RTCP_FB-gated: jb_init needs it even when
    // feedback is off). Default HIGH: ladder 12-64k, JB target 40 ms.
    int opusProfile = RESIP_RTP_PROFILE_HIGH;
    int jbTargetMs = 40;      // profile JB target (LOW 60 .. BEST 30)

    // E-model MOS, recomputed at most every 2 s (W2 §5.1: d = RTT/2
    // + JB target; loss from the 2 s window; unknown RTT = 50 ms
    // inside resip_mos_estimate). Returns the cached value when the
    // window has not elapsed yet, -1 when never computed. Safe to
    // call from any thread (locks statsMutex for its own fields).
    double cachedMos()
    {
        jb_stats_t st{};
        uint64_t recvNow, lostNow;
        int rttNow;
        double lossPct, mos;
        auto now = clock::now();
        {
            std::lock_guard<std::mutex> lk(statsMutex);
            if (mosCached >= 0 && now < mosAt + std::chrono::seconds(2))
                return mosCached;
            recvNow = recv;
#ifdef RESIPSIP_WITH_RTCP_FB
            rttNow = lastRttMs;
#else
            rttNow = -1;  // no RTT without RTCP feedback (MOS uses 50 ms)
#endif
        }
        jb_stats(&jb, &st);
        lostNow = st.lost;
        if (mosAt == std::chrono::steady_clock::time_point{})
        {
            // First computation: window = everything since start.
            mosBaseRecv = 0;
            mosBaseLost = 0;
        }
        {
            uint64_t dRecv = recvNow - mosBaseRecv;
            uint64_t dLost = lostNow - mosBaseLost;
            uint64_t denom = dRecv + dLost;
            lossPct = denom > 0 ? 100.0 * (double)dLost / (double)denom : 0;
            mos = resip_mos_estimate(lossPct, (double)st.target_ms,
                                     (double)rttNow);
        }
        {
            std::lock_guard<std::mutex> lk(statsMutex);
            mosCached = mos;
            mosAt = now;
            mosBaseRecv = recvNow;
            mosBaseLost = lostNow;
        }
        return mos;
    }

    // MediaStreamHandler ------------------------------------------------
    void onMediaStreamReady(const reTurn::StunTuple& rtpTuple,
                            const reTurn::StunTuple& /*rtcpTuple*/) override
    {
        localPort = (int)rtpTuple.getPort();
        ready = true;
    }
    void onMediaStreamError(unsigned int /*errorCode*/) override
    {
        streamError = true;
    }

    bool createStream()
    {
        if (localPort == 0)
        {
            // reflow derives RTCP = RTP+1 (FlowManager.cxx:182): passing
            // 0 here would make RTCP bind to fixed port 1. Pick a real
            // even ephemeral port pair instead (see pickRtpPortPair).
            int p = pickRtpPortPair();
            if (p <= 0) return false;
            localPort = p;
        }
        asio::ip::address addr = asio::ip::make_address("0.0.0.0");
        reTurn::StunTuple binding(reTurn::StunTuple::UDP, addr,
                                  (unsigned int)localPort);
        flowmanager::MediaStream::NatTraversalMode mode =
            flowmanager::MediaStream::NoNatTraversal;
        const char* server = nullptr;
        unsigned short serverPort = 0;
        const char* username = nullptr;
        const char* password = nullptr;
        if (!turnServer.empty())
        {
            // TURN (F3): allocate a relay on the TURN server. The Flow
            // reports the relay tuple via getSessionTuple() once the
            // allocation succeeds (onMediaStreamReady).
            mode = flowmanager::MediaStream::TurnAllocation;
            server = turnServer.c_str();
            serverPort = (unsigned short)(turnPort > 0 ? turnPort : 3478);
            username = turnUser.empty() ? nullptr : turnUser.c_str();
            password = turnPass.empty() ? nullptr : turnPass.c_str();
        }
        else if (!stunServer.empty())
        {
            mode = flowmanager::MediaStream::StunBindDiscovery;
            server = stunServer.c_str();
            serverPort = (unsigned short)(stunPort > 0 ? stunPort : 3478);
        }
        try
        {
            stream = fm->createMediaStream(*this, binding, true /* rtcp */,
                                           mode, server, serverPort,
                                           username, password);
        }
        catch (...)
        {
            stream = nullptr;
        }
        if (!stream) return false;
        rtpFlow = stream->getRtpFlow();
        rtcpFlow = stream->getRtcpFlow();
        return rtpFlow != nullptr;
    }

    // --- codec encode/decode (20 ms packet) ---------------------------
    // pcm: frameSamples samples at the codec rate. out: encoded bytes.
    // Returns bytes written, <0 on error.
    int encodeFrame(const int16_t* pcm, uint8_t* out, int outCap)
    {
        switch (codec.payloadType)
        {
        case RESIP_RTP_PT_OPUS:
        {
            int n = opus_encode(opusEnc, pcm, codec.frameSamples, out, outCap);
            return n < 0 ? -1 : n;
        }
        case RESIP_RTP_PT_PCMU:
#ifdef RESIPSIP_WITH_G711
            return resip_g711_ulaw_encode(pcm, codec.frameSamples, out);
#else
            return -1;
#endif
        case RESIP_RTP_PT_PCMA:
#ifdef RESIPSIP_WITH_G711
            return resip_g711_alaw_encode(pcm, codec.frameSamples, out);
#else
            return -1;
#endif
        case RESIP_RTP_PT_G722:
#ifdef RESIPSIP_WITH_G722
            return resip_g722_encode_st(g722Enc, pcm, codec.frameSamples, out);
#else
            return -1;
#endif
        case RESIP_RTP_PT_G729:
#ifdef RESIPSIP_WITH_G729
        {
            // Two 10 ms frames per 20 ms packet.
            int n1 = resip_g729_encode_st(g729Enc, pcm, 80, out);
            if (n1 < 0) return -1;
            int n2 = resip_g729_encode_st(g729Enc, pcm + 80, 80, out + n1);
            if (n2 < 0) return -1;
            return n1 + n2;
        }
#else
            return -1;
#endif
        case RESIP_RTP_PT_AMR_NB:
#ifdef RESIPSIP_WITH_AMR_NB
            return resip_amr_encode_st(amrEnc, pcm, codec.frameSamples, out);
#else
            return -1;
#endif
        default:
            return -1;
        }
    }

    // data: encoded payload, len bytes -> pcm (frameSamples). fec:
    // decode the NEXT packet's in-band FEC for a lost frame (Opus
    // only). Returns samples written, <0 on error.
    int decodeFrame(const uint8_t* data, int len, int16_t* pcm, int fec)
    {
        switch (codec.payloadType)
        {
        case RESIP_RTP_PT_OPUS:
        {
            int n = opus_decode(opusDec, data, len, pcm, codec.frameSamples, fec);
            return n < 0 ? -1 : n;
        }
        case RESIP_RTP_PT_PCMU:
#ifdef RESIPSIP_WITH_G711
            return resip_g711_ulaw_decode(data, len, pcm);
#else
            return -1;
#endif
        case RESIP_RTP_PT_PCMA:
#ifdef RESIPSIP_WITH_G711
            return resip_g711_alaw_decode(data, len, pcm);
#else
            return -1;
#endif
        case RESIP_RTP_PT_G722:
#ifdef RESIPSIP_WITH_G722
            return resip_g722_decode_st(g722Dec, data, len, pcm);
#else
            return -1;
#endif
        case RESIP_RTP_PT_G729:
#ifdef RESIPSIP_WITH_G729
        {
            if (len < 20) return -1;
            int n1 = resip_g729_decode_st(g729Dec, data, 10, pcm);
            if (n1 < 0) return -1;
            int n2 = resip_g729_decode_st(g729Dec, data + 10, 10, pcm + 80);
            if (n2 < 0) return -1;
            return n1 + n2;
        }
#else
            return -1;
#endif
        case RESIP_RTP_PT_AMR_NB:
#ifdef RESIPSIP_WITH_AMR_NB
            return resip_amr_decode_st(amrDec, data, len, pcm);
#else
            return -1;
#endif
        default:
            return -1;
        }
    }

    void pushPlayout(const int16_t* pcm, int n)
    {
        std::lock_guard<std::mutex> lk(playoutMutex);
        for (int i = 0; i < n; ++i) playoutRing.push_back(pcm[i]);
        // Cap ~1 s so a stuck app cannot grow the ring without bound.
        size_t cap = (size_t)(codec.clockRate > 0 ? codec.clockRate : 8000);
        while (playoutRing.size() > cap) playoutRing.pop_front();
    }

    void pushRender(const int16_t* pcm10, int n10)
    {
        for (int i = 0; i < n10; ++i) renderQ.push_back(pcm10[i]);
        // Keep ~100 ms of render history at most.
        size_t cap = (size_t)(codec.clockRate / 10);
        while (renderQ.size() > cap) renderQ.pop_front();
    }

    void popRender(int16_t* out10, int n10)
    {
        if ((int)renderQ.size() >= n10)
        {
            for (int i = 0; i < n10; ++i)
            {
                out10[i] = renderQ.front();
                renderQ.pop_front();
            }
        }
        else
        {
            memset(out10, 0, sizeof(int16_t) * n10);
        }
    }

    void workerLoop()
    {
        uint8_t rxBuf[2048];
        uint8_t txBuf[2048];
        int16_t pcm[2048];
        int16_t mic[2048];
        int16_t concealed[2048];
        auto nextTick = clock::now();
        auto nextRr = clock::now() + std::chrono::seconds(5);
        auto nextMos = clock::now() + std::chrono::seconds(2);
        while (running)
        {
            // --- receive: drain whatever arrived (2 ms polls) ---------
            for (int i = 0; i < 10; ++i)
            {
                unsigned int size = sizeof(rxBuf);
                asio::error_code ec =
                    rtpFlow->receive((char*)rxBuf, size, 2);
                if (ec || size < 12) break;
                uint8_t pt = 0;
                uint16_t rseq = 0;
                uint32_t rts = 0, rssrc = 0;
                int marker = 0;
                int hdr = rtpParse(rxBuf, (int)size, pt, rseq, rts, rssrc, marker);
                if (hdr < 0) continue;              // not RTP (STUN etc.)
#ifdef RESIPSIP_WITH_DTMF
                if ((int)pt == dtmfPt)
                {
                    // Telephone-event on the audio stream's SSRC/seq
                    // series: pass the seq over in the jitter buffer
                    // (no JB_LOST for it) and fire the digit once,
                    // on the end bit (resip_dtmf_rx_t dedupes the
                    // end x3 redundancy). Audio is untouched.
                    if (peerSsrc == 0) peerSsrc = rssrc;
                    if (rssrc == peerSsrc && (int)size - hdr >= 4)
                    {
                        char digit = 0;
                        jb_skip(&jb, rseq, rts);
                        if (resip_dtmf_rx_feed(&dtmfRx, rxBuf + hdr,
                                               (int)size - hdr, &digit))
                        {
                            std::lock_guard<std::mutex> lk(dtmfMutex);
                            if (dtmfRxQ.size() < 64) dtmfRxQ.push_back(digit);
                        }
                    }
                    continue;
                }
#endif
                if ((int)pt != codec.payloadType)
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    ++droppedPt;
                    continue;
                }
                if (peerSsrc == 0) peerSsrc = rssrc;
                if (rssrc != peerSsrc)
                {
                    // SSRC change (new sender / re-INVITE): restart the buffer.
                    jb_reset(&jb);
                    peerSsrc = rssrc;
                }
                // Extended highest sequence number RECEIVED (for the
                // RTCP Receiver Report): 16-bit seq with wrap handling.
                if (!havePeerSeq)
                {
                    peerHiSeqExt = rseq;
                    havePeerSeq = true;
                }
                else
                {
                    int16_t diff =
                        (int16_t)(rseq - (uint16_t)peerHiSeqExt);
                    if (diff > 0) peerHiSeqExt += (uint32_t)diff;
                }
#ifdef RESIPSIP_WITH_RTCP_FB
                // Gap window for NACK (RFC 4585): a 64-bit mask of which
                // seqs in [nackBase, nackBase+64) have been received.
                // nackBase always points at the lowest missing seq
                // (the window advances past contiguous received seqs).
                if (!haveNackBase)
                {
                    nackBase = rseq;
                    nackWindow = 1;
                    nackHi = rseq;
                    haveNackBase = true;
                }
                else
                {
                    int16_t diff = (int16_t)(rseq - nackBase);
                    if (diff >= 0 && diff < 64)
                    {
                        nackWindow |= (1ULL << diff);
                        if ((int16_t)(rseq - nackHi) > 0) nackHi = rseq;
                    }
                    else if (diff >= 64)
                    {
                        // Window slid past: drop the oldest bits.
                        int shift = diff - 63;
                        if (shift >= 64)
                        {
                            // Jumped more than a whole window: reset.
                            nackWindow = 1;  // rseq at bit 0
                            nackBase = rseq;
                        }
                        else
                        {
                            nackWindow >>= shift;
                            nackBase = (uint16_t)(nackBase + shift);
                            nackWindow |= (1ULL << 63);  // rseq at bit 63
                        }
                        nackHi = rseq;
                    }
                    // diff < 0: old packet, already behind the window.
                    while (nackWindow & 1ULL)
                    {
                        nackWindow >>= 1;
                        nackBase = (uint16_t)(nackBase + 1);
                    }
                }
#endif
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    ++recv;
                    recvBytes += size;
                }
                // Feed the hangup watcher (only when chat or watcher
                // is compiled in — otherwise no watch handle can
                // exist, and resip_watch_rtp_seen is not linked).
#if defined(RESIPSIP_WITH_CHAT) || defined(RESIPSIP_WITH_HANGUP_WATCH)
                if (watch) resip_watch_rtp_seen(watch);
#endif
                jb_put(&jb, nowMs(), rseq, rts, marker,
                       rxBuf + hdr, (int)size - hdr);
            }
#ifdef RESIPSIP_WITH_RTCP_FB
            // --- RTCP drain: peer NACK (retransmit) + peer RR (adapt) --
            // The RTCP Flow carries the peer's feedback. SRTP protection
            // is automatic: Flow::receive decrypts transparently (the
            // engine never touches srtpProtect/Unprotect itself).
            if (rtcpFlow)
            {
                for (int i = 0; i < 4; ++i)
                {
                    unsigned int rsize = sizeof(rxBuf);
                    asio::error_code rec =
                        rtcpFlow->receive((char*)rxBuf, rsize, 1);
                    if (rec || rsize < 8) break;
                    if (!resip_rtcp_is_rtcp(rxBuf, (int)rsize)) continue;
                    // Incoming Sender Report: remember the peer's NTP
                    // timestamp so our next SR can carry the matching
                    // LSR/DLSR in its report block (RFC 3550 §6.4.1).
                    {
                        uint32_t srSsrc = 0, srMsw = 0, srLsw = 0;
                        if (resip_rtcp_parse_sr_sender(rxBuf, (int)rsize,
                                                       &srSsrc, &srMsw,
                                                       &srLsw) == 0 &&
                            srSsrc == peerSsrc)
                        {
                            peerSrNtpMsw = srMsw;
                            peerSrNtpLsw = srLsw;
                            havePeerSr = true;
                            peerSrAt = clock::now();
                        }
                    }
                    // Generic NACK addressed to us: retransmit the
                    // cached packets with their ORIGINAL seq/ts/SSRC
                    // (RFC 4585 plain retransmission, not RFC 4588 RTX).
                    uint32_t ns = 0, nm = 0;
                    uint16_t nseqs[64];
                    int nn = resip_rtcp_parse_nack(rxBuf, (int)rsize, &ns,
                                                   &nm, nseqs, 64);
                    if (nn > 0 && nm == ssrc)
                    {
                        for (int k = 0; k < nn; k++)
                        {
                            uint8_t pl[RESIP_RTX_MAXPL];
                            uint32_t pts = 0;
                            int plen = resip_rtx_fetch(&rtx, nseqs[k], &pts,
                                                       pl, sizeof(pl));
                            if (plen > 0)
                            {
                                memcpy(txBuf + 12, pl, (size_t)plen);
                                rtpBuild(txBuf,
                                         (uint8_t)codec.payloadType, nseqs[k],
                                         pts, ssrc, 0);
                                rtpFlow->send((char*)txBuf,
                                              (unsigned int)(12 + plen));
                                std::lock_guard<std::mutex> lk(statsMutex);
                                ++rtxTx;
                                ++nackRx;
                            }
                        }
                        continue;
                    }
                    // Receiver Report (or Sender Report with a report
                    // block) from the peer: adaptive Opus. Loss drives
                    // the bitrate ladder, the loss percentage drives
                    // OPUS_SET_PACKET_LOSS_PERC, and the block's
                    // LSR/DLSR against our last SR give the RTT
                    // (RFC 3550 §6.4.1) — the RTT branch of the
                    // ladder is live now that we send SR (W2 §2.2).
                    // This RR evaluation shares the ladder state with
                    // the 1 s timer below (one state, two sources).
                    uint8_t frac = 0;
                    uint32_t rlsr = 0, rdlsr = 0;
                    if (resip_rtcp_parse_rr(rxBuf, (int)rsize, ssrc, &frac,
                                            nullptr, &rlsr, &rdlsr) == 0)
                    {
                        double lossPct = frac * 100.0 / 256.0;
                        double rttNow = -1;
                        double jitNow = -1;
                        if (haveLastSr && rlsr != 0)
                        {
                            uint32_t nowMsw = 0, nowLsw = 0;
                            int rtt;
                            resip_ntp_now(&nowMsw, &nowLsw);
                            rtt = resip_rtcp_rtt_ms(nowMsw, nowLsw, rlsr,
                                                   rdlsr);
                            if (rtt >= 0)
                            {
                                rttNow = (double)rtt;
                                std::lock_guard<std::mutex> lk(statsMutex);
                                lastRttMs = rtt;
                            }
                        }
                        {
                            jb_stats_t jst{};
                            jb_stats(&jb, &jst);
                            jitNow = jst.target_ms;
                        }
                        if (resip_opus_adapt(&opusAdapt, lossPct, rttNow,
                                             jitNow, 1) && opusEnc)
                        {
                            opus_encoder_ctl(
                                opusEnc,
                                OPUS_SET_BITRATE(
                                    resip_opus_adapt_bitrate(&opusAdapt)));
                            opus_encoder_ctl(
                                opusEnc,
                                OPUS_SET_PACKET_LOSS_PERC(opusAdapt.loss_perc));
                            std::lock_guard<std::mutex> lk(statsMutex);
                            opusBr = (uint64_t)resip_opus_adapt_bitrate(
                                &opusAdapt);
                        }
                    }
                }
            }
#endif
#ifdef RESIPSIP_WITH_RTCP_FB
            // --- 1 s Opus evaluation (W2 §2.2): do not wait for the
            // peer's RR (~5 s). Rolling loss window (last 1 s: JB
            // lost + received packets), JB target as the jitter
            // input, last measured RTT. Same adapt state as the RR
            // path above — one ladder, two evaluation sources.
            if (codec.payloadType == RESIP_RTP_PT_OPUS && opusEnc &&
                clock::now() >= lastEval + std::chrono::seconds(1))
            {
                jb_stats_t jst{};
                uint64_t recvNow;
                int rttNow;
                double lossPct;
                jb_stats(&jb, &jst);
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    recvNow = recv;
                    rttNow = lastRttMs;
                }
                if (lastEval == std::chrono::steady_clock::time_point{})
                {
                    evalRecv = 0;
                    evalLost = 0;
                }
                uint64_t denom = 0;
                {
                    uint64_t dRecv = recvNow - evalRecv;
                    uint64_t dLost = (uint64_t)jst.lost - evalLost;
                    denom = dRecv + dLost;
                    lossPct = denom > 0
                                  ? 100.0 * (double)dLost / (double)denom
                                  : 0;
                }
                evalRecv = recvNow;
                evalLost = (uint64_t)jst.lost;
                lastEval = clock::now();
                // No traffic in this window (peer silent / not
                // started yet): skip the evaluation entirely. An
                // empty window is not "clean" (it would step the
                // ladder up on silence) and the JB target alone is
                // not congestion — without this guard the ladder
                // ground to the floor on a one-way-muted call.
                // (No `continue` here: the playout/send tick below
                // must still run this iteration.)
                if (denom > 0 &&
                    resip_opus_adapt(&opusAdapt, lossPct, (double)rttNow,
                                     jst.target_ms, 1))
                {
                    opus_encoder_ctl(
                        opusEnc,
                        OPUS_SET_BITRATE(
                            resip_opus_adapt_bitrate(&opusAdapt)));
                    opus_encoder_ctl(
                        opusEnc,
                        OPUS_SET_PACKET_LOSS_PERC(opusAdapt.loss_perc));
                    std::lock_guard<std::mutex> lk(statsMutex);
                    opusBr = (uint64_t)resip_opus_adapt_bitrate(&opusAdapt);
                }
            }
#endif
            // --- MOS refresh (W2 §5.1, 2 s cadence): recomputing here
            // keeps the MOS window a true rolling 2 s (loss since the
            // last refresh), not "everything since the first stats()
            // call" — so a startup transient cannot drag the MOS down
            // minutes later. cachedMos() is a no-op within its window.
            if (clock::now() >= nextMos)
            {
                nextMos = clock::now() + std::chrono::seconds(2);
                cachedMos();
            }
            if (clock::now() < nextTick)
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            nextTick += std::chrono::milliseconds(20);

            // --- playout tick: one 20 ms frame -----------------------
            {
                uint8_t out[2048];
                int outLen = 0;
                uint32_t outTs = 0;
                int r = jb_pop(&jb, nowMs(), out, &outLen, &outTs);
                if (r == JB_FRAME)
                {
                    int n = decodeFrame(out, outLen, pcm, 0);
                    if (n > 0)
                    {
                        pushPlayout(pcm, n);
                        int fs10 = codec.frameSamples / 2;
                        pushRender(pcm, fs10);
                        pushRender(pcm + fs10, fs10);
                    }
                }
                else if (r == JB_LOST)
                {
                    // Conceal: Opus in-band FEC from the next packet
                    // when it has already arrived, else SpanDSP PLC.
                    int n = -1;
                    if (codec.payloadType == RESIP_RTP_PT_OPUS)
                    {
                        const uint8_t* nextPl = nullptr;
                        int nextLen = 0;
                        if (jb_peek(&jb, &nextPl, &nextLen))
                        {
                            n = decodeFrame(nextPl, nextLen, pcm, 1);
                        }
                    }
                    if (n < 0 && chain)
                    {
                        if (resip_audio_plc_fillin(chain, concealed, 2) == 0)
                        {
                            n = codec.frameSamples;
                            memcpy(pcm, concealed,
                                   sizeof(int16_t) * n);
                        }
                    }
                    if (n > 0)
                    {
                        pushPlayout(pcm, n);
                        int fs10 = codec.frameSamples / 2;
                        pushRender(pcm, fs10);
                        pushRender(pcm + fs10, fs10);
                    }
                }
                else  // JB_EMPTY: underrun — play silence.
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    ++underruns;
                    memset(pcm, 0, sizeof(int16_t) * codec.frameSamples);
                    pushPlayout(pcm, codec.frameSamples);
                }
            }

            // --- send tick: one 20 ms frame from the mic ring -------
            {
                int need = codec.frameSamples;
                bool have = false;
                {
                    std::lock_guard<std::mutex> lk(micMutex);
                    have = (int)micRing.size() >= need;
                    if (have)
                    {
                        for (int i = 0; i < need; ++i)
                        {
                            mic[i] = micRing.front();
                            micRing.pop_front();
                        }
                    }
                }
                // RTP timestamps advance in real time.
                ts += (uint32_t)codec.frameSamples;
                if (!have)
                {
                    /* Mic starved (the app/test did not deliver a frame
                     * in time). Send SILENCE instead of skipping the
                     * packet: a skipped packet leaves a sequence gap
                     * and a timestamp jump, which inflates the far
                     * end's interarrival-jitter estimate and grows its
                     * jitter buffer, and (for DTLS) stalls the
                     * handshake, which is driven by the send path.
                     * A silence frame keeps the RTP stream continuous
                     * (attempt 13). The render ring is still popped
                     * below, so AEC alignment is preserved. */
                    memset(mic, 0, sizeof(int16_t) * need);
                    {
                        std::lock_guard<std::mutex> lk(statsMutex);
                        ++starved;
                    }
                }
                // Always send (silence above when the mic starved).
                {
                    // Capture path: AEC/AGC/NS/VAD (2 x 10 ms) then
                    // RNNoise (48 kHz only), then encode.
                    int16_t proc[2048];
                    int fs10 = codec.frameSamples / 2;
                    for (int h = 0; h < 2; ++h)
                    {
                        int16_t render10[2048];
                        popRender(render10, fs10);
                        if (chain)
                        {
                            resip_audio_chain_process(
                                chain, mic + h * fs10, render10,
                                proc + h * fs10);
                        }
                        else
                        {
                            memcpy(proc + h * fs10, mic + h * fs10,
                                   sizeof(int16_t) * fs10);
                        }
#ifdef RESIPSIP_WITH_RNNOISE
                        if (rnnoise && codec.clockRate == 48000)
                        {
                            resip_rnnoise_process(rnnoise, proc + h * fs10);
                        }
#endif
                    }
#ifdef RESIPSIP_WITH_DTMF
                    // DTMF tick (RFC 2833): one telephone-event
                    // packet per 20 ms tick while a tone is active —
                    // start -> update -> end x3 — on the shared
                    // SSRC/seq series, with its own 8 kHz timestamp
                    // (tone start + duration). Audio below still
                    // sends on this tick; DTMF never pauses it. When
                    // the tone finishes, a queued digit starts.
                    if (dtmfTx.active)
                    {
                        uint8_t ev4[4];
                        int evDurMs = 0, evEnd = 0;
                        if (!dtmfTx.ts_base_set)
                        {
                            dtmfTsBase = (uint32_t)(
                                (uint64_t)ts * 8000 / codec.clockRate);
                            dtmfTx.ts_base_set = 1;
                        }
                        if (resip_dtmf_sender_next(&dtmfTx, ev4, &evDurMs,
                                                   &evEnd))
                        {
                            uint32_t evTs = dtmfTsBase +
                                            (uint32_t)evDurMs * 8;
                            memcpy(txBuf + 12, ev4, 4);
                            rtpBuild(txBuf, (uint8_t)dtmfPt, seq, evTs,
                                     ssrc, evEnd ? 0 : 0);
                            rtpFlow->send((char*)txBuf, 16);
                            ++seq;
                        }
                        if (!dtmfTx.active && dtmfPending != 0)
                        {
                            // dtmfMutex serialises this with
                            // send_dtmf(): the app thread must not
                            // park a digit in the same instant the
                            // worker sees the tone end, or the digit
                            // would be parked behind nothing.
                            std::lock_guard<std::mutex> lk(dtmfMutex);
                            if (!dtmfTx.active && dtmfPending != 0)
                            {
                                char pd = dtmfPending;
                                int pdur = dtmfPendingDurationMs;
                                dtmfPending = 0;
                                resip_dtmf_sender_start(&dtmfTx, pd, pdur);
                            }
                        }
                    }
#endif
                    uint8_t payload[1500];
                    int plen = encodeFrame(proc, payload, sizeof(payload));
                    if (plen > 0)
                    {
                        // Leave SRTP trailer room: Flow::send appends
                        // the auth tag in place when SRTP is on.
                        memcpy(txBuf + 12, payload, (size_t)plen);
                        rtpBuild(txBuf, (uint8_t)codec.payloadType, seq,
                                 ts, ssrc, firstPacket ? 1 : 0);
                        firstPacket = false;
                        rtpFlow->send((char*)txBuf,
                                      (unsigned int)(12 + plen));
                        ++seq;
#ifdef RESIPSIP_WITH_RTCP_FB
                        // Cache the sent packet for retransmission
                        // (RFC 4585): keyed by the seq just sent.
                        resip_rtx_store(&rtx, (uint16_t)(seq - 1), ts,
                                        payload, plen);
#endif
                        std::lock_guard<std::mutex> lk(statsMutex);
                        ++sent;
#ifdef RESIPSIP_WITH_RTCP_FB
                        sentBytes += (uint64_t)plen;
#endif
                    }
                }
            }

#ifdef RESIPSIP_WITH_RTCP_FB
            // --- RTCP feedback: NACK the missing seqs (rate-limited) --
            // Only the 0-bits below nackHi are missing (bits at/above
            // nackHi simply have not arrived yet). A seq is only NACKed
            // once at least 2 packets arrived after it, so a merely
            // reordered packet is not reported. At most one NACK per
            // 20 ms; the window slides past a seq after 64 packets, so
            // a seq the peer never retransmits stops being NACKed.
            if (rtcpFlow && haveNackBase && nackWindow != 0 &&
                clock::now() >= lastNack + std::chrono::milliseconds(20))
            {
                uint16_t missing[64];
                int nm = 0;
                int hiPos = (int)(uint16_t)(nackHi - nackBase);
                for (int i = 0; i < hiPos && i < 64 && nm < 64; i++)
                {
                    if ((nackWindow & (1ULL << i)) == 0 && (hiPos - i) >= 2)
                        missing[nm++] = (uint16_t)(nackBase + i);
                }
                if (nm > 0)
                {
                    uint8_t nack[12 + 4 * 4];
                    int nlen = resip_rtcp_build_nack(nack, sizeof(nack),
                                                     ssrc, peerSsrc, missing,
                                                     nm);
                    if (nlen > 0)
                    {
                        rtcpFlow->send((char*)nack, (unsigned int)nlen);
                        lastNack = clock::now();
                        std::lock_guard<std::mutex> lk(statsMutex);
                        ++nackTx;
                    }
                }
            }
#endif

#ifdef RESIPSIP_WITH_RTCP_FB
            // --- RTCP Sender Report every 5 s (W2 §2.2) --------------
            // We are a sender, so RFC 3550 says SR, not RR. The SR
            // carries our NTP timestamp (the peer's RR LSR/DLSR then
            // measures our RTT) plus one report block about the peer
            // (fraction lost / jitter / LSR/DLSR from the peer's SR,
            // so the peer can measure its RTT the same way). When no
            // peer packets have arrived yet the SR has no report
            // block (RC=0) — the sender info alone is still useful.
            if (rtcpFlow && clock::now() >= nextRr)
            {
                nextRr = clock::now() + std::chrono::seconds(5);
                jb_stats_t st{};
                jb_stats(&jb, &st);
                uint64_t expected = 0, lost = 0;
                int fraction = 0;
                uint32_t hiExt = 0;
                uint64_t sentNow = 0, sentBytesNow = 0;
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    expected = recv - lastRrRecv;
                    lost = st.lost - lastRrLost;
                    lastRrRecv = recv;
                    lastRrLost = st.lost;
                    hiExt = peerHiSeqExt;
                    sentNow = sent;
                    sentBytesNow = sentBytes;
                }
                if (expected > 0)
                {
                    fraction = (int)((lost * 256) / expected);
                    if (fraction > 255) fraction = 255;
                    if (fraction < 0) fraction = 0;
                }
                uint8_t sr[64];
                uint32_t ntpMsw = 0, ntpLsw = 0;
                resip_ntp_now(&ntpMsw, &ntpLsw);
                int srLen;
                if (peerSsrc != 0)
                {
                    resip_rtcp_report_block_t rb{};
                    uint32_t jitterClock =
                        (uint32_t)(st.jitter_ms * codec.clockRate / 1000.0);
                    rb.ssrc = peerSsrc;
                    rb.fraction = (uint8_t)fraction;
                    rb.cum_lost = (int32_t)st.lost;
                    rb.ext_seq = hiExt;
                    rb.jitter = jitterClock;
                    if (havePeerSr)
                    {
                        rb.lsr = ((peerSrNtpMsw & 0xFFFF) << 16) |
                                 (peerSrNtpLsw >> 16);
                        auto dly = std::chrono::duration_cast<
                            std::chrono::milliseconds>(clock::now() -
                                                       peerSrAt)
                                       .count();
                        rb.dlsr = (uint32_t)((int64_t)dly * 65536 / 1000);
                    }
                    else
                    {
                        rb.lsr = 0;
                        rb.dlsr = 0;
                    }
                    srLen = resip_rtcp_build_sr(sr, sizeof(sr), ssrc,
                                                ntpMsw, ntpLsw, ts,
                                                (uint32_t)sentNow,
                                                (uint32_t)sentBytesNow, &rb);
                }
                else
                {
                    srLen = resip_rtcp_build_sr(sr, sizeof(sr), ssrc,
                                                ntpMsw, ntpLsw, ts,
                                                (uint32_t)sentNow,
                                                (uint32_t)sentBytesNow,
                                                nullptr);
                }
                if (srLen > 0)
                {
                    rtcpFlow->send((char*)sr, (unsigned int)srLen);
                    lastSrNtpMsw = ntpMsw;
                    lastSrNtpLsw = ntpLsw;
                    haveLastSr = true;
                }
            }
#else
            // Round-1 behaviour when feedback is off (W2 §10): a plain
            // Receiver Report every 5 s, no SR, no adaptation.
            if (rtcpFlow && clock::now() >= nextRr)
            {
                nextRr = clock::now() + std::chrono::seconds(5);
                jb_stats_t st{};
                jb_stats(&jb, &st);
                uint64_t expected = 0, lost = 0;
                int fraction = 0;
                uint32_t hiExt = 0;
                {
                    std::lock_guard<std::mutex> lk(statsMutex);
                    expected = recv - lastRrRecv;
                    lost = st.lost - lastRrLost;
                    lastRrRecv = recv;
                    lastRrLost = st.lost;
                    hiExt = peerHiSeqExt;
                }
                if (expected > 0)
                {
                    fraction = (int)((lost * 256) / expected);
                    if (fraction > 255) fraction = 255;
                    if (fraction < 0) fraction = 0;
                }
                uint8_t rr[64];
                uint32_t jitterClock =
                    (uint32_t)(st.jitter_ms * codec.clockRate / 1000.0);
                int rrLen = rtcpBuildRR(rr, ssrc, peerSsrc, (uint8_t)fraction,
                                        (int32_t)st.lost, hiExt,
                                        jitterClock, 0, 0);
                rtcpFlow->send((char*)rr, (unsigned int)rrLen);
            }
#endif
        }
    }
};

extern "C" {

// Shared constructor: stun_* and turn_* are mutually exclusive —
// when turn_server is set, TurnAllocation wins (see createStream()).
static resip_rtp_engine_t* resip_rtp_engine_new_impl(void* flow_manager, int local_port,
                                                     const char* stun_server, int stun_port,
                                                     const char* turn_server, int turn_port,
                                                     const char* turn_user, const char* turn_pass)
{
    if (!flow_manager) return nullptr;
    auto* e = new resip_rtp_engine();
    e->fm = reinterpret_cast<flowmanager::FlowManager*>(flow_manager);
    e->localPort = local_port;
    if (stun_server) e->stunServer = stun_server;
    e->stunPort = stun_port;
    if (turn_server) e->turnServer = turn_server;
    e->turnPort = turn_port;
    if (turn_user) e->turnUser = turn_user;
    if (turn_pass) e->turnPass = turn_pass;
    // Random SSRC + starting sequence / timestamp.
    std::random_device rd;
    std::mt19937 rng(rd() ^ (unsigned)std::chrono::steady_clock::now()
                                        .time_since_epoch().count());
    e->ssrc = rng();
    e->seq = (uint16_t)rng();
    e->ts = rng();
    if (!e->createStream())
    {
        delete e;
        return nullptr;
    }
    return e;
}

resip_rtp_engine_t* resip_rtp_engine_new(void* flow_manager, int local_port,
                                         const char* stun_server, int stun_port)
{
    return resip_rtp_engine_new_impl(flow_manager, local_port, stun_server, stun_port,
                                     nullptr, 0, nullptr, nullptr);
}

// TURN variant (F3): same as new(), but the MediaStream is created
// with TurnAllocation on the given server/credentials. The TURN fields
// must be set BEFORE createStream(), which is why there is no
// set-turn-after-create.
resip_rtp_engine_t* resip_rtp_engine_new_turn(void* flow_manager, int local_port,
                                              const char* turn_server, int turn_port,
                                              const char* turn_user, const char* turn_pass)
{
    if (!flow_manager || !turn_server || !*turn_server) return nullptr;
    return resip_rtp_engine_new_impl(flow_manager, local_port, nullptr, 0,
                                     turn_server, turn_port, turn_user, turn_pass);
}

int resip_rtp_engine_local_port(resip_rtp_engine_t* e)
{
    if (!e) return 0;
    if (e->rtpFlow)
    {
        // Session tuple = local / reflexive / relay tuple depending
        // on the NAT mode — the address the SDP offer must carry.
        // (getSessionTuple lives on Flow, not on MediaStream.)
        int p = (int)e->rtpFlow->getSessionTuple().getPort();
        if (p > 0) return p;
    }
    return e->localPort;
}

int resip_rtp_engine_local_address(resip_rtp_engine_t* e, char* buf, int cap)
{
    if (!e || !buf || cap <= 0) return -1;
    buf[0] = '\0';
    if (e->rtpFlow)
    {
        // Same session tuple as local_port(): direct / reflexive /
        // TURN relay address, depending on the NAT mode.
        std::string addr = e->rtpFlow->getSessionTuple().getAddress().to_string();
        if (!addr.empty() && addr != "0.0.0.0")
        {
            size_t n = addr.size() < (size_t)(cap - 1) ? addr.size() : (size_t)(cap - 1);
            memcpy(buf, addr.c_str(), n);
            buf[n] = '\0';
            return 0;
        }
    }
    return -1;
}

uint32_t resip_rtp_engine_ssrc(resip_rtp_engine_t* e)
{
    if (!e) return 0;
    return e->ssrc;
}

int resip_rtp_engine_ready(resip_rtp_engine_t* e)
{
    if (!e) return -1;
    if (e->streamError) return -1;
    return e->ready ? 1 : 0;
}

int resip_rtp_engine_start(resip_rtp_engine_t* e, const char* remote_ip,
                           int remote_port, int payload_type, void* watch_handle)
{
    if (!e || !remote_ip || remote_port <= 0) return -1;
    CodecInfo ci{};
    if (!codecInfo(payload_type, ci)) return -2;  // unknown / compiled-out codec
    if (!e->ready) return -3;  // MediaStream not ready yet (or errored)
    if (e->started) resip_rtp_engine_stop(e);

    e->codec = ci;
    e->remoteIp = remote_ip;
    e->remotePort = remote_port;
    e->watch = watch_handle;
    e->firstPacket = true;
    e->peerSsrc = 0;
    e->havePeerSeq = false;
    e->peerHiSeqExt = 0;
#ifdef RESIPSIP_WITH_RTCP_FB
    // RTCP feedback state for this call: adaptive Opus starts at the
    // profile ladder's start level (closest to the old fixed 32000
    // bps — HIGH level 2 = 40000), loss 10%, and the RTX cache +
    // gap window start empty. SR/RTT/MOS windows reset too.
    resip_opus_adapt_init_profile(&e->opusAdapt, e->opusProfile);
    resip_rtx_init(&e->rtx);
    e->nackBase = 0;
    e->nackWindow = 0;
    e->nackHi = 0;
    e->haveNackBase = false;
    e->lastNack = std::chrono::steady_clock::time_point{};
    e->nackTx = 0;
    e->nackRx = 0;
    e->rtxTx = 0;
    e->opusBr = (uint64_t)resip_opus_adapt_bitrate(&e->opusAdapt);
    e->haveLastSr = false;
    e->havePeerSr = false;
    e->lastRttMs = -1;
    e->sentBytes = 0;
    e->lastEval = std::chrono::steady_clock::time_point{};
    e->evalRecv = 0;
    e->evalLost = 0;
#endif
    // MOS window reset (always on, not RTCP_FB-gated).
    e->mosCached = -1;
    e->mosAt = std::chrono::steady_clock::time_point{};
    e->mosBaseRecv = 0;
    e->mosBaseLost = 0;
#ifdef RESIPSIP_WITH_DTMF
    resip_dtmf_sender_init(&e->dtmfTx);
    resip_dtmf_rx_init(&e->dtmfRx);
    e->dtmfPending = 0;
    {
        std::lock_guard<std::mutex> lk(e->dtmfMutex);
        e->dtmfRxQ.clear();
    }
#endif
    // JB target follows the profile (LOW 60 .. BEST 30 ms); JB max
    // is 160 ms on a G.711 leg (SDK 6 pattern — BD mobile), 200 ms
    // otherwise. jb_init's min is the target (target starts there).
    {
        int jbMax = (ci.payloadType == RESIP_RTP_PT_PCMU ||
                     ci.payloadType == RESIP_RTP_PT_PCMA)
                        ? 160
                        : 200;
        jb_init(&e->jb, ci.clockRate, e->jbTargetMs, jbMax);
    }
    jb_set_frame_ms(&e->jb, 20);

    // Codecs + voice chain for this rate.
#ifdef RESIPSIP_WITH_OPUS
    if (payload_type == RESIP_RTP_PT_OPUS)
    {
        int err = 0;
        e->opusEnc = opus_encoder_create(ci.clockRate, 1,
                                         OPUS_APPLICATION_VOIP, &err);
        if (!e->opusEnc) return -4;
#ifdef RESIPSIP_WITH_RTCP_FB
        opus_encoder_ctl(e->opusEnc, OPUS_SET_BITRATE(
                                         resip_opus_adapt_bitrate(
                                             &e->opusAdapt)));
        opus_encoder_ctl(e->opusEnc, OPUS_SET_PACKET_LOSS_PERC(
                                         e->opusAdapt.loss_perc));
#else
        opus_encoder_ctl(e->opusEnc, OPUS_SET_BITRATE(32000));
        opus_encoder_ctl(e->opusEnc, OPUS_SET_PACKET_LOSS_PERC(10));
#endif
        opus_encoder_ctl(e->opusEnc, OPUS_SET_COMPLEXITY(5));
        opus_encoder_ctl(e->opusEnc, OPUS_SET_INBAND_FEC(1));
        e->opusDec = opus_decoder_create(ci.clockRate, 1, &err);
        if (!e->opusDec)
        {
            opus_encoder_destroy(e->opusEnc);
            e->opusEnc = nullptr;
            return -4;
        }
    }
#endif
    // Stateful codec states for this call (created once, kept across
    // frames — see resipsip_audio.h). Only the selected codec's states
    // are created; the rest stay null and are never used.
#ifdef RESIPSIP_WITH_G722
    if (payload_type == RESIP_RTP_PT_G722)
    {
        e->g722Enc = resip_g722_enc_new();
        e->g722Dec = resip_g722_dec_new();
        if (!e->g722Enc || !e->g722Dec)
        {
            if (e->g722Enc) { resip_g722_enc_free(e->g722Enc); e->g722Enc = nullptr; }
            if (e->g722Dec) { resip_g722_dec_free(e->g722Dec); e->g722Dec = nullptr; }
            return -4;
        }
    }
#endif
#ifdef RESIPSIP_WITH_AMR_NB
    if (payload_type == RESIP_RTP_PT_AMR_NB)
    {
        e->amrEnc = resip_amr_enc_new();
        e->amrDec = resip_amr_dec_new();
        if (!e->amrEnc || !e->amrDec)
        {
            if (e->amrEnc) { resip_amr_enc_free(e->amrEnc); e->amrEnc = nullptr; }
            if (e->amrDec) { resip_amr_dec_free(e->amrDec); e->amrDec = nullptr; }
            return -4;
        }
    }
#endif
#ifdef RESIPSIP_WITH_G729
    if (payload_type == RESIP_RTP_PT_G729)
    {
        e->g729Enc = resip_g729_enc_new();
        e->g729Dec = resip_g729_dec_new();
        if (!e->g729Enc || !e->g729Dec)
        {
            if (e->g729Enc) { resip_g729_enc_free(e->g729Enc); e->g729Enc = nullptr; }
            if (e->g729Dec) { resip_g729_dec_free(e->g729Dec); e->g729Dec = nullptr; }
            return -4;
        }
    }
#endif
    e->chain = resip_audio_chain_new(ci.clockRate);
#ifdef RESIPSIP_WITH_RNNOISE
    if (ci.clockRate == 48000) e->rnnoise = resip_rnnoise_new();
#endif
    e->rtpFlow->setActiveDestination(remote_ip,
                                     (unsigned short)remote_port);
    // RTCP destination (round 2 fix): reflow derives the LOCAL RTCP
    // port as RTP+1 (FlowManager.cxx:182) but NEVER sets the RTCP
    // flow's destination — the engine only ever called
    // setActiveDestination on the RTP flow. So the RRs the engine sent
    // every 5 s (round 1) went nowhere, and no RTCP feedback could
    // ever arrive. The peer's RTCP port is its RTP port + 1, so set
    // it explicitly. Without this, NACK/RTX/adaptive-Opus are dead.
    if (e->rtcpFlow)
    {
        e->rtcpFlow->setActiveDestination(
            remote_ip, (unsigned short)(remote_port + 1));
    }
    {
        std::lock_guard<std::mutex> lk(e->micMutex);
        e->micRing.clear();
    }
    {
        std::lock_guard<std::mutex> lk(e->playoutMutex);
        e->playoutRing.clear();
    }
    e->renderQ.clear();
    e->running = true;
    e->started = true;
    e->worker = std::thread([e]() { e->workerLoop(); });
    return 0;
}

void resip_rtp_engine_stop(resip_rtp_engine_t* e)
{
    if (!e || !e->started) return;
    e->running = false;
    e->started = false;
    if (e->worker.joinable()) e->worker.join();
#ifdef RESIPSIP_WITH_DTMF
    resip_dtmf_sender_init(&e->dtmfTx);
    e->dtmfPending = 0;
#endif
    if (e->opusEnc)
    {
        opus_encoder_destroy(e->opusEnc);
        e->opusEnc = nullptr;
    }
    if (e->opusDec)
    {
        opus_decoder_destroy(e->opusDec);
        e->opusDec = nullptr;
    }
#ifdef RESIPSIP_WITH_G722
    if (e->g722Enc) { resip_g722_enc_free(e->g722Enc); e->g722Enc = nullptr; }
    if (e->g722Dec) { resip_g722_dec_free(e->g722Dec); e->g722Dec = nullptr; }
#endif
#ifdef RESIPSIP_WITH_AMR_NB
    if (e->amrEnc) { resip_amr_enc_free(e->amrEnc); e->amrEnc = nullptr; }
    if (e->amrDec) { resip_amr_dec_free(e->amrDec); e->amrDec = nullptr; }
#endif
#ifdef RESIPSIP_WITH_G729
    if (e->g729Enc) { resip_g729_enc_free(e->g729Enc); e->g729Enc = nullptr; }
    if (e->g729Dec) { resip_g729_dec_free(e->g729Dec); e->g729Dec = nullptr; }
#endif
    if (e->chain)
    {
        resip_audio_chain_free(e->chain);
        e->chain = nullptr;
    }
    if (e->rnnoise)
    {
        resip_rnnoise_free(e->rnnoise);
        e->rnnoise = nullptr;
    }
}

void resip_rtp_engine_destroy(resip_rtp_engine_t* e)
{
    if (!e) return;
    resip_rtp_engine_stop(e);
    delete e->stream;  // also destroys the RTP/RTCP flows
    delete e;
}

int resip_rtp_engine_srtp_keys(resip_rtp_engine_t* e, int suite,
                               const uint8_t* key_in, int key_in_len,
                               const uint8_t* key_out, int key_out_len)
{
    if (!e || !e->stream) return -1;
    if (suite != RESIP_SRTP_AES_CM_128_HMAC_SHA1_80) return -2;
    if (!key_in || key_in_len != RESIP_SRTP_KEY_LEN ||
        !key_out || key_out_len != RESIP_SRTP_KEY_LEN)
    {
        return -3;
    }
    auto s = resip::MediaConstants::SRTP_AES_CM_128_HMAC_SHA1_80;
    bool ok = e->stream->createInboundSRTPSession(
                  s, reinterpret_cast<const char*>(key_in),
                  (size_t)key_in_len) &&
              e->stream->createOutboundSRTPSession(
                  s, reinterpret_cast<const char*>(key_out),
                  (size_t)key_out_len);
    if (ok)
    {
        std::lock_guard<std::mutex> lk(e->statsMutex);
        e->srtpMode = 1;
    }
    return ok ? 0 : -4;
}

int resip_rtp_engine_dtls_setup(void* flow_manager, const char* cert_aor)
{
#ifdef RESIPSIP_WITH_DTLS
    if (!flow_manager || !cert_aor) return -1;
    try
    {
        auto* fm =
            reinterpret_cast<flowmanager::FlowManager*>(flow_manager);
        fm->initializeDtlsFactory(cert_aor);
        return fm->getDtlsFactory() ? 0 : -2;
    }
    catch (...)
    {
        return -3;
    }
#else
    (void)flow_manager;
    (void)cert_aor;
    return -2;  // DTLS not compiled in (dtls=off)
#endif
}

int resip_rtp_engine_my_fingerprint(void* flow_manager, char* buf, int cap)
{
#ifdef RESIPSIP_WITH_DTLS
    if (!flow_manager || !buf || cap <= 0) return -1;
    try
    {
        auto* fm =
            reinterpret_cast<flowmanager::FlowManager*>(flow_manager);
        auto* factory = fm->getDtlsFactory();
        if (!factory) return -2;
        char fp[dtls::DtlsSocket::FingerprintSize];
        factory->getMyCertFingerprint(fp);
        snprintf(buf, (size_t)cap, "%s", fp);
        return 0;
    }
    catch (...)
    {
        return -3;
    }
#else
    (void)flow_manager;
    (void)buf;
    (void)cap;
    return -2;
#endif
}

int resip_rtp_engine_start_dtls(resip_rtp_engine_t* e, const char* remote_ip,
                                int remote_port, int payload_type,
                                void* watch_handle,
                                const char* remote_fingerprint, int active_side)
{
#ifdef RESIPSIP_WITH_DTLS
    if (!e || !remote_fingerprint) return -1;
    int r = resip_rtp_engine_start(e, remote_ip, remote_port, payload_type,
                                   watch_handle);
    if (r != 0) return r;
    e->rtpFlow->setRemoteSDPFingerprint("sha-256", remote_fingerprint);
    if (active_side)
    {
        e->rtpFlow->startDtlsClient(remote_ip,
                                    (unsigned short)remote_port);
    }
    {
        std::lock_guard<std::mutex> lk(e->statsMutex);
        e->srtpMode = 2;
    }
    return 0;
#else
    (void)e;
    (void)remote_ip;
    (void)remote_port;
    (void)payload_type;
    (void)watch_handle;
    (void)remote_fingerprint;
    (void)active_side;
    return -2;
#endif
}

int resip_rtp_engine_sample_rate(resip_rtp_engine_t* e)
{
    if (!e || !e->started) return 0;
    return e->codec.clockRate;
}

int resip_rtp_engine_push_mic(resip_rtp_engine_t* e, const int16_t* pcm, int n)
{
    if (!e || !pcm || n <= 0) return -1;
    if (!e->started) return -1;
    std::lock_guard<std::mutex> lk(e->micMutex);
    for (int i = 0; i < n; ++i) e->micRing.push_back(pcm[i]);
    size_t cap = (size_t)e->codec.clockRate;  // ~1 s
    int dropped = 0;
    while (e->micRing.size() > cap)
    {
        e->micRing.pop_front();
        ++dropped;
    }
    return dropped > 0 ? -2 : 0;
}

int resip_rtp_engine_poll_playout(resip_rtp_engine_t* e, int16_t* pcm, int n)
{
    if (!e || !pcm || n <= 0) return 0;
    std::lock_guard<std::mutex> lk(e->playoutMutex);
    int m = (int)e->playoutRing.size();
    if (m > n) m = n;
    for (int i = 0; i < m; ++i)
    {
        pcm[i] = e->playoutRing.front();
        e->playoutRing.pop_front();
    }
    return m;
}

void resip_rtp_engine_stats(resip_rtp_engine_t* e, char* buf, int cap)
{
    if (!buf || cap <= 0) return;
    if (!e)
    {
        snprintf(buf, (size_t)cap, "sent=0 recv=0 lost=0 jitter=0ms delay=0ms underruns=0 starved=0 depth=0ms");
        return;
    }
    jb_stats_t st{};
    jb_stats(&e->jb, &st);
    uint64_t sent, recv, underruns, starved, mode, droppedPt;
    uint64_t nackTx = 0, nackRx = 0, rtxTx = 0, opusBr = 0;
    int rttMs = -1;
    {
        std::lock_guard<std::mutex> lk(e->statsMutex);
        sent = e->sent;
        recv = e->recv;
        underruns = e->underruns;
        starved = e->starved;
        mode = e->srtpMode;
        droppedPt = e->droppedPt;
#ifdef RESIPSIP_WITH_RTCP_FB
        nackTx = e->nackTx;
        nackRx = e->nackRx;
        rtxTx = e->rtxTx;
        opusBr = e->opusBr;
        rttMs = e->lastRttMs;
#endif
    }
    // MOS is computed here (2 s cadence, cached in between); it is
    // -1.00 until the first computation. Not started -> -1.00.
    double mos = e->started ? e->cachedMos() : -1;
    snprintf(buf, (size_t)cap,
             "sent=%llu recv=%llu lost=%u jitter=%.1fms delay=%dms underruns=%llu starved=%llu depth=%dms srtp=%s nack_tx=%llu nack_rx=%llu rtx_tx=%llu opusbr=%llu rtt=%d mos=%.2f dropped_pt=%llu",
             (unsigned long long)sent, (unsigned long long)recv,
             st.lost, st.jitter_ms, st.target_ms,
             (unsigned long long)underruns,
             (unsigned long long)starved, st.depth_ms,
             mode == 2 ? "dtls" : (mode == 1 ? "sdes" : "plain"),
             (unsigned long long)nackTx, (unsigned long long)nackRx,
             (unsigned long long)rtxTx, (unsigned long long)opusBr,
             rttMs, mos, (unsigned long long)droppedPt);
}

int resip_rtp_engine_set_profile(resip_rtp_engine_t* e, int profile)
{
    if (!e) return -1;
    if (profile < RESIP_RTP_PROFILE_LOW || profile > RESIP_RTP_PROFILE_BEST)
        return -2;
    e->opusProfile = profile;
#ifdef RESIPSIP_WITH_RTCP_FB
    e->jbTargetMs = resip_opus_profile_jb_target(profile);
#else
    static const int kTargets[4] = {60, 50, 40, 30};
    e->jbTargetMs = kTargets[profile];
#endif
    if (e->started)
    {
        // Mid-call: restart the ladder at the new profile's start
        // level and retarget the jitter buffer (jb_set_range clamps
        // the live target into the new range; it then adapts).
        int jbMax = (e->codec.payloadType == RESIP_RTP_PT_PCMU ||
                     e->codec.payloadType == RESIP_RTP_PT_PCMA)
                        ? 160
                        : 200;
        jb_set_range(&e->jb, e->jbTargetMs, jbMax);
#ifdef RESIPSIP_WITH_RTCP_FB
        resip_opus_adapt_init_profile(&e->opusAdapt, profile);
        if (e->opusEnc)
        {
            opus_encoder_ctl(e->opusEnc, OPUS_SET_BITRATE(
                                             resip_opus_adapt_bitrate(
                                                 &e->opusAdapt)));
            opus_encoder_ctl(e->opusEnc, OPUS_SET_PACKET_LOSS_PERC(
                                             e->opusAdapt.loss_perc));
        }
        {
            std::lock_guard<std::mutex> lk(e->statsMutex);
            e->opusBr = (uint64_t)resip_opus_adapt_bitrate(&e->opusAdapt);
        }
#endif
    }
    return 0;
}

int resip_rtp_engine_rtt_ms(resip_rtp_engine_t* e)
{
    if (!e) return -1;
#ifdef RESIPSIP_WITH_RTCP_FB
    std::lock_guard<std::mutex> lk(e->statsMutex);
    return e->lastRttMs;
#else
    return -1;
#endif
}

double resip_rtp_engine_mos(resip_rtp_engine_t* e)
{
    if (!e || !e->started) return -1;
    return e->cachedMos();
}

int resip_rtp_engine_quality(resip_rtp_engine_t* e, char* buf, int cap)
{
    jb_stats_t st{};
    uint64_t recvNow;
    int rttNow;
    if (!e || !buf || cap <= 0) return -1;
    jb_stats(&e->jb, &st);
    {
        std::lock_guard<std::mutex> lk(e->statsMutex);
        recvNow = e->recv;
#ifdef RESIPSIP_WITH_RTCP_FB
        rttNow = e->lastRttMs;
#else
        rttNow = -1;
#endif
    }
    return resip_mos_format((int64_t)st.lost,
                            (int64_t)(recvNow + st.lost),
                            (double)st.target_ms, (double)rttNow, buf, cap);
}

int resip_rtp_engine_send_dtmf(resip_rtp_engine_t* e, char digit,
                               int duration_ms)
{
#ifdef RESIPSIP_WITH_DTMF
    if (!e) return -1;
    if (!resip_dtmf_is_digit(digit)) return -2;
    if (!e->started) return -3;
    if (duration_ms <= 0) duration_ms = RESIP_DTMF_DEFAULT_DURATION_MS;
    // The worker thread owns dtmfTx; a send while a tone is active
    // only parks one digit behind it (a second queued digit is
    // "busy" — the app retries after the tone, ~250 ms). Guarded by
    // dtmfMutex against the worker's pending-start (see above).
    std::lock_guard<std::mutex> lk(e->dtmfMutex);
    if (e->dtmfTx.active)
    {
        if (e->dtmfPending != 0) return -4;
        e->dtmfPending = digit;
        e->dtmfPendingDurationMs = duration_ms;
        return 0;
    }
    return resip_dtmf_sender_start(&e->dtmfTx, digit, duration_ms);
#else
    (void)e;
    (void)digit;
    (void)duration_ms;
    return -2;  // DTMF not compiled in (dtmf=off)
#endif
}

char resip_rtp_engine_poll_dtmf(resip_rtp_engine_t* e)
{
#ifdef RESIPSIP_WITH_DTMF
    if (!e) return 0;
    std::lock_guard<std::mutex> lk(e->dtmfMutex);
    if (e->dtmfRxQ.empty()) return 0;
    char d = e->dtmfRxQ.front();
    e->dtmfRxQ.pop_front();
    return d;
#else
    (void)e;
    return 0;
#endif
}

int resip_rtp_engine_set_dtmf_pt(resip_rtp_engine_t* e, int pt)
{
#ifdef RESIPSIP_WITH_DTMF
    if (!e) return -1;
    if (pt < 96 || pt > 127) return -2;
    e->dtmfPt = pt;
    return 0;
#else
    (void)e;
    (void)pt;
    return -2;  // DTMF not compiled in (dtmf=off)
#endif
}

}  // extern "C"
