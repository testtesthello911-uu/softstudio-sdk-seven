# CMakeLists for the reSIProcate AAR JNI library (resipsip_jni).
#
# Feature-add options — all are build-time selectable through build.gradle
# (-PresipsipXxx properties -> -DRESIPSIP_WITH_*):
#   RESIPSIP_WITH_OPUS (default ON)             — Opus 1.5.2 codec in the JNI
#   RESIPSIP_WITH_REFLOW (default ON)           — reflow ICE/STUN/TURN client
#   RESIPSIP_WITH_DTLS (default ON)             — DTLS-SRTP via reflow (forced off when SSL off)
#   RESIPSIP_WITH_SSL (default ON)              — SIP over TLS via OpenSSL
#   RESIPSIP_WITH_ADDITIVE_VOICE (default ON)   — WebRTC AEC + AGC, SpeexDSP
#                                                 NS/VAD/resampler, SpanDSP PLC
#   RESIPSIP_WITH_RNNOISE (default ON)          — RNNoise denoise (48 kHz)
#   RESIPSIP_WITH_HANGUP_WATCH (default ON)     — realtime hangup watcher
#                                                 (DUM BYE/CANCEL trace + stack
#                                                 session-timer refresh + RTP
#                                                 silence probe)
#   RESIPSIP_WITH_CHAT (default ON)             — SIP MESSAGE via DUM
#   RESIPSIP_WITH_G711 (default ON)             — G.711 u-law/A-law (pure code)
#   RESIPSIP_WITH_G722 (default ON)             — G.722 via SpanDSP
#   RESIPSIP_WITH_AMR_NB (default ON)           — AMR-NB via opencore-amr
#   RESIPSIP_WITH_G729 (default ON)             — G.729 via bcg729
#   RESIPSIP_WITH_RTP_ENGINE (default ON)       — RTP media engine:
#                                                 RTP/RTCP + adaptive
#                                                 jitter buffer (jbuf.c)
#                                                 + Opus/G.711/G.722/
#                                                 AMR-NB/G.729 in the call
#                                                 path, on the reflow Flow
#                                                 (plain / SDES-SRTP /
#                                                 DTLS-SRTP). Requires
#                                                 Opus + reflow + additive
#                                                 voice (CMake fails
#                                                 loudly otherwise).
#   RESIPSIP_WITH_VAD (default ON)              — standalone VAD (RMS
#                                                 energy gate, any rate)
#   RESIPSIP_WITH_RTCP_FB (default ON)          — RTCP feedback: NACK +
#                                                 RTX retransmit + adaptive
#                                                 Opus bitrate (requires
#                                                 the RTP engine)
#   RESIPSIP_WITH_PRESENCE (default ON)         — Presence / BLF / MWI
#                                                 (outgoing SUBSCRIBE)
#   RESIPSIP_WITH_TRANSCODE (default ON)        — G.711 <-> Opus
#                                                 transcoding (requires
#                                                 G.711 + Opus + additive
#                                                 voice / resampler)
#   RESIPSIP_WITH_RTP_TIMEOUT (default ON)      — RTP-timeout gating for
#                                                 the hangup watcher
#                                                 (requires the watcher)
#   RESIPSIP_WITH_DTMF (default ON)               — DTMF RFC 2833
#                                                 telephone-events (PT 101)
#                                                 + SDP telephone-event
#                                                 (requires the RTP engine)
#   MOS (E-model, resipsip_mos.c) is ALWAYS ON — pure code, no option
#   (SDK 6 pattern).
# OFF must still build cleanly. Video is NOT available in this AAR
# (no video engine; reSIProcate's media path is GStreamer, not built)
# and conference is NOT available (no mixer) — there are no options
# for them.
cmake_minimum_required(VERSION 3.22.1)
project(resipsip_jni C CXX)

option(RESIPSIP_WITH_OPUS "Opus 1.5.2 codec in the JNI" ON)
option(RESIPSIP_WITH_REFLOW "reflow ICE/STUN/TURN client (TURN allocation via rtpEngineNewTurn)" ON)
option(RESIPSIP_WITH_DTLS "DTLS-SRTP via reflow (forced off when SSL off)" ON)
option(RESIPSIP_WITH_SSL "SIP over TLS via OpenSSL (stackAddTransport TLS + stackSetTlsCaPem)" ON)
option(RESIPSIP_WITH_ADDITIVE_VOICE "Additive voice: WebRTC AEC+AGC, SpeexDSP NS/VAD/resampler, SpanDSP PLC" ON)
option(RESIPSIP_WITH_RNNOISE "RNNoise denoise (48 kHz mono 10 ms)" ON)
option(RESIPSIP_WITH_HANGUP_WATCH "Realtime hangup watcher (DUM trace + session-timer refresh + silence probe)" ON)
option(RESIPSIP_WITH_CHAT "SIP MESSAGE chat via DUM" ON)
option(RESIPSIP_WITH_G711 "G.711 u-law/A-law (pure code)" ON)
option(RESIPSIP_WITH_G722 "G.722 via SpanDSP" ON)
option(RESIPSIP_WITH_AMR_NB "AMR-NB via opencore-amr" ON)
option(RESIPSIP_WITH_G729 "G.729 via bcg729" ON)
option(RESIPSIP_WITH_RTP_ENGINE "RTP media engine (RTP/RTCP + jitter buffer + codecs in the call path, on the reflow Flow)" ON)
# Round 2 (advance) options — all default ON; the OFF build has all of
# them off except FEATURE_AUDIO (always on).
option(RESIPSIP_WITH_VAD "Standalone VAD (RMS energy gate, any rate)" ON)
option(RESIPSIP_WITH_RTCP_FB "RTCP feedback: NACK + RTX retransmit + adaptive Opus bitrate" ON)
option(RESIPSIP_WITH_PRESENCE "Presence / BLF / MWI (outgoing SUBSCRIBE, DUM ClientSubscription)" ON)
option(RESIPSIP_WITH_TRANSCODE "G.711 <-> Opus transcoding (one 20 ms frame)" ON)
option(RESIPSIP_WITH_RTP_TIMEOUT "RTP-timeout gating for the hangup watcher (probe can be switched off)" ON)
option(RESIPSIP_WITH_DTMF "DTMF RFC 2833 telephone-events (PT 101) + SDP telephone-event" ON)

# The engine needs Opus (default codec) + reflow (transport) +
# additive voice (audio chain + PLC concealment) to exist at all.
if(RESIPSIP_WITH_RTP_ENGINE AND NOT RESIPSIP_WITH_OPUS)
    message(FATAL_ERROR "RESIPSIP_WITH_RTP_ENGINE requires RESIPSIP_WITH_OPUS (Opus is the engine's default codec)")
endif()
if(RESIPSIP_WITH_RTP_ENGINE AND NOT RESIPSIP_WITH_REFLOW)
    message(FATAL_ERROR "RESIPSIP_WITH_RTP_ENGINE requires RESIPSIP_WITH_REFLOW (the engine runs on the reflow Flow)")
endif()
if(RESIPSIP_WITH_RTP_ENGINE AND NOT RESIPSIP_WITH_ADDITIVE_VOICE)
    message(FATAL_ERROR "RESIPSIP_WITH_RTP_ENGINE requires RESIPSIP_WITH_ADDITIVE_VOICE (audio chain + PLC concealment)")
endif()
# Round-2 guards: each new feature needs the pieces it builds on.
if(RESIPSIP_WITH_RTCP_FB AND NOT RESIPSIP_WITH_RTP_ENGINE)
    message(FATAL_ERROR "RESIPSIP_WITH_RTCP_FB requires RESIPSIP_WITH_RTP_ENGINE (NACK/RTX/adaptive-Opus live in the RTP engine)")
endif()
if(RESIPSIP_WITH_TRANSCODE AND NOT RESIPSIP_WITH_G711)
    message(FATAL_ERROR "RESIPSIP_WITH_TRANSCODE requires RESIPSIP_WITH_G711 (the G.711 leg of the transcode)")
endif()
if(RESIPSIP_WITH_TRANSCODE AND NOT RESIPSIP_WITH_OPUS)
    message(FATAL_ERROR "RESIPSIP_WITH_TRANSCODE requires RESIPSIP_WITH_OPUS (the Opus leg of the transcode)")
endif()
if(RESIPSIP_WITH_TRANSCODE AND NOT RESIPSIP_WITH_ADDITIVE_VOICE)
    message(FATAL_ERROR "RESIPSIP_WITH_TRANSCODE requires RESIPSIP_WITH_ADDITIVE_VOICE (the SpeexDSP resampler)")
endif()
if(RESIPSIP_WITH_PRESENCE AND NOT RESIPSIP_WITH_CHAT AND NOT RESIPSIP_WITH_HANGUP_WATCH)
    message(FATAL_ERROR "RESIPSIP_WITH_PRESENCE requires RESIPSIP_WITH_CHAT or RESIPSIP_WITH_HANGUP_WATCH (the DUM + watcher file it lives in)")
endif()
if(RESIPSIP_WITH_RTP_TIMEOUT AND NOT RESIPSIP_WITH_HANGUP_WATCH)
    message(FATAL_ERROR "RESIPSIP_WITH_RTP_TIMEOUT requires RESIPSIP_WITH_HANGUP_WATCH (the watcher it gates)")
endif()
if(RESIPSIP_WITH_DTMF AND NOT RESIPSIP_WITH_RTP_ENGINE)
    message(FATAL_ERROR "RESIPSIP_WITH_DTMF requires RESIPSIP_WITH_RTP_ENGINE (DTMF rides the RTP engine's send/receive path)")
endif()

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# --- Dependencies root ------------------------------------------------
# build_deps.sh builds everything under $RESIPSIP_DEPS_DIR/<abi> for the
# AAR build; the host build uses $RESIPSIP_DEPS_DIR/host. When the
# environment variable is not set, fall back to the resipsdk install dir
# next to this CMakeLists.txt (the prebuilt layout).
if(DEFINED ENV{RESIPSIP_DEPS_DIR})
    set(DEPS_DIR $ENV{RESIPSIP_DEPS_DIR})
    if(CMAKE_SYSTEM_NAME STREQUAL "Android")
        set(DEPS_DIR ${DEPS_DIR}/${ANDROID_ABI})
    else()
        set(DEPS_DIR ${DEPS_DIR}/host)
    endif()
else()
    set(DEPS_DIR ${CMAKE_CURRENT_SOURCE_DIR}/../install)
endif()
message(STATUS "resipsip: DEPS_DIR=${DEPS_DIR}")

# reSIProcate sources: four levels up from resipsdk/src/main/cpp
# (cpp -> main -> src -> resipsdk -> repo root). Was ../../.. (three
# levels, = resipsdk/) which made #include "reflow/Flow.hxx" fail in
# the Gradle AAR build (run 45981743772); the repo root is one more up.
set(RESIP_ROOT ${CMAKE_CURRENT_SOURCE_DIR}/../../../..)

# --- Library sources --------------------------------------------------
# resipsip_stack.cpp is ALWAYS built: it is the SIP transport layer
# (fake-hunt Phase 2, F1/F2 — stackAddTransport / stackSetTlsCaPem);
# without it the transport JNI functions fail to link.
# resipsip_mos.c (E-model MOS) is ALWAYS built too — pure code, no
# option (W2 §5/§10, SDK 6 "mos (always)" pattern).
set(RESIPSIP_SOURCES
    resipsip_jni.cpp
    resipsip_stack.cpp
    resipsip_mos.c
)

if(RESIPSIP_WITH_ADDITIVE_VOICE OR RESIPSIP_WITH_RNNOISE OR
   RESIPSIP_WITH_G711 OR RESIPSIP_WITH_G722 OR
   RESIPSIP_WITH_AMR_NB OR RESIPSIP_WITH_G729 OR
   RESIPSIP_WITH_VAD)
    list(APPEND RESIPSIP_SOURCES resipsip_audio.cpp)
endif()

if(RESIPSIP_WITH_HANGUP_WATCH OR RESIPSIP_WITH_CHAT OR RESIPSIP_WITH_PRESENCE)
    list(APPEND RESIPSIP_SOURCES resipsip_watch.cpp)
endif()

if(RESIPSIP_WITH_RTP_ENGINE)
    list(APPEND RESIPSIP_SOURCES resipsip_rtp.cpp jbuf.c)
endif()

if(RESIPSIP_WITH_RTCP_FB)
    list(APPEND RESIPSIP_SOURCES resipsip_rtcp.c)
endif()

if(RESIPSIP_WITH_TRANSCODE)
    list(APPEND RESIPSIP_SOURCES resipsip_transcode.cpp)
endif()

if(RESIPSIP_WITH_DTMF)
    list(APPEND RESIPSIP_SOURCES resipsip_dtmf.c)
endif()

add_library(resipsip_jni SHARED ${RESIPSIP_SOURCES})

target_compile_definitions(resipsip_jni PRIVATE
    RESIPSIP_VERSION="1.15.0"
    HAVE_VERSION_H
    _RESIP_MONOTONIC_CLOCK
    USE_ARES
    USE_IPV6
)

if(RESIPSIP_WITH_OPUS)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_OPUS=1)
endif()
if(RESIPSIP_WITH_REFLOW)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_REFLOW=1)
endif()
if(RESIPSIP_WITH_DTLS)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_DTLS=1)
    # reSIProcate headers (reflow/Flow.hxx, MediaStream.hxx) check the
    # plain USE_DTLS / USE_SSL defines, not RESIPSIP_WITH_*: without
    # them the dtls namespace and asio::ssl are undeclared (run 45990672705).
    target_compile_definitions(resipsip_jni PRIVATE USE_DTLS)
endif()
if(RESIPSIP_WITH_SSL)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_SSL=1)
    target_compile_definitions(resipsip_jni PRIVATE USE_SSL)
endif()
if(RESIPSIP_WITH_ADDITIVE_VOICE)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_ADDITIVE_VOICE=1)
endif()
if(RESIPSIP_WITH_RNNOISE)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_RNNOISE=1)
endif()
if(RESIPSIP_WITH_HANGUP_WATCH)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_HANGUP_WATCH=1)
endif()
if(RESIPSIP_WITH_CHAT)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_CHAT=1)
endif()
if(RESIPSIP_WITH_G711)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_G711=1)
endif()
if(RESIPSIP_WITH_G722)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_G722=1)
endif()
if(RESIPSIP_WITH_AMR_NB)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_AMR_NB=1)
endif()
if(RESIPSIP_WITH_G729)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_G729=1)
endif()
if(RESIPSIP_WITH_RTP_ENGINE)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_RTP_ENGINE=1)
endif()
if(RESIPSIP_WITH_VAD)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_VAD=1)
endif()
if(RESIPSIP_WITH_RTCP_FB)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_RTCP_FB=1)
endif()
if(RESIPSIP_WITH_PRESENCE)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_PRESENCE=1)
endif()
if(RESIPSIP_WITH_TRANSCODE)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_TRANSCODE=1)
endif()
if(RESIPSIP_WITH_RTP_TIMEOUT)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_RTP_TIMEOUT=1)
endif()
if(RESIPSIP_WITH_DTMF)
    target_compile_definitions(resipsip_jni PRIVATE RESIPSIP_WITH_DTMF=1)
endif()

# --- reSIProcate include dirs (mirror the build script's list) --------
target_include_directories(resipsip_jni PRIVATE
    ${RESIP_ROOT}
    ${RESIP_ROOT}/resip/stack
    ${RESIP_ROOT}/resip/dum
    ${RESIP_ROOT}/resip
    ${RESIP_ROOT}/rutil
    ${RESIP_ROOT}/rutil/dns
    ${RESIP_ROOT}/contrib/srtp/include
    ${RESIP_ROOT}/contrib/asio
    ${CMAKE_BINARY_DIR}
    ${DEPS_DIR}/include
    ${DEPS_DIR}/include/webrtc-audio-processing-1
)

# --- Link ---------------------------------------------------------------
# Static-archive link order matters: dependents first, dependencies last
# (resipmedia/dum/resip -> reflow/reTurn/srtp2 -> rutil -> resipares).
# Every library is referenced by its full path under DEPS_DIR; nothing is
# found by -l name search, so a missing build step fails loudly here.
set(RESIPSIP_LIBS
    ${DEPS_DIR}/lib/libresipmedia.a
    ${DEPS_DIR}/lib/libdum.a
    ${DEPS_DIR}/lib/libresip.a
)
if(RESIPSIP_WITH_REFLOW)
    list(APPEND RESIPSIP_LIBS
        ${DEPS_DIR}/lib/libreflow.a
        ${DEPS_DIR}/lib/libreTurnClient.a
        ${DEPS_DIR}/lib/libreTurnCommon.a
        ${DEPS_DIR}/lib/libsrtp2.a
    )
endif()
list(APPEND RESIPSIP_LIBS
    ${DEPS_DIR}/lib/librutil.a
    ${DEPS_DIR}/lib/libresipares.a
)
if(RESIPSIP_WITH_OPUS)
    list(APPEND RESIPSIP_LIBS ${DEPS_DIR}/lib/libopus.a)
endif()
if(RESIPSIP_WITH_SSL)
    list(APPEND RESIPSIP_LIBS
        ${DEPS_DIR}/lib/libssl.a
        ${DEPS_DIR}/lib/libcrypto.a
    )
endif()
if(RESIPSIP_WITH_ADDITIVE_VOICE)
    # WebRTC audio processing + its absl dependencies. Meson builds the
    # absl libs as THIN archives — build_deps.sh re-packs each one as a
    # regular archive from its member .o files (BareSip v2 lesson), so
    # the .a files linked here are self-contained.
    file(GLOB WEBRTC_ABSL_LIBS
        ${DEPS_DIR}/lib/libabsl_*.a
    )
    list(APPEND RESIPSIP_LIBS
        ${DEPS_DIR}/lib/libwebrtc-audio-processing-1.a
        ${WEBRTC_ABSL_LIBS}
        ${DEPS_DIR}/lib/libspeexdsp.a
        ${DEPS_DIR}/lib/libspandsp.a
        ${DEPS_DIR}/lib/libtiff.a
        ${DEPS_DIR}/lib/libjpeg.a
        ${DEPS_DIR}/lib/libz.a
    )
endif()
if(RESIPSIP_WITH_RNNOISE)
    list(APPEND RESIPSIP_LIBS ${DEPS_DIR}/lib/librnnoise.a)
endif()
if(RESIPSIP_WITH_AMR_NB)
    list(APPEND RESIPSIP_LIBS ${DEPS_DIR}/lib/libopencore-amrnb.a)
endif()
if(RESIPSIP_WITH_G729)
    list(APPEND RESIPSIP_LIBS ${DEPS_DIR}/lib/libbcg729.a)
endif()
# SpanDSP also supplies G.722 + PLC; it is linked with additive voice.
# When additive voice is OFF but G.722 is ON, link SpanDSP on its own.
if(RESIPSIP_WITH_G722 AND NOT RESIPSIP_WITH_ADDITIVE_VOICE)
    list(APPEND RESIPSIP_LIBS
        ${DEPS_DIR}/lib/libspandsp.a
        ${DEPS_DIR}/lib/libtiff.a
        ${DEPS_DIR}/lib/libjpeg.a
        ${DEPS_DIR}/lib/libz.a
    )
endif()

target_link_libraries(resipsip_jni PRIVATE
    ${RESIPSIP_LIBS}
    log
    android
)
